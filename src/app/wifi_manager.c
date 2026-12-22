// Wi-Fi manager, ported from VibraShock (src/wifi_manager.c). Changes: names and mDNS for this
// project, the AP password in NVS with a default-credential flag, a versioned saved-network
// record with the EAP identity/method and the last successful connection, an asynchronous scan,
// and hooks instead of direct calls into the recorder.

#include "wifi_manager.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "device_id.h"
#include "esp_eap_client.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mdns.h"
#include "store.h"
#include "version.h"

static const char *TAG = "wifi";

// The shared mDNS name (on by default; with several controllers on one network, leave it on for
// one of them only). Every device also always answers to its own rd6024-xxxxxx.local.
#define MDNS_SHARED "rd6024"
#define AP_CHANNEL 6
#define AP_MAX_CLIENTS 4

#define REDUCED_TX_POWER 34 // 8.5 dBm (units of 0.25 dBm, see esp_wifi_set_max_tx_power)
#define BROWNOUT_BACKOFF_THRESHOLD 2

// --- reconnect tuning (VibraShock values) -----------------------------------------------------
#define WIFI_PER_NET_RETRIES 3        // attempts on an in-range network before moving on
#define WIFI_CONNECT_TIMEOUT_MS 15000 // safety net if no connect result event arrives
#define WIFI_IDLE_RETRY_MS 5000       // between failed passes while nobody uses the device
#define WIFI_BACKOFF_START_MS 20000   // between failed passes while in use (escalates)
#define WIFI_BACKOFF_MAX_MS 120000
// After this many failed passes in a row the wrong-password flags are cleared, so a network
// flagged on a transient failure gets a full attempt again without a manual reconnect.
#define WIFI_AUTHFAIL_AMNESTY_PASSES 3
#define WIFI_ACTIVITY_WINDOW_US (15 * 1000000LL)
// Stacks in internal RAM (these tasks write NVS). The reconnect task saves the network list, logs
// and reports events on connect; 4 KB (VibraShock's value, which does less there) overflowed on the
// first real connection. Each connect logs what is left, so the margin is seen on real boards.
#define WIFI_TASK_STACK 6144
#define WIFI_SIDE_TASK_STACK 6144 // clock sync and scan: short-lived, log and report events too

#define SCAN_MAX 24

// --- saved-network record, NVS wifi/nets1 (store.h key table) ----------------------------------
// FORMAT v1, never change it (CLAUDE.md): an array of these records. A new format needs a new
// key ("nets2") with a migration from this one.
typedef struct {
    char ssid[33];
    char pass[65];  // personal key, or the EAP password
    char ident[65]; // EAP outer identity ("" = use the username)
    char user[65];  // EAP username ("" for personal)
    uint8_t enterprise;
    uint8_t eap_method; // wifi_eap_method_t
    uint8_t reserved[2];
    uint32_t used_seq;     // bumped on connect and on add/update; smallest evicted first
    int64_t last_ok_unix;  // last successful connection (Unix s), 0 = unknown
} wifi_net_rec_t;
_Static_assert(sizeof(wifi_net_rec_t) == 248, "wifi/nets1 record layout v1 must not change");
#define NETS_KEY "nets1"

typedef enum {
    WMSG_DISCONNECTED, // .reason
    WMSG_GOT_IP,
    WMSG_CONNECT, // add/update .rec and make it the target
    WMSG_SELECT,  // connect to a saved network (.rec.ssid)
    WMSG_FORGET,  // remove a saved network (.rec.ssid)
} wmsg_type_t;

typedef struct {
    wmsg_type_t type;
    uint8_t reason;
    wifi_net_rec_t rec;
} wmsg_t;

typedef enum { WPHASE_IDLE, WPHASE_CONNECTING, WPHASE_CONNECTED, WPHASE_BACKOFF } wphase_t;
typedef enum { FAIL_NOT_FOUND, FAIL_AUTH, FAIL_TRANSIENT } fail_class_t;

static char s_host_unique[32]; // "rd6024-1a2b3c"
static char s_ap_ssid[32];     // "RD6024-1A2B3C"
static char s_ap_pass[65];
static esp_netif_t *s_sta_netif = NULL;
static esp_netif_t *s_ap_netif = NULL;
static bool s_mdns_ready = false;
static bool s_mdns_shared = true;

static wifi_mgr_event_cb_t s_event_cb = NULL;
static wifi_mgr_busy_fn_t s_busy_fn = NULL;

static SemaphoreHandle_t s_mutex; // guards s_status, s_nets/s_net_count/s_auth_failed, scan results
static wifi_status_t s_status = {0};
static QueueHandle_t s_queue;

static wifi_net_rec_t s_nets[WIFI_MAX_SAVED];
static uint8_t s_auth_failed[WIFI_MAX_SAVED]; // runtime only
static int s_net_count = 0;
static uint32_t s_use_counter = 0;

// Reconnect state machine: touched only by the reconnect task.
static wphase_t s_phase = WPHASE_IDLE;
static int s_order[WIFI_MAX_SAVED];
static int s_order_count = 0;
static int s_cand_idx = 0;
static int s_cand_attempt = 0;
static int s_backoff_ms = WIFI_BACKOFF_START_MS;
static int s_backoff_wait_ms = WIFI_IDLE_RETRY_MS;
static int s_failed_passes = 0;
static bool s_restart_pending = false;
static char s_forced_ssid[33] = "";

static volatile int64_t s_last_activity_us = 0;

static wifi_scan_result_t s_scan[SCAN_MAX];
static int s_scan_count = 0;
static volatile bool s_scanning = false;

static void copy_str(char *dst, size_t len, const char *src) {
    strncpy(dst, src != NULL ? src : "", len - 1);
    dst[len - 1] = '\0';
}

// The SDK's SSID (32 bytes) and password (64 bytes) fields are fixed-width and need no
// terminator when the value fills them: a 32-character SSID or a 64-character hex key must be
// copied whole, which copy_str() would cut by one byte.
static void copy_sdk_field(uint8_t *dst, size_t len, const char *src) {
    memset(dst, 0, len);
    if (src != NULL) {
        const size_t n = strnlen(src, len);
        memcpy(dst, src, n);
    }
}

static void emit(wifi_mgr_event_t ev, const char *detail) {
    if (s_event_cb != NULL) {
        s_event_cb(ev, detail != NULL ? detail : "");
    }
}

// --- SNTP ---------------------------------------------------------------------------------------
// SNTP is set up once for the app's lifetime; re-initialising it on a later reconnect asserts in
// lwip ("operating mode must not be set while SNTP client is running") and panics (VibraShock).
static void ntp_sync_task(void *arg) {
    (void)arg;
    static bool s_sntp_started = false;
    if (!s_sntp_started) {
        esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
        esp_netif_sntp_init(&config);
        esp_netif_sntp_start();
        s_sntp_started = true;
    }
    bool synced = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(10000)) == ESP_OK;
    bool first = false;
    // Only ever latch true: SNTP keeps the clock right on its own after the first sync.
    if (synced && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        first = !s_status.ntp_synced;
        s_status.ntp_synced = true;
        // Stamp the network we are on now that the clock is right.
        for (int i = 0; i < s_net_count; i++) {
            if (s_status.sta_state == WIFI_STA_CONNECTED &&
                strcmp(s_nets[i].ssid, s_status.sta_ssid) == 0) {
                s_nets[i].last_ok_unix = (int64_t)time(NULL);
            }
        }
        xSemaphoreGive(s_mutex);
    }
    if (first) {
        emit(WIFI_MGR_EV_TIME_SYNCED, "");
    }
    vTaskDelete(NULL);
}

// --- reasons in plain words ----------------------------------------------------------------------
// ESP-IDF reports a wrong PSK as a 4-way handshake timeout, not as "auth failed".
static const char *reason_text(uint8_t reason) {
    switch (reason) {
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_HANDSHAKE_TIMEOUT:
            // Also what a router answers while it still holds an earlier connection of ours (after a
            // restart), so this does not claim a wrong password.
            return "Password check timed out (wrong password, or router busy).";
        case WIFI_REASON_AUTH_FAIL:
        case WIFI_REASON_AUTH_EXPIRE:
            return "Authentication failed (wrong password?).";
        case WIFI_REASON_NO_AP_FOUND:
        case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
        case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
        case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
            return "Network not found (out of range, or 5 GHz only?).";
        case WIFI_REASON_ASSOC_FAIL:
        case WIFI_REASON_ASSOC_TOOMANY:
            return "The access point refused the connection (too many devices?).";
        case WIFI_REASON_BEACON_TIMEOUT:
            return "Lost the connection (weak signal?).";
        case WIFI_REASON_ASSOC_LEAVE:
        case WIFI_REASON_AUTH_LEAVE:
            return "Disconnected.";
        case WIFI_REASON_CONNECTION_FAIL:
            return "The connection failed.";
        default:
            return "The connection failed or dropped.";
    }
}

static fail_class_t classify_reason(uint8_t reason) {
    switch (reason) {
        case WIFI_REASON_NO_AP_FOUND:
        case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
        case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
        case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
            return FAIL_NOT_FOUND;
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_AUTH_FAIL:
        case WIFI_REASON_AUTH_EXPIRE:
        case WIFI_REASON_MIC_FAILURE:
            return FAIL_AUTH;
        default:
            return FAIL_TRANSIENT;
    }
}

// While the device is in use, the reconnect task is gentle (longer backoff) so the AP stays
// smooth for the person using it. Idle: retry fast.
static bool is_active(void) {
    if (esp_timer_get_time() - s_last_activity_us < WIFI_ACTIVITY_WINDOW_US) {
        return true;
    }
    return s_busy_fn != NULL && s_busy_fn();
}

void wifi_manager_note_activity(void) {
    s_last_activity_us = esp_timer_get_time();
}

// --- NVS ------------------------------------------------------------------------------------------

// The copy (about 2 KB) is on the heap, not the stack: this runs on the reconnect task, whose stack
// also has to hold the NVS write. A copy on the stack overflowed it on the first real connection.
static void persist_nets(void) {
    wifi_net_rec_t *copy = malloc(sizeof(s_nets));
    if (copy == NULL) {
        ESP_LOGW(TAG, "no memory to save the Wi-Fi list; it is saved with the next change");
        return;
    }
    int n;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    n = s_net_count;
    memcpy(copy, s_nets, sizeof(s_nets));
    xSemaphoreGive(s_mutex);
    if (n > 0) {
        store_set_blob(STORE_NS_WIFI, NETS_KEY, copy, (size_t)n * sizeof(wifi_net_rec_t));
    } else {
        store_erase(STORE_NS_WIFI, NETS_KEY);
    }
    free(copy);
}

static void load_nets(void) {
    s_net_count = 0;
    s_use_counter = 0;
    size_t sz = sizeof(s_nets);
    if (store_get_blob(STORE_NS_WIFI, NETS_KEY, s_nets, &sz) && sz % sizeof(wifi_net_rec_t) == 0) {
        s_net_count = (int)(sz / sizeof(wifi_net_rec_t));
    }
    for (int i = 0; i < s_net_count; i++) {
        s_nets[i].ssid[sizeof(s_nets[i].ssid) - 1] = '\0'; // never trust stored strings
        s_nets[i].pass[sizeof(s_nets[i].pass) - 1] = '\0';
        s_nets[i].ident[sizeof(s_nets[i].ident) - 1] = '\0';
        s_nets[i].user[sizeof(s_nets[i].user) - 1] = '\0';
        s_auth_failed[i] = 0;
        if (s_nets[i].used_seq > s_use_counter) {
            s_use_counter = s_nets[i].used_seq;
        }
    }
}

// Caller holds s_mutex.
static int find_net(const char *ssid) {
    for (int i = 0; i < s_net_count; i++) {
        if (strcmp(s_nets[i].ssid, ssid) == 0) {
            return i;
        }
    }
    return -1;
}

static void add_or_update_net(const wifi_net_rec_t *rec) {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int idx = find_net(rec->ssid);
    int64_t last_ok = 0;
    if (idx >= 0) {
        last_ok = s_nets[idx].last_ok_unix;
    } else if (s_net_count < WIFI_MAX_SAVED) {
        idx = s_net_count++;
    } else {
        idx = 0; // evict the least recently used
        for (int i = 1; i < s_net_count; i++) {
            if (s_nets[i].used_seq < s_nets[idx].used_seq) {
                idx = i;
            }
        }
    }
    s_nets[idx] = *rec;
    s_nets[idx].last_ok_unix = last_ok;
    s_nets[idx].used_seq = ++s_use_counter;
    s_auth_failed[idx] = 0;
    xSemaphoreGive(s_mutex);
    persist_nets();
}

static void remove_net(const char *ssid) {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int idx = find_net(ssid);
    if (idx >= 0) {
        for (int j = idx; j < s_net_count - 1; j++) {
            s_nets[j] = s_nets[j + 1];
            s_auth_failed[j] = s_auth_failed[j + 1];
        }
        s_net_count--;
    }
    xSemaphoreGive(s_mutex);
    persist_nets();
}

// --- STA config -----------------------------------------------------------------------------------

static bool apply_personal_config(const wifi_net_rec_t *net) {
    wifi_config_t cfg = {0};
    copy_sdk_field(cfg.sta.ssid, sizeof(cfg.sta.ssid), net->ssid);
    copy_sdk_field(cfg.sta.password, sizeof(cfg.sta.password), net->pass);
    return esp_wifi_set_config(WIFI_IF_STA, &cfg) == ESP_OK;
}

// No CA certificate: the server certificate is not checked (like a typical phone setup). The
// clock check is off because we connect before SNTP (the clock reads 1970).
static bool apply_enterprise_config(const wifi_net_rec_t *net) {
    wifi_config_t cfg = {0};
    copy_sdk_field(cfg.sta.ssid, sizeof(cfg.sta.ssid), net->ssid);
    cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_ENTERPRISE;
    if (esp_wifi_set_config(WIFI_IF_STA, &cfg) != ESP_OK) {
        return false;
    }
    const char *ident = net->ident[0] != '\0' ? net->ident : net->user;
    esp_eap_client_set_identity((const unsigned char *)ident, (int)strlen(ident));
    esp_eap_client_set_username((const unsigned char *)net->user, (int)strlen(net->user));
    esp_eap_client_set_password((const unsigned char *)net->pass, (int)strlen(net->pass));
    esp_eap_client_clear_ca_cert();
    esp_eap_client_set_disable_time_check(true);
    if (net->eap_method == WIFI_EAP_TTLS) {
        esp_eap_client_set_ttls_phase2_method(ESP_EAP_TTLS_PHASE2_MSCHAPV2);
    }
    return esp_wifi_sta_enterprise_enable() == ESP_OK;
}

// --- reconnect state machine (reconnect task only) ------------------------------------------------

static void set_sta_state(wifi_sta_state_t state, const char *ssid, bool enterprise) {
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_status.sta_state = state;
        if (ssid != NULL) {
            copy_str(s_status.sta_ssid, sizeof(s_status.sta_ssid), ssid);
            s_status.enterprise = enterprise;
        }
        xSemaphoreGive(s_mutex);
    }
}

static void enter_backoff(void) {
    s_phase = WPHASE_BACKOFF;
    if (is_active()) {
        s_backoff_wait_ms = s_backoff_ms;
        s_backoff_ms *= 2;
        if (s_backoff_ms > WIFI_BACKOFF_MAX_MS) {
            s_backoff_ms = WIFI_BACKOFF_MAX_MS;
        }
    } else {
        s_backoff_wait_ms = WIFI_IDLE_RETRY_MS;
    }
    set_sta_state(WIFI_STA_CONNECTING, NULL, false); // still trying from the UI's point of view
}

static void attempt_current(void) {
    if (s_cand_idx >= s_order_count) {
        enter_backoff();
        return;
    }
    wifi_net_rec_t net;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    net = s_nets[s_order[s_cand_idx]];
    xSemaphoreGive(s_mutex);
    esp_wifi_sta_enterprise_disable(); // clear any earlier EAP state
    if (net.enterprise) {
        apply_enterprise_config(&net);
    } else {
        apply_personal_config(&net);
    }
    s_phase = WPHASE_CONNECTING;
    set_sta_state(WIFI_STA_CONNECTING, net.ssid, net.enterprise != 0);
    esp_wifi_connect();
}

static void advance_candidate(void) {
    s_cand_idx++;
    s_cand_attempt = 0;
    attempt_current();
}

// Most recently used first; a forced SSID (manual connect, or the network that just dropped)
// goes to the front.
static void build_order(void) {
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_order_count = s_net_count;
    for (int i = 0; i < s_net_count; i++) {
        s_order[i] = i;
    }
    for (int i = 1; i < s_order_count; i++) {
        int k = s_order[i], j = i - 1;
        while (j >= 0 && s_nets[s_order[j]].used_seq < s_nets[k].used_seq) {
            s_order[j + 1] = s_order[j];
            j--;
        }
        s_order[j + 1] = k;
    }
    if (s_forced_ssid[0] != '\0') {
        for (int i = 0; i < s_order_count; i++) {
            if (strcmp(s_nets[s_order[i]].ssid, s_forced_ssid) == 0) {
                int idx = s_order[i];
                for (int j = i; j > 0; j--) {
                    s_order[j] = s_order[j - 1];
                }
                s_order[0] = idx;
                break;
            }
        }
        s_forced_ssid[0] = '\0';
    }
    xSemaphoreGive(s_mutex);
}

static void start_pass(void) {
    build_order();
    s_cand_idx = 0;
    s_cand_attempt = 0;
    if (s_order_count == 0) {
        s_phase = WPHASE_IDLE;
        set_sta_state(WIFI_STA_IDLE, "", false);
        return;
    }
    attempt_current();
}

static void request_restart(void) {
    if (s_phase == WPHASE_CONNECTED || s_phase == WPHASE_CONNECTING) {
        s_restart_pending = true;
        esp_wifi_disconnect(); // the DISCONNECTED event restarts the pass
    } else {
        start_pass();
    }
}

static void clear_auth_failed_marks(void) {
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        memset(s_auth_failed, 0, sizeof(s_auth_failed));
        xSemaphoreGive(s_mutex);
    }
}

static void apply_failure(fail_class_t fc) {
    if (fc == FAIL_NOT_FOUND) {
        advance_candidate();
        return;
    }
    int idx = s_order[s_cand_idx];
    int budget = s_auth_failed[idx] ? 1 : WIFI_PER_NET_RETRIES;
    s_cand_attempt++;
    if (s_cand_attempt >= budget) {
        if (fc == FAIL_AUTH && xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            s_auth_failed[idx] = 1;
            xSemaphoreGive(s_mutex);
        }
        advance_candidate();
    } else {
        attempt_current();
    }
}

static void compute_device_names(void) {
    char tail[8];
    device_id_tail(tail, sizeof(tail));
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "RD6024-%s", tail);
    snprintf(s_host_unique, sizeof(s_host_unique), "rd6024-%s", tail);
    for (char *p = s_host_unique; *p; p++) {
        *p = (char)tolower((unsigned char)*p);
    }
}

// Points the shared rd6024.local at our current STA IP (a delegated hostname). Best effort: a
// failure only means the shared name is missing; the unique name always works.
static void apply_shared_mdns(void) {
    if (!s_mdns_ready) {
        return;
    }
    mdns_delegate_hostname_remove(MDNS_SHARED);
    if (!s_mdns_shared || s_sta_netif == NULL) {
        return;
    }
    esp_netif_ip_info_t ip;
    if (esp_netif_get_ip_info(s_sta_netif, &ip) != ESP_OK || ip.ip.addr == 0) {
        return; // re-applied on the next got-IP
    }
    mdns_ip_addr_t addr = {0};
    addr.addr.type = ESP_IPADDR_TYPE_V4;
    addr.addr.u_addr.ip4.addr = ip.ip.addr;
    addr.next = NULL;
    mdns_delegate_hostname_add(MDNS_SHARED, &addr);
}

static void on_got_ip(void) {
    s_phase = WPHASE_CONNECTED;
    s_backoff_ms = WIFI_BACKOFF_START_MS;
    s_failed_passes = 0;
    char ssid[33];
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int idx = find_net(s_status.sta_ssid);
    if (idx >= 0) {
        s_nets[idx].used_seq = ++s_use_counter;
        if ((int64_t)time(NULL) > 1609459200LL) {
            s_nets[idx].last_ok_unix = (int64_t)time(NULL);
        }
        s_auth_failed[idx] = 0;
    }
    s_status.sta_state = WIFI_STA_CONNECTED;
    s_status.reason[0] = '\0';
    copy_str(ssid, sizeof(ssid), s_status.sta_ssid);
    xSemaphoreGive(s_mutex);
    persist_nets();
    apply_shared_mdns();
    xTaskCreate(ntp_sync_task, "ntp_sync", WIFI_SIDE_TASK_STACK, NULL, 5, NULL);
    emit(WIFI_MGR_EV_CONNECTED, ssid);
    ESP_LOGI(TAG, "reconnect task: %u of %u bytes of stack never used", (unsigned)uxTaskGetStackHighWaterMark(NULL),
             (unsigned)WIFI_TASK_STACK);
}

static void on_disconnected(uint8_t reason) {
    const char *text = reason_text(reason);
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        copy_str(s_status.reason, sizeof(s_status.reason), text);
        s_status.ip[0] = '\0';
        xSemaphoreGive(s_mutex);
    }
    if (s_phase == WPHASE_CONNECTED) {
        emit(WIFI_MGR_EV_DISCONNECTED, text);
    }
    if (s_restart_pending) {
        s_restart_pending = false;
        start_pass();
        return;
    }
    if (s_phase == WPHASE_CONNECTED) {
        // A working connection dropped: try that network first.
        copy_str(s_forced_ssid, sizeof(s_forced_ssid), s_status.sta_ssid);
        start_pass();
        return;
    }
    if (s_phase == WPHASE_CONNECTING) {
        apply_failure(classify_reason(reason));
    }
    // BACKOFF / IDLE: spurious, ignore.
}

static void handle_msg(const wmsg_t *m) {
    switch (m->type) {
        case WMSG_GOT_IP:
            on_got_ip();
            break;
        case WMSG_DISCONNECTED:
            on_disconnected(m->reason);
            break;
        case WMSG_CONNECT:
            add_or_update_net(&m->rec);
            copy_str(s_forced_ssid, sizeof(s_forced_ssid), m->rec.ssid);
            request_restart();
            break;
        case WMSG_SELECT: {
            xSemaphoreTake(s_mutex, portMAX_DELAY);
            bool known = find_net(m->rec.ssid) >= 0;
            xSemaphoreGive(s_mutex);
            if (known) {
                copy_str(s_forced_ssid, sizeof(s_forced_ssid), m->rec.ssid);
                request_restart();
            }
            break;
        }
        case WMSG_FORGET: {
            bool active = (s_phase == WPHASE_CONNECTED || s_phase == WPHASE_CONNECTING) &&
                          strcmp(s_status.sta_ssid, m->rec.ssid) == 0;
            remove_net(m->rec.ssid);
            if (active || s_phase != WPHASE_CONNECTED) {
                request_restart(); // drop it / rebuild the pass without a stale index
            }
            break;
        }
    }
}

static void wifi_task(void *arg) {
    (void)arg;
    start_pass();
    for (;;) {
        TickType_t wait;
        switch (s_phase) {
            case WPHASE_CONNECTING: wait = pdMS_TO_TICKS(WIFI_CONNECT_TIMEOUT_MS); break;
            case WPHASE_BACKOFF: wait = pdMS_TO_TICKS(s_backoff_wait_ms); break;
            default: wait = portMAX_DELAY; break;
        }
        wmsg_t m;
        if (xQueueReceive(s_queue, &m, wait) == pdTRUE) {
            handle_msg(&m);
        } else if (s_phase == WPHASE_CONNECTING) {
            apply_failure(FAIL_TRANSIENT); // no result in time
        } else if (s_phase == WPHASE_BACKOFF) {
            if (++s_failed_passes >= WIFI_AUTHFAIL_AMNESTY_PASSES) {
                s_failed_passes = 0;
                clear_auth_failed_marks();
            }
            start_pass();
        }
    }
}

// --- event handler: forwards to the reconnect task -------------------------------------------------

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *ev = (wifi_event_sta_disconnected_t *)data;
        wmsg_t m = {.type = WMSG_DISCONNECTED, .reason = ev->reason};
        xQueueSend(s_queue, &m, 0);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            snprintf(s_status.ip, sizeof(s_status.ip), IPSTR, IP2STR(&ev->ip_info.ip));
            xSemaphoreGive(s_mutex);
        }
        wmsg_t m = {.type = WMSG_GOT_IP};
        xQueueSend(s_queue, &m, 0);
    }
}

// Two brownout resets in a row: lower the TX power (a weak supply sags at Wi-Fi TX bursts).
static bool maybe_backoff_tx_power(void) {
    uint8_t count = store_get_u8(STORE_NS_BOOT, "brn_count", 0);
    count = esp_reset_reason() == ESP_RST_BROWNOUT ? (uint8_t)(count < 255 ? count + 1 : 255) : 0;
    store_set_u8(STORE_NS_BOOT, "brn_count", count);
    if (count >= BROWNOUT_BACKOFF_THRESHOLD) {
        ESP_LOGW(TAG, "%u brownout resets in a row: reduced TX power", (unsigned)count);
        return true;
    }
    return false;
}

static bool ap_password_valid(const char *p) {
    size_t n = strlen(p);
    if (n < 8 || n > 63) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        if (p[i] < 0x20 || p[i] > 0x7e) {
            return false;
        }
    }
    return true;
}

static bool apply_ap_config(void) {
    wifi_config_t ap = {0};
    copy_sdk_field(ap.ap.ssid, sizeof(ap.ap.ssid), s_ap_ssid);
    ap.ap.ssid_len = (uint8_t)strlen(s_ap_ssid);
    copy_sdk_field(ap.ap.password, sizeof(ap.ap.password), s_ap_pass);
    ap.ap.channel = AP_CHANNEL;
    ap.ap.max_connection = AP_MAX_CLIENTS;
    ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
    return esp_wifi_set_config(WIFI_IF_AP, &ap) == ESP_OK;
}

static void start_mdns(void) {
    if (mdns_init() != ESP_OK || mdns_hostname_set(s_host_unique) != ESP_OK) {
        ESP_LOGW(TAG, "mDNS init failed (non-fatal; the IP address still works)");
        return;
    }
    char tail[8];
    device_id_tail(tail, sizeof(tail));
    char inst[48];
    snprintf(inst, sizeof(inst), "RD6024 controller (%s)", tail);
    mdns_instance_name_set(inst);
    mdns_txt_item_t txt[] = {
        {"fw", FIRMWARE_VERSION},
        {"id", tail},
        {"path", "/"},
    };
    mdns_service_add(NULL, "_http", "_tcp", 80, txt, sizeof(txt) / sizeof(txt[0]));
    s_mdns_ready = true;
    apply_shared_mdns();
    ESP_LOGI(TAG, "mDNS: http://%s.local/%s", s_host_unique,
             s_mdns_shared ? " (and " MDNS_SHARED ".local)" : "");
}

void wifi_manager_set_event_cb(wifi_mgr_event_cb_t cb) {
    s_event_cb = cb;
}

void wifi_manager_set_busy_fn(wifi_mgr_busy_fn_t fn) {
    s_busy_fn = fn;
}

bool wifi_manager_start(void) {
    s_mutex = xSemaphoreCreateMutex();
    s_queue = xQueueCreate(8, sizeof(wmsg_t));
    if (s_mutex == NULL || s_queue == NULL) {
        return false;
    }
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return false;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return false;
    }

    compute_device_names();
    s_mdns_shared = store_get_u8(STORE_NS_WIFI, "mdns_shared", 1) != 0;
    store_get_str(STORE_NS_WIFI, "ap_pass", s_ap_pass, sizeof(s_ap_pass), DEFAULT_AP_PASSWORD);
    if (!ap_password_valid(s_ap_pass)) {
        copy_str(s_ap_pass, sizeof(s_ap_pass), DEFAULT_AP_PASSWORD);
    }

    s_sta_netif = esp_netif_create_default_wifi_sta();
    s_ap_netif = esp_netif_create_default_wifi_ap();

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    if (esp_wifi_init(&init_cfg) != ESP_OK) {
        return false;
    }
    esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                                        &wifi_event_handler, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL,
                                        NULL);

    if (esp_wifi_set_mode(WIFI_MODE_APSTA) != ESP_OK || !apply_ap_config()) {
        return false;
    }
    load_nets();
    if (esp_wifi_start() != ESP_OK) {
        return false;
    }

    // DHCP hostname: lets routers that register DHCP names resolve the device without mDNS.
    if (s_sta_netif != NULL && esp_netif_set_hostname(s_sta_netif, s_host_unique) != ESP_OK) {
        ESP_LOGW(TAG, "could not set the DHCP hostname");
    }
    if (maybe_backoff_tx_power()) {
        esp_wifi_set_max_tx_power(REDUCED_TX_POWER);
        s_status.tx_power_reduced = true;
    }

    // Writes NVS (saved networks), so its stack must be in internal RAM.
    xTaskCreate(wifi_task, "wifi_reconnect", WIFI_TASK_STACK, NULL, 5, NULL);
    start_mdns();

    ESP_LOGI(TAG, "access point \"%s\", http://192.168.4.1/%s", s_ap_ssid,
             wifi_manager_ap_password_is_default() ? " -- DEFAULT PASSWORD, change it" : "");
    return true;
}

void wifi_manager_get_status(wifi_status_t *out) {
    // The LED task may ask before wifi_manager_start() created the mutex.
    if (s_mutex == NULL || xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        memset(out, 0, sizeof(*out));
        return;
    }
    *out = s_status;
    xSemaphoreGive(s_mutex);
}

bool wifi_manager_get_rssi(int8_t *out) {
    wifi_ap_record_t info;
    if (s_status.sta_state == WIFI_STA_CONNECTED && esp_wifi_sta_get_ap_info(&info) == ESP_OK) {
        *out = info.rssi;
        return true;
    }
    return false;
}

int wifi_manager_ap_clients(void) {
    wifi_sta_list_t list;
    if (esp_wifi_ap_get_sta_list(&list) != ESP_OK) {
        return 0;
    }
    return list.num;
}

void wifi_manager_get_hostname(char *out, size_t len) {
    snprintf(out, len, "%s", s_host_unique);
}

void wifi_manager_get_ap_ssid(char *out, size_t len) {
    snprintf(out, len, "%s", s_ap_ssid);
}

bool wifi_manager_ap_password_is_default(void) {
    return strcmp(s_ap_pass, DEFAULT_AP_PASSWORD) == 0;
}

bool wifi_manager_set_ap_password(const char *password) {
    if (password == NULL || !ap_password_valid(password)) {
        return false;
    }
    if (!store_set_str(STORE_NS_WIFI, "ap_pass", password)) {
        return false;
    }
    copy_str(s_ap_pass, sizeof(s_ap_pass), password);
    return apply_ap_config();
}

bool wifi_manager_get_mdns_shared(void) {
    return s_mdns_shared;
}

void wifi_manager_set_mdns_shared(bool enabled) {
    s_mdns_shared = enabled;
    store_set_u8(STORE_NS_WIFI, "mdns_shared", enabled ? 1 : 0);
    apply_shared_mdns();
}

int wifi_manager_get_saved(wifi_saved_info_t *out, int max) {
    if (out == NULL || max <= 0 || s_mutex == NULL) {
        return 0;
    }
    int n = 0;
    if (xSemaphoreTake(s_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        int idxs[WIFI_MAX_SAVED];
        for (int i = 0; i < s_net_count; i++) {
            idxs[i] = i;
        }
        for (int i = 1; i < s_net_count; i++) {
            int k = idxs[i], j = i - 1;
            while (j >= 0 && s_nets[idxs[j]].used_seq < s_nets[k].used_seq) {
                idxs[j + 1] = idxs[j];
                j--;
            }
            idxs[j + 1] = k;
        }
        bool connected = s_status.sta_state == WIFI_STA_CONNECTED;
        for (int i = 0; i < s_net_count && n < max; i++) {
            const wifi_net_rec_t *net = &s_nets[idxs[i]];
            copy_str(out[n].ssid, sizeof(out[n].ssid), net->ssid);
            out[n].enterprise = net->enterprise != 0;
            out[n].connected = connected && strcmp(net->ssid, s_status.sta_ssid) == 0;
            out[n].wrong_password = s_auth_failed[idxs[i]] != 0;
            out[n].last_ok_unix = net->last_ok_unix;
            n++;
        }
        xSemaphoreGive(s_mutex);
    }
    return n;
}

static bool post_msg(const wmsg_t *m) {
    return s_queue != NULL && xQueueSend(s_queue, m, pdMS_TO_TICKS(100)) == pdTRUE;
}

bool wifi_manager_connect(const char *ssid, const char *password) {
    if (ssid == NULL || ssid[0] == '\0' || strlen(ssid) > 32) {
        return false;
    }
    if (password != NULL && strlen(password) > 64) {
        return false;
    }
    static wmsg_t m; // large; only the httpd task calls this
    memset(&m, 0, sizeof(m));
    m.type = WMSG_CONNECT;
    copy_str(m.rec.ssid, sizeof(m.rec.ssid), ssid);
    copy_str(m.rec.pass, sizeof(m.rec.pass), password);
    return post_msg(&m);
}

bool wifi_manager_connect_enterprise(const char *ssid, wifi_eap_method_t method,
                                     const char *identity, const char *username,
                                     const char *password) {
    if (ssid == NULL || ssid[0] == '\0' || strlen(ssid) > 32 || username == NULL ||
        username[0] == '\0' || strlen(username) > 64 ||
        (identity != NULL && strlen(identity) > 64) || (password != NULL && strlen(password) > 64)) {
        return false;
    }
    static wmsg_t m;
    memset(&m, 0, sizeof(m));
    m.type = WMSG_CONNECT;
    copy_str(m.rec.ssid, sizeof(m.rec.ssid), ssid);
    copy_str(m.rec.pass, sizeof(m.rec.pass), password);
    copy_str(m.rec.ident, sizeof(m.rec.ident), identity);
    copy_str(m.rec.user, sizeof(m.rec.user), username);
    m.rec.enterprise = 1;
    m.rec.eap_method = (uint8_t)method;
    return post_msg(&m);
}

static bool is_saved(const char *ssid) {
    if (s_mutex == NULL) {
        return false;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool known = find_net(ssid) >= 0;
    xSemaphoreGive(s_mutex);
    return known;
}

bool wifi_manager_select(const char *ssid) {
    if (ssid == NULL || !is_saved(ssid)) {
        return false;
    }
    static wmsg_t m;
    memset(&m, 0, sizeof(m));
    m.type = WMSG_SELECT;
    copy_str(m.rec.ssid, sizeof(m.rec.ssid), ssid);
    return post_msg(&m);
}

bool wifi_manager_forget(const char *ssid) {
    if (ssid == NULL || !is_saved(ssid)) {
        return false;
    }
    static wmsg_t m;
    memset(&m, 0, sizeof(m));
    m.type = WMSG_FORGET;
    copy_str(m.rec.ssid, sizeof(m.rec.ssid), ssid);
    return post_msg(&m);
}

// --- scan -------------------------------------------------------------------------------------------

static int scan_cmp(const void *a, const void *b) {
    return (int)((const wifi_scan_result_t *)b)->rssi - (int)((const wifi_scan_result_t *)a)->rssi;
}

static bool is_enterprise(wifi_auth_mode_t am) {
    return am == WIFI_AUTH_WPA2_ENTERPRISE || am == WIFI_AUTH_WPA3_ENT_192;
}

static void scan_task(void *arg) {
    (void)arg;
    // A scan fails while the STA is in the middle of connecting; try a few times.
    esp_err_t err = ESP_FAIL;
    for (int attempt = 0; attempt < 4; attempt++) {
        wifi_scan_config_t cfg = {0};
        err = esp_wifi_scan_start(&cfg, true);
        if (err == ESP_OK) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(1500));
    }
    if (err == ESP_OK) {
        uint16_t found = 0;
        esp_wifi_scan_get_ap_num(&found);
        if (found > 32) {
            found = 32;
        }
        wifi_ap_record_t *recs = calloc(found > 0 ? found : 1, sizeof(wifi_ap_record_t));
        uint16_t actual = found;
        if (recs != NULL && (found == 0 || esp_wifi_scan_get_ap_records(&actual, recs) == ESP_OK)) {
            wifi_scan_result_t res[SCAN_MAX];
            int n = 0;
            for (int i = 0; i < actual; i++) {
                const char *ssid = (const char *)recs[i].ssid;
                if (ssid[0] == '\0') {
                    continue; // hidden network
                }
                int existing = -1;
                for (int j = 0; j < n; j++) {
                    if (strcmp(res[j].ssid, ssid) == 0) {
                        existing = j;
                        break;
                    }
                }
                if (existing >= 0) {
                    if (recs[i].rssi > res[existing].rssi) {
                        res[existing].rssi = recs[i].rssi;
                        res[existing].channel = recs[i].primary;
                    }
                    continue;
                }
                if (n >= SCAN_MAX) {
                    continue;
                }
                copy_str(res[n].ssid, sizeof(res[n].ssid), ssid);
                res[n].rssi = recs[i].rssi;
                res[n].channel = recs[i].primary;
                res[n].secure = recs[i].authmode != WIFI_AUTH_OPEN;
                res[n].enterprise = is_enterprise(recs[i].authmode);
                res[n].saved = is_saved(ssid);
                n++;
            }
            qsort(res, (size_t)n, sizeof(res[0]), scan_cmp);
            xSemaphoreTake(s_mutex, portMAX_DELAY);
            memcpy(s_scan, res, sizeof(res[0]) * (size_t)n);
            s_scan_count = n;
            xSemaphoreGive(s_mutex);
        } else {
            esp_wifi_clear_ap_list(); // frees the driver's list on our failure path
        }
        free(recs);
    } else {
        ESP_LOGW(TAG, "scan failed: %s", esp_err_to_name(err));
    }
    s_scanning = false;
    vTaskDelete(NULL);
}

bool wifi_manager_scan_start(void) {
    if (s_scanning || s_mutex == NULL) {
        return false;
    }
    s_scanning = true;
    if (xTaskCreate(scan_task, "wifi_scan", WIFI_SIDE_TASK_STACK, NULL, 4, NULL) != pdPASS) {
        s_scanning = false;
        return false;
    }
    return true;
}

int wifi_manager_scan_results(wifi_scan_result_t *out, int max, bool *scanning) {
    if (scanning != NULL) {
        *scanning = s_scanning;
    }
    if (s_mutex == NULL || out == NULL || max <= 0) {
        return 0;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int n = s_scan_count < max ? s_scan_count : max;
    memcpy(out, s_scan, sizeof(out[0]) * (size_t)n);
    xSemaphoreGive(s_mutex);
    return n;
}

bool wifi_manager_set_time_from_client(int64_t unix_ms) {
    if (unix_ms < 1577836800000LL || unix_ms > 4102444800000LL) {
        return false; // before 2020 or after 2100: a broken browser clock
    }
    if (s_status.ntp_synced) {
        return false; // SNTP is more accurate and keeps itself right
    }
    struct timeval tv = {
        .tv_sec = (time_t)(unix_ms / 1000),
        .tv_usec = (suseconds_t)((unix_ms % 1000) * 1000),
    };
    return settimeofday(&tv, NULL) == 0;
}
