#pragma once

// Wi-Fi: VibraShock's manager, taken over almost unchanged (PLAN 7.3).
// - The access point is always on (APSTA): SSID "RD6024-XXXXXX", http://192.168.4.1.
// - Up to 8 saved networks (personal and enterprise), tried most-recently-used first.
// - One reconnect task that never gives up; its backoff grows while the device is in use.
// - Wrong-password flags per network, disconnect reasons in plain words.
// - TX power is lowered only after repeated brownout resets.
// - mDNS: rd6024-xxxxxx.local always, the shared rd6024.local optionally, _http._tcp.
// - SNTP after the first IP, the browser's clock as a fallback.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Default access point password. The UI warns while it is in use (can-tool's default-credential
// warning); it can be changed with PUT /api/wifi/settings (stored in NVS wifi/ap_pass).
#define DEFAULT_AP_PASSWORD "recorder123"

#define WIFI_MAX_SAVED 8

typedef enum {
    WIFI_STA_IDLE,       // no saved network
    WIFI_STA_CONNECTING, // trying (also between passes: it never gives up)
    WIFI_STA_CONNECTED,
} wifi_sta_state_t;

typedef struct {
    wifi_sta_state_t sta_state;
    char sta_ssid[33];
    char ip[16];
    bool ntp_synced;
    char reason[64];       // last disconnect, in plain words ("" = none)
    bool tx_power_reduced; // running at reduced TX power after brownout resets
    bool enterprise;       // the joined/attempted network is WPA2/WPA3-Enterprise
} wifi_status_t;

typedef struct {
    char ssid[33];
    bool enterprise;
    bool connected;      // the network joined right now
    bool wrong_password; // the last attempt was refused (changed password?)
    int64_t last_ok_unix; // last successful connection (Unix s), 0 = unknown
} wifi_saved_info_t;

typedef struct {
    char ssid[33];
    int8_t rssi;
    uint8_t channel;
    bool secure;
    bool enterprise;
    bool saved;
} wifi_scan_result_t;

typedef enum {
    WIFI_EAP_AUTO = 0, // PEAP or TTLS, as the server offers (both with MSCHAPv2 inside)
    WIFI_EAP_PEAP = 1,
    WIFI_EAP_TTLS = 2,
} wifi_eap_method_t;

typedef enum {
    WIFI_MGR_EV_CONNECTED,    // detail: SSID
    WIFI_MGR_EV_DISCONNECTED, // detail: reason in plain words
    WIFI_MGR_EV_TIME_SYNCED,  // detail: ""
} wifi_mgr_event_t;

typedef void (*wifi_mgr_event_cb_t)(wifi_mgr_event_t ev, const char *detail);
typedef bool (*wifi_mgr_busy_fn_t)(void);

// Brings up the AP, mDNS and the reconnect task. Call once after nvs_flash_init(). Returns false
// if Wi-Fi could not start at all (the firmware keeps running without it).
bool wifi_manager_start(void);

// Optional hooks, set before wifi_manager_start():
// - event callback (LED, event ring);
// - "device in use" (output on, engine running): the reconnect backoff then grows, so the AP
//   stays smooth for the person using it.
void wifi_manager_set_event_cb(wifi_mgr_event_cb_t cb);
void wifi_manager_set_busy_fn(wifi_mgr_busy_fn_t fn);

void wifi_manager_get_status(wifi_status_t *out);

// Live RSSI of the joined AP; false when not connected.
bool wifi_manager_get_rssi(int8_t *out);

// Number of stations on our access point.
int wifi_manager_ap_clients(void);

void wifi_manager_get_hostname(char *out, size_t len); // "rd6024-1a2b3c"
void wifi_manager_get_ap_ssid(char *out, size_t len);  // "RD6024-1A2B3C"
bool wifi_manager_ap_password_is_default(void);

// Changes the AP password (8..63 printable ASCII). Applied at once (AP clients reconnect).
bool wifi_manager_set_ap_password(const char *password);

bool wifi_manager_get_mdns_shared(void);
void wifi_manager_set_mdns_shared(bool enabled);

// Saved networks, most recently used first. Returns the count.
int wifi_manager_get_saved(wifi_saved_info_t *out, int max);

// Adds or updates a personal network and connects to it (asynchronously).
bool wifi_manager_connect(const char *ssid, const char *password);

// Adds or updates an enterprise network. identity may be NULL/"" (then the username is used as
// the outer identity). The server certificate is not checked (no CA configured), like a typical
// phone setup.
bool wifi_manager_connect_enterprise(const char *ssid, wifi_eap_method_t method,
                                     const char *identity, const char *username,
                                     const char *password);

// Connects to a saved network now. False if it is not saved.
bool wifi_manager_select(const char *ssid);

// Forgets a saved network. False if it is not saved.
bool wifi_manager_forget(const char *ssid);

// Stamps "device in use" (the web UI's status poll calls it).
void wifi_manager_note_activity(void);

// Starts a scan in the background. False if one is already running.
bool wifi_manager_scan_start(void);

// Results of the last scan, strongest first, SSIDs merged. Returns the count; *scanning is true
// while a scan runs (results are then the previous ones).
int wifi_manager_scan_results(wifi_scan_result_t *out, int max, bool *scanning);

// Sets the clock from the browser (Unix ms). Ignored once SNTP has synced, and for values before
// 2020 or after 2100. Returns true if the clock was set.
bool wifi_manager_set_time_from_client(int64_t unix_ms);

#ifdef __cplusplus
}
#endif
