// System part of the REST API (docs/spec/api.md): info, status, health, events, configuration,
// reboot, admin, Wi-Fi, time, OTA.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "admin.h"
#include "api.h"
#include "benchlink_service.h"
#include "device_id.h"
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_idf_version.h"
#include "esp_ota_ops.h"
#include "esp_psram.h"
#include "health.h"
#include "http_util.h"
#include "instruments.h"
#include "led.h"
#include "mem.h"
#include "mqtt_service.h"
#include "notifier.h"
#include "ota.h"
#include "ota_github.h"
#include "psu_service.h"
#include "sdkconfig.h"
#include "timeutil.h"
#include "version.h"
#include "web_server.h"
#include "wifi_manager.h"

#define PSU_JSON_LEN 8192 // the supply part of /api/status: a charge, a run and the auto-off fit
#define CONFIG_BODY_MAX (16 * 1024)

// Adds `key` as a string, or null when the string is empty.
static void add_str_or_null(cJSON *o, const char *key, const char *s) {
    if (s != NULL && s[0] != '\0') {
        cJSON_AddStringToObject(o, key, s);
    } else {
        cJSON_AddNullToObject(o, key);
    }
}

static void add_utc(cJSON *o, const char *key, int64_t unix_ms) {
    char iso[32];
    if (time_format_iso(unix_ms, iso, sizeof(iso))) {
        cJSON_AddStringToObject(o, key, iso);
    } else {
        cJSON_AddNullToObject(o, key);
    }
}

// Moves every member of the JSON object text `json` into `dst`. False if it does not parse.
static bool merge_object(cJSON *dst, const char *json) {
    cJSON *src = cJSON_Parse(json);
    if (!cJSON_IsObject(src)) {
        cJSON_Delete(src);
        return false;
    }
    cJSON *it = src->child;
    while (it != NULL) {
        cJSON *next = it->next;
        cJSON_DetachItemViaPointer(src, it);
        cJSON_AddItemToObject(dst, it->string, it); // copies the key, frees the old one
        it = next;
    }
    cJSON_Delete(src);
    return true;
}

static const char *body_str(const cJSON *o, const char *key) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

// ------------------------------------------------------------------------------------------------
// GET /api/info

static esp_err_t handler_info(httpd_req_t *req) {
    cJSON *o = cJSON_CreateObject();
    const esp_app_desc_t *app = esp_app_get_description();
    char build[40];
    snprintf(build, sizeof(build), "%s %s", app->date, app->time);
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    char chip_str[32];
    snprintf(chip_str, sizeof(chip_str), "%s v%d.%d", CONFIG_IDF_TARGET, chip.revision / 100,
             chip.revision % 100);
    uint32_t flash = 0;
    esp_flash_get_size(NULL, &flash);
    size_t psram = esp_psram_is_initialized() ? esp_psram_get_size() : 0;
    char devid[16], host[32];
    device_id_str(devid, sizeof(devid));
    wifi_manager_get_hostname(host, sizeof(host));
    const esp_partition_t *run = esp_ota_get_running_partition();

    cJSON_AddStringToObject(o, "name", FIRMWARE_NAME);
    cJSON_AddStringToObject(o, "version", FIRMWARE_VERSION);
    cJSON_AddStringToObject(o, "build", build);
    cJSON_AddStringToObject(o, "idf", esp_get_idf_version());
    cJSON_AddStringToObject(o, "chip", chip_str);
    cJSON_AddNumberToObject(o, "flash_mb", (double)flash / (1024.0 * 1024.0));
    cJSON_AddNumberToObject(o, "psram_mb", (double)psram / (1024.0 * 1024.0));
    cJSON_AddStringToObject(o, "device_id", devid);
    cJSON_AddStringToObject(o, "hostname", host);
    add_str_or_null(o, "partition", run != NULL ? run->label : NULL);
    add_str_or_null(o, "ui_hash", web_server_ui_hash());
    return http_send_cjson(req, 200, o);
}

// ------------------------------------------------------------------------------------------------
// GET /api/status (polled every 1 s by the UI)

static void add_wifi_status(cJSON *o) {
    wifi_status_t ws;
    wifi_manager_get_status(&ws);
    cJSON *w = cJSON_AddObjectToObject(o, "wifi");
    cJSON *sta = cJSON_AddObjectToObject(w, "sta");
    bool connected = ws.sta_state == WIFI_STA_CONNECTED;
    cJSON_AddBoolToObject(sta, "connected", connected);
    add_str_or_null(sta, "ssid", ws.sta_ssid);
    int8_t rssi;
    if (connected && wifi_manager_get_rssi(&rssi)) {
        cJSON_AddNumberToObject(sta, "rssi", rssi);
    } else {
        cJSON_AddNullToObject(sta, "rssi");
    }
    add_str_or_null(sta, "ip", connected ? ws.ip : NULL);
    cJSON *ap = cJSON_AddObjectToObject(w, "ap");
    char ssid[33];
    wifi_manager_get_ap_ssid(ssid, sizeof(ssid));
    cJSON_AddStringToObject(ap, "ssid", ssid);
    cJSON_AddStringToObject(ap, "ip", "192.168.4.1");
    cJSON_AddNumberToObject(ap, "clients", wifi_manager_ap_clients());
}

static esp_err_t handler_status(httpd_req_t *req) {
    wifi_manager_note_activity();
    cJSON *o = cJSON_CreateObject();
    int64_t t_ms = time_ms_since_boot();
    cJSON_AddNumberToObject(o, "t_ms", (double)t_ms);
    add_utc(o, "utc", 0);
    cJSON_AddNumberToObject(o, "uptime_s", (double)(t_ms / 1000));
    cJSON *fw = cJSON_AddObjectToObject(o, "fw");
    cJSON_AddStringToObject(fw, "version", FIRMWARE_VERSION);
    add_str_or_null(fw, "ui_hash", web_server_ui_hash());
    add_wifi_status(o);

    char *buf = mem_alloc_ext(PSU_JSON_LEN);
    if (buf != NULL && psu_service_status_json(buf, PSU_JSON_LEN) > 0) {
        merge_object(o, buf);
    }
    free(buf);

    cJSON_AddBoolToObject(o, "admin", admin_check(req));
    cJSON_AddNullToObject(o, "sd"); // no SD card support yet (PLAN 9.2)
    health_add_heap_json(o, "heap");
    // Default credentials still in use: the UI shows a warning (can-tool).
    cJSON *sec = cJSON_AddObjectToObject(o, "security");
    cJSON_AddBoolToObject(sec, "pin_required", admin_pin_required());
    cJSON_AddBoolToObject(sec, "default_pin", admin_pin_is_default());
    cJSON_AddBoolToObject(sec, "default_ap_password", wifi_manager_ap_password_is_default());
    return http_send_cjson(req, 200, o);
}

// ------------------------------------------------------------------------------------------------
// GET /api/health, GET /api/events

static esp_err_t handler_health(httpd_req_t *req) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "uptime_s", (double)(time_ms_since_boot() / 1000));
    health_add_json(o);
    return http_send_cjson(req, 200, o);
}

static esp_err_t handler_events(httpd_req_t *req) {
    char v[12];
    int limit = 100;
    if (http_query_str(req, "limit", v, sizeof(v))) {
        limit = atoi(v);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    psu_service_events(limit, http_chunk_writer, req);
    return httpd_resp_send_chunk(req, NULL, 0);
}

// ------------------------------------------------------------------------------------------------
// GET/PUT /api/config: the whole configuration as JSON (a backup; no passwords)

static esp_err_t handler_config_get(httpd_req_t *req) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "format", 1);
    cJSON_AddStringToObject(o, "firmware", FIRMWARE_VERSION);
    cJSON *w = cJSON_AddObjectToObject(o, "wifi");
    cJSON_AddBoolToObject(w, "mdns_shared", wifi_manager_get_mdns_shared());
    cJSON *nets = cJSON_AddArrayToObject(w, "networks"); // names only, no passwords
    wifi_saved_info_t saved[WIFI_MAX_SAVED];
    int n = wifi_manager_get_saved(saved, WIFI_MAX_SAVED);
    for (int i = 0; i < n; i++) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "ssid", saved[i].ssid);
        cJSON_AddBoolToObject(e, "enterprise", saved[i].enterprise);
        cJSON_AddItemToArray(nets, e);
    }
    char *buf = mem_alloc_ext(PSU_JSON_LEN);
    cJSON *psu = NULL;
    if (buf != NULL && psu_service_config_json(buf, PSU_JSON_LEN) > 0) {
        psu = cJSON_Parse(buf);
    }
    free(buf);
    if (psu != NULL) {
        cJSON_AddItemToObject(o, "psu", psu);
    } else {
        cJSON_AddNullToObject(o, "psu");
    }
    // Not in the backup: "Offer pre-releases". A restore must not switch it on.
    // The instrument interfaces, MQTT, the notifications and Benchlink, as their PUTs take them. No secrets:
    // the MQTT password and certificate, the ntfy token, the webhook secret and the Benchlink device
    // key are not in a backup.
    // The ntfy topic and the webhook address only in a backup taken with admin.
    cJSON *parts[4] = {instruments_backup_json(), mqtt_backup_json(), notifier_backup_json(admin_check(req)),
                       benchlink_backup_json()};
    const char *keys[4] = {"interfaces", "mqtt", "notify", "benchlink"};
    for (size_t k = 0; k < 4; k++) {
        if (parts[k] != NULL) {
            cJSON_AddItemToObject(o, keys[k], parts[k]);
        } else {
            cJSON_AddNullToObject(o, keys[k]);
        }
    }
    return http_send_cjson(req, 200, o);
}

static esp_err_t handler_config_put(httpd_req_t *req) {
    if (!http_require_admin(req)) {
        return ESP_OK;
    }
    cJSON *o = http_read_json(req, CONFIG_BODY_MAX);
    if (o == NULL) {
        return ESP_FAIL; // answered (Connection: close): the rest of the body is not read
    }
    if (benchlink_pairing() && cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(o, "benchlink"))) {
        cJSON_Delete(o); // before anything is applied, not after half of it
        return http_send_error(req, 409, "The controller is being paired with Benchlink. Try again in a moment. Nothing was restored.");
    }
    const cJSON *w = cJSON_GetObjectItemCaseSensitive(o, "wifi");
    const cJSON *shared = cJSON_GetObjectItemCaseSensitive(w, "mdns_shared");
    if (cJSON_IsBool(shared)) {
        wifi_manager_set_mdns_shared(cJSON_IsTrue(shared));
    }
    // Saved networks are not restored: the backup has no passwords.
    const cJSON *psu = cJSON_GetObjectItemCaseSensitive(o, "psu");
    int status = 200;
    char err[200] = "";
    if (cJSON_IsObject(psu)) {
        char *text = cJSON_PrintUnformatted(psu);
        if (text == NULL) {
            cJSON_Delete(o);
            return http_send_error(req, 500, "Out of memory.");
        }
        status = psu_service_config_apply(text, err, sizeof(err));
        cJSON_free(text);
    }
    // Then the interfaces, MQTT and the notifications (each its own PUT; secrets stay as they are).
    const struct {
        const char *key;
        int (*fn)(const cJSON *, char *, size_t);
    } parts[] = {{"interfaces", instruments_put}, {"mqtt", mqtt_put}, {"notify", notifier_put},
                 {"benchlink", benchlink_restore}};
    for (size_t k = 0; k < sizeof(parts) / sizeof(parts[0]) && status == 200; k++) {
        const cJSON *p = cJSON_GetObjectItemCaseSensitive(o, parts[k].key);
        if (cJSON_IsObject(p)) {
            status = parts[k].fn(p, err, sizeof(err));
        }
    }
    cJSON_Delete(o);
    if (status != 200) {
        return http_send_error(req, status, err);
    }
    psu_service_event(PSU_EV_INFO, "config_restored", "The configuration was restored.");
    return http_send_ok(req);
}

// ------------------------------------------------------------------------------------------------
// POST /api/system/reboot, /api/time

static esp_err_t handler_reboot(httpd_req_t *req) {
    if (!http_require_admin(req)) {
        return ESP_OK;
    }
    psu_service_event(PSU_EV_INFO, "reboot", "Restarting the controller.");
    http_send_ok(req);
    ota_schedule_reboot(); // 1.5 s, after the answer went out
    return ESP_OK;
}

// POST /api/time {"unix_ms"}: the browser's clock, used only until SNTP has synced.
static esp_err_t handler_time(httpd_req_t *req) {
    cJSON *o = http_read_json(req, HTTP_BODY_MAX);
    if (o == NULL) {
        return ESP_FAIL; // answered (Connection: close): the rest of the body is not read
    }
    const cJSON *ms = cJSON_GetObjectItemCaseSensitive(o, "unix_ms");
    bool set = cJSON_IsNumber(ms) && wifi_manager_set_time_from_client((int64_t)ms->valuedouble);
    cJSON_Delete(o);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "set", set);
    return http_send_cjson(req, 200, r);
}

// ------------------------------------------------------------------------------------------------
// Admin

static esp_err_t handler_admin_unlock(httpd_req_t *req) {
    cJSON *o = http_read_json(req, HTTP_BODY_MAX);
    if (o == NULL) {
        return ESP_FAIL; // answered (Connection: close): the rest of the body is not read
    }
    const char *pin = body_str(o, "pin");
    char cookie[128], err[96];
    int status = admin_unlock(pin != NULL ? pin : "", cookie, sizeof(cookie), err, sizeof(err));
    cJSON_Delete(o);
    if (status != 200) {
        return http_send_error(req, status, err);
    }
    httpd_resp_set_hdr(req, "Set-Cookie", cookie); // cookie lives until the send below
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "admin", true);
    cJSON_AddNumberToObject(r, "expires_s", ADMIN_SESSION_S);
    cJSON_AddBoolToObject(r, "default_pin", admin_pin_is_default());
    return http_send_cjson(req, 200, r);
}

static esp_err_t handler_admin_lock(httpd_req_t *req) {
    char cookie[128];
    admin_lock(req, cookie, sizeof(cookie));
    httpd_resp_set_hdr(req, "Set-Cookie", cookie);
    return http_send_json(req, 200, "{\"admin\":false}", 0);
}

// POST /api/admin/pin {"old", "new"}: needs an admin session and the old PIN.
static esp_err_t handler_admin_pin(httpd_req_t *req) {
    if (!http_require_admin(req)) {
        return ESP_OK;
    }
    cJSON *o = http_read_json(req, HTTP_BODY_MAX);
    if (o == NULL) {
        return ESP_FAIL; // answered (Connection: close): the rest of the body is not read
    }
    const char *old_pin = body_str(o, "old");
    const char *new_pin = body_str(o, "new");
    esp_err_t r;
    if (!admin_verify_pin(old_pin)) {
        r = http_send_error(req, 401, "The current PIN is wrong.");
    } else if (!admin_pin_valid(new_pin)) {
        r = http_send_error(req, 422, "The new PIN must be 4 to 12 digits.");
    } else if (!admin_set_pin(new_pin, req)) {
        r = http_send_error(req, 500, "The PIN could not be saved.");
    } else {
        psu_service_event(PSU_EV_INFO, "pin_changed", "The admin PIN was changed.");
        r = http_send_ok(req);
    }
    cJSON_Delete(o);
    return r;
}

// POST /api/admin/required {"on": bool, "pin"}: switches the PIN on (with a new PIN, which every
// later change asks for) or off. Needs admin rights: the PIN while it is on, nothing while off.
static esp_err_t handler_admin_required(httpd_req_t *req) {
    if (!http_require_admin(req)) {
        return ESP_OK;
    }
    cJSON *o = http_read_json(req, HTTP_BODY_MAX);
    if (o == NULL) {
        return ESP_FAIL; // answered (Connection: close): the rest of the body is not read
    }
    const cJSON *on = cJSON_GetObjectItemCaseSensitive(o, "on");
    esp_err_t r;
    if (!cJSON_IsBool(on)) {
        r = http_send_error(req, 422, "Say whether the PIN is on: {\"on\": true} or false.");
    } else {
        char err[96] = "";
        const bool want = cJSON_IsTrue(on);
        const int status = admin_set_required(want, body_str(o, "pin"), err, sizeof(err));
        if (status != 200) {
            r = http_send_error(req, status, err);
        } else {
            psu_service_event(PSU_EV_INFO, "pin_required",
                              want ? "The admin PIN was switched on." : "The admin PIN was switched off.");
            cJSON *a = cJSON_CreateObject();
            cJSON_AddBoolToObject(a, "pin_required", want);
            cJSON_AddBoolToObject(a, "admin", admin_check(req));
            r = http_send_cjson(req, 200, a);
        }
    }
    cJSON_Delete(o);
    return r;
}

// ------------------------------------------------------------------------------------------------
// Wi-Fi

static esp_err_t handler_wifi_get(httpd_req_t *req) {
    cJSON *o = cJSON_CreateObject();
    cJSON *saved_arr = cJSON_AddArrayToObject(o, "saved");
    wifi_saved_info_t saved[WIFI_MAX_SAVED];
    int n = wifi_manager_get_saved(saved, WIFI_MAX_SAVED);
    for (int i = 0; i < n; i++) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "ssid", saved[i].ssid);
        cJSON_AddBoolToObject(e, "enterprise", saved[i].enterprise);
        add_utc(e, "last_ok_utc", saved[i].last_ok_unix > 0 ? saved[i].last_ok_unix * 1000 : -1);
        cJSON_AddBoolToObject(e, "wrong_password", saved[i].wrong_password);
        cJSON_AddBoolToObject(e, "connected", saved[i].connected);
        cJSON_AddItemToArray(saved_arr, e);
    }
    add_wifi_status(o); // adds "wifi": {"sta", "ap"}; lift them to the top level
    cJSON *w = cJSON_DetachItemFromObjectCaseSensitive(o, "wifi");
    cJSON_AddItemToObject(o, "sta", cJSON_DetachItemFromObjectCaseSensitive(w, "sta"));
    cJSON *ap = cJSON_DetachItemFromObjectCaseSensitive(w, "ap");
    cJSON_AddBoolToObject(ap, "default_password", wifi_manager_ap_password_is_default());
    cJSON_AddItemToObject(o, "ap", ap);
    cJSON_Delete(w);
    wifi_status_t ws;
    wifi_manager_get_status(&ws);
    add_str_or_null(o, "reason", ws.reason);
    cJSON_AddBoolToObject(o, "tx_power_reduced", ws.tx_power_reduced);
    cJSON_AddBoolToObject(o, "time_synced", ws.ntp_synced);
    cJSON *m = cJSON_AddObjectToObject(o, "mdns");
    char host[32];
    wifi_manager_get_hostname(host, sizeof(host));
    cJSON_AddStringToObject(m, "hostname", host);
    cJSON_AddBoolToObject(m, "shared", wifi_manager_get_mdns_shared());
    return http_send_cjson(req, 200, o);
}

static esp_err_t handler_wifi_scan_start(httpd_req_t *req) {
    bool started = wifi_manager_scan_start();
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "scanning", true);
    cJSON_AddBoolToObject(r, "started", started);
    return http_send_cjson(req, 202, r);
}

// 200 with the results; while a scan runs 202 {"scanning": true, "results": [previous]}.
static esp_err_t handler_wifi_scan_get(httpd_req_t *req) {
    wifi_scan_result_t res[24];
    bool scanning = false;
    int n = wifi_manager_scan_results(res, 24, &scanning);
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < n; i++) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "ssid", res[i].ssid);
        cJSON_AddNumberToObject(e, "rssi", res[i].rssi);
        cJSON_AddNumberToObject(e, "channel", res[i].channel);
        cJSON_AddBoolToObject(e, "secure", res[i].secure);
        cJSON_AddBoolToObject(e, "enterprise", res[i].enterprise);
        cJSON_AddBoolToObject(e, "saved", res[i].saved);
        cJSON_AddItemToArray(arr, e);
    }
    if (!scanning) {
        return http_send_cjson(req, 200, arr);
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "scanning", true);
    cJSON_AddItemToObject(o, "results", arr); // the previous results
    return http_send_cjson(req, 202, o);
}

static esp_err_t handler_wifi_add(httpd_req_t *req) {
    if (!http_require_admin(req)) {
        return ESP_OK;
    }
    cJSON *o = http_read_json(req, HTTP_BODY_MAX);
    if (o == NULL) {
        return ESP_FAIL; // answered (Connection: close): the rest of the body is not read
    }
    const char *ssid = body_str(o, "ssid");
    const cJSON *eap = cJSON_GetObjectItemCaseSensitive(o, "eap");
    bool ok;
    if (ssid == NULL || ssid[0] == '\0' || strlen(ssid) > 32) {
        cJSON_Delete(o);
        return http_send_error(req, 422, "The network name needs 1 to 32 characters.");
    }
    if (cJSON_IsObject(eap)) {
        const char *method = body_str(eap, "method");
        wifi_eap_method_t m = WIFI_EAP_AUTO;
        if (method != NULL && strcmp(method, "peap") == 0) {
            m = WIFI_EAP_PEAP;
        } else if (method != NULL && strcmp(method, "ttls") == 0) {
            m = WIFI_EAP_TTLS;
        }
        ok = wifi_manager_connect_enterprise(ssid, m, body_str(eap, "identity"),
                                             body_str(eap, "username"), body_str(eap, "password"));
    } else {
        const char *pass = body_str(o, "password");
        if (pass != NULL && pass[0] != '\0' && (strlen(pass) < 8 || strlen(pass) > 64)) {
            cJSON_Delete(o);
            return http_send_error(req, 422, "A Wi-Fi password has 8 to 64 characters.");
        }
        ok = wifi_manager_connect(ssid, pass);
    }
    cJSON_Delete(o);
    if (!ok) {
        return http_send_error(req, 422, "The network could not be saved (check the fields).");
    }
    return http_send_ok(req);
}

// "/api/wifi/networks/<ssid>[/connect]" -> ssid (URL-decoded). False if missing.
static bool ssid_from_path(httpd_req_t *req, char *out, size_t len, bool *connect) {
    const char *p = req->uri + strlen("/api/wifi/networks/");
    size_t n = strcspn(p, "?");
    char tmp[128];
    if (n == 0 || n >= sizeof(tmp)) {
        return false;
    }
    memcpy(tmp, p, n);
    tmp[n] = '\0';
    *connect = false;
    size_t tl = strlen(tmp);
    if (tl > 8 && strcmp(tmp + tl - 8, "/connect") == 0) {
        tmp[tl - 8] = '\0';
        *connect = true;
    }
    http_url_decode(tmp);
    if (tmp[0] == '\0' || strlen(tmp) >= len) {
        return false;
    }
    snprintf(out, len, "%s", tmp);
    return true;
}

static esp_err_t handler_wifi_delete(httpd_req_t *req) {
    if (!http_require_admin(req)) {
        return ESP_OK;
    }
    char ssid[33];
    bool connect;
    if (!ssid_from_path(req, ssid, sizeof(ssid), &connect) || connect) {
        return http_send_error(req, 404, "No such network.");
    }
    if (!wifi_manager_forget(ssid)) {
        return http_send_error(req, 404, "This network is not saved.");
    }
    return http_send_ok(req);
}

// POST /api/wifi/networks/<ssid>/connect: switch to a saved network now.
static esp_err_t handler_wifi_connect(httpd_req_t *req) {
    if (!http_require_admin(req)) {
        return ESP_OK;
    }
    char ssid[33];
    bool connect;
    if (!ssid_from_path(req, ssid, sizeof(ssid), &connect) || !connect) {
        return http_send_error(req, 404, "There is no such API endpoint.");
    }
    if (!wifi_manager_select(ssid)) {
        return http_send_error(req, 404, "This network is not saved.");
    }
    return http_send_ok(req);
}

// PUT /api/wifi/settings {"ap_password"?, "mdns_shared"?}
static esp_err_t handler_wifi_settings(httpd_req_t *req) {
    if (!http_require_admin(req)) {
        return ESP_OK;
    }
    cJSON *o = http_read_json(req, HTTP_BODY_MAX);
    if (o == NULL) {
        return ESP_FAIL; // answered (Connection: close): the rest of the body is not read
    }
    const char *pass = body_str(o, "ap_password");
    const cJSON *shared = cJSON_GetObjectItemCaseSensitive(o, "mdns_shared");
    if (pass != NULL && !wifi_manager_set_ap_password(pass)) {
        cJSON_Delete(o);
        return http_send_error(req, 422,
                               "The access point password needs 8 to 63 printable characters.");
    }
    if (cJSON_IsBool(shared)) {
        wifi_manager_set_mdns_shared(cJSON_IsTrue(shared));
    }
    cJSON_Delete(o);
    return http_send_ok(req);
}

// ------------------------------------------------------------------------------------------------
// OTA

#define OTA_RECV_CHUNK 4096
#define OTA_UPLOAD_DEADLINE_MS 120000 // a whole upload; a slow or stalled client cannot hold httpd longer

// Answers and closes the connection without reading the rest of the body (ESP_FAIL makes httpd
// close the socket instead of draining megabytes of firmware).
static esp_err_t upload_refuse(httpd_req_t *req, int status, const char *msg) {
    httpd_resp_set_hdr(req, "Connection", "close");
    http_send_error(req, status, msg);
    return ESP_FAIL;
}

// POST /api/ota/upload: the raw .bin as the body. Runs on the httpd task: ESP-IDF 5.2 purges an
// unread request body when a handler returns, so the upload cannot be handed to a worker. While
// it runs no other request is served, network STOP included, so it is refused while the output
// is on or an engine owns it, and limited to 120 s. The physical STOP button always works.
static esp_err_t handler_ota_upload(httpd_req_t *req) {
    // Every refusal is decided before a byte of the body is read.
    if (!admin_check(req)) {
        return upload_refuse(req, 401, "This needs the admin PIN.");
    }
    int content_len = (int)req->content_len;
    if (content_len <= 0) {
        return upload_refuse(req, 400, "The upload is empty.");
    }
    char err[96];
    if (psu_service_owns_output_engine(err, sizeof(err))) {
        return upload_refuse(req, 409, err);
    }
    if (psu_service_output_on()) {
        return upload_refuse(req, 409,
                             "The output is on. Switch it off before uploading firmware: STOP from the web "
                             "page cannot work during an upload.");
    }
    if (!ota_begin((uint32_t)content_len, OTA_SRC_UPLOAD, err, sizeof(err))) {
        return upload_refuse(req, 409, err);
    }
    psu_service_event(PSU_EV_INFO, "ota_started", "A firmware upload started.");
    char *buf = malloc(OTA_RECV_CHUNK);
    if (buf == NULL) {
        ota_abort("Out of memory.");
        return upload_refuse(req, 500, "Out of memory.");
    }
    const int64_t deadline = time_ms_since_boot() + OTA_UPLOAD_DEADLINE_MS;
    int remaining = content_len;
    bool ok = true;
    while (remaining > 0) {
        if (time_ms_since_boot() > deadline) {
            ota_abort("The upload took longer than 120 s.");
            ok = false;
            break;
        }
        int want = remaining < OTA_RECV_CHUNK ? remaining : OTA_RECV_CHUNK;
        int r = httpd_req_recv(req, buf, want);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue; // 5 s without data (recv_wait_timeout); the deadline ends it
        }
        if (r <= 0) {
            ota_abort("The upload was interrupted.");
            ok = false;
            break;
        }
        if (!ota_write(buf, (size_t)r)) {
            ok = false;
            break;
        }
        remaining -= r;
    }
    free(buf);
    if (ok) {
        ok = ota_end(); // the whole body was read; a normal answer is fine
        if (!ok) {
            ota_status_t st;
            ota_get_status(&st);
            psu_service_event(PSU_EV_WARNING, "ota_failed", st.error);
            led_event(LED_EV_ERROR);
            return http_send_error(req, 400, st.error[0] ? st.error : "The update failed.");
        }
    } else {
        ota_status_t st;
        ota_get_status(&st);
        psu_service_event(PSU_EV_WARNING, "ota_failed", st.error);
        led_event(LED_EV_ERROR);
        // Body not fully read: answer and close, so httpd does not drain the rest.
        return upload_refuse(req, 400, st.error[0] ? st.error : "The update failed.");
    }
    psu_service_event(PSU_EV_INFO, "ota_installed",
                      "New firmware installed from an upload. Restarting.");
    led_event(LED_EV_OTA_DONE);
    http_send_ok(req);
    ota_schedule_reboot();
    return ESP_OK;
}

// POST /api/ota/check: starts a check of GitHub Releases on the OTA task and answers 202 at once.
// The answer is never sent from that task (in ESP-IDF 5.2 an async request shares the server's
// response headers, so sending from another task is unsafe); GET /api/ota/check reads the result.
static esp_err_t handler_ota_check_start(httpd_req_t *req) {
    char err[120];
    if (!ota_github_start_check(err, sizeof(err))) {
        return http_send_error(req, 409, err);
    }
    return http_send_json(req, 202, "{\"state\":\"checking\"}", 0);
}

// GET /api/ota/check: the last check.
static esp_err_t handler_ota_check_get(httpd_req_t *req) {
    static ota_github_check_t r; // httpd is one task; keeps ~800 bytes off its stack
    ota_github_check_state_t state;
    ota_github_get_check(&r, &state);
    static const char *const kStates[] = {"idle", "checking", "done", "error"};
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "state", kStates[state]);
    cJSON_AddStringToObject(o, "current", r.current);
    const bool have = state == OTA_GH_CHECK_DONE;
    add_str_or_null(o, "latest", have ? r.latest : NULL);
    cJSON_AddBoolToObject(o, "newer", have && r.newer);
    cJSON_AddBoolToObject(o, "prerelease", have && r.prerelease);
    cJSON_AddBoolToObject(o, "prereleases", ota_github_get_prereleases()); // the setting
    cJSON_AddBoolToObject(o, "installable", have && r.newer && r.asset_url[0] != '\0');
    if (have && r.size > 0) {
        cJSON_AddNumberToObject(o, "size", r.size);
    } else {
        cJSON_AddNullToObject(o, "size");
    }
    add_str_or_null(o, "url", have ? r.page_url : NULL);
    add_str_or_null(o, "error", state == OTA_GH_CHECK_ERROR ? r.error : NULL);
    return http_send_cjson(req, 200, o);
}

// PUT /api/ota/settings {"prereleases": bool}: whether checks and installs also take pre-releases.
static esp_err_t handler_ota_settings(httpd_req_t *req) {
    if (!http_require_admin(req)) {
        return ESP_OK;
    }
    cJSON *o = http_read_json(req, HTTP_BODY_MAX);
    if (o == NULL) {
        return ESP_FAIL; // answered (Connection: close): the rest of the body is not read
    }
    const cJSON *pre = cJSON_GetObjectItemCaseSensitive(o, "prereleases");
    const bool valid = cJSON_IsBool(pre);
    const bool on = cJSON_IsTrue(pre);
    cJSON_Delete(o);
    if (!valid) {
        return http_send_error(req, 422, "Say whether to offer pre-releases: {\"prereleases\": true} or false.");
    }
    char err[96];
    if (!ota_github_set_prereleases(on, err, sizeof(err))) {
        return http_send_error(req, 409, err);
    }
    psu_service_event(PSU_EV_INFO, "ota_prereleases",
                      on ? "Updates now include pre-releases." : "Updates offer full releases only.");
    return http_send_json(req, 200, on ? "{\"prereleases\":true}" : "{\"prereleases\":false}", 0);
}

static esp_err_t handler_ota_install(httpd_req_t *req) {
    if (!http_require_admin(req)) {
        return ESP_OK;
    }
    cJSON *o = http_read_json(req, HTTP_BODY_MAX);
    if (o == NULL) {
        return ESP_FAIL; // answered (Connection: close): the rest of the body is not read
    }
    char version[32] = "";
    const char *v = body_str(o, "version");
    if (v != NULL && strlen(v) < sizeof(version)) {
        snprintf(version, sizeof(version), "%s", v);
    }
    cJSON_Delete(o);
    if (version[0] == '\0') {
        return http_send_error(req, 422, "Say which version to install, as the check showed it: {\"version\": \"0.1.2\"}.");
    }
    char err[96];
    if (!ota_github_start_install(version, err, sizeof(err))) {
        return http_send_error(req, 409, err);
    }
    psu_service_event(PSU_EV_INFO, "ota_started", "Installing an update from GitHub.");
    return http_send_json(req, 202, "{\"ok\":true}", 0);
}

static esp_err_t handler_ota_status(httpd_req_t *req) {
    ota_status_t st;
    ota_get_status(&st);
    ota_github_phase_t phase;
    char gh_err[160];
    ota_github_get_status(&phase, gh_err, sizeof(gh_err));

    const char *state = "idle";
    const char *error = NULL;
    if (st.state == OTA_WRITING) {
        state = "writing";
    } else if (st.state == OTA_DONE || phase == OTA_GH_DONE) {
        state = "done"; // before "downloading": the GitHub task is still alive until the reboot
    } else if (phase == OTA_GH_DOWNLOADING) {
        state = "downloading";
    } else if (gh_err[0] != '\0') {
        state = "error";
        error = gh_err;
    } else if (st.state == OTA_ERROR) {
        state = "error";
        error = st.error;
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "state", state);
    if (st.state == OTA_WRITING && st.total_bytes > 0) {
        cJSON_AddNumberToObject(o, "progress", (double)st.bytes_written / (double)st.total_bytes);
    } else if (st.state == OTA_DONE) {
        cJSON_AddNumberToObject(o, "progress", 1);
    } else {
        cJSON_AddNullToObject(o, "progress");
    }
    add_str_or_null(o, "error", error);
    if (st.state == OTA_IDLE && phase == OTA_GH_IDLE) {
        cJSON_AddNullToObject(o, "source");
    } else {
        cJSON_AddStringToObject(o, "source", st.source == OTA_SRC_GITHUB || phase != OTA_GH_IDLE
                                                 ? "github"
                                                 : "upload");
    }
    cJSON_AddStringToObject(o, "partition", st.running_partition);
    cJSON_AddBoolToObject(o, "available", st.available);
    return http_send_cjson(req, 200, o);
}

// ------------------------------------------------------------------------------------------------

const httpd_uri_t API_SYSTEM_ROUTES[] = {
    {.uri = "/api/info", .method = HTTP_GET, .handler = handler_info},
    {.uri = "/api/status", .method = HTTP_GET, .handler = handler_status},
    {.uri = "/api/health", .method = HTTP_GET, .handler = handler_health},
    {.uri = "/api/events", .method = HTTP_GET, .handler = handler_events},
    {.uri = "/api/config", .method = HTTP_GET, .handler = handler_config_get},
    {.uri = "/api/config", .method = HTTP_PUT, .handler = handler_config_put},
    {.uri = "/api/system/reboot", .method = HTTP_POST, .handler = handler_reboot},
    {.uri = "/api/time", .method = HTTP_POST, .handler = handler_time},
    {.uri = "/api/admin/unlock", .method = HTTP_POST, .handler = handler_admin_unlock},
    {.uri = "/api/admin/lock", .method = HTTP_POST, .handler = handler_admin_lock},
    {.uri = "/api/admin/pin", .method = HTTP_POST, .handler = handler_admin_pin},
    {.uri = "/api/admin/required", .method = HTTP_POST, .handler = handler_admin_required},
    {.uri = "/api/wifi", .method = HTTP_GET, .handler = handler_wifi_get},
    {.uri = "/api/wifi/scan", .method = HTTP_POST, .handler = handler_wifi_scan_start},
    {.uri = "/api/wifi/scan", .method = HTTP_GET, .handler = handler_wifi_scan_get},
    {.uri = "/api/wifi/networks", .method = HTTP_POST, .handler = handler_wifi_add},
    {.uri = "/api/wifi/networks/*", .method = HTTP_DELETE, .handler = handler_wifi_delete},
    {.uri = "/api/wifi/networks/*", .method = HTTP_POST, .handler = handler_wifi_connect},
    {.uri = "/api/wifi/settings", .method = HTTP_PUT, .handler = handler_wifi_settings},
    {.uri = "/api/ota/upload", .method = HTTP_POST, .handler = handler_ota_upload},
    {.uri = "/api/ota/check", .method = HTTP_POST, .handler = handler_ota_check_start},
    {.uri = "/api/ota/check", .method = HTTP_GET, .handler = handler_ota_check_get},
    {.uri = "/api/ota/settings", .method = HTTP_PUT, .handler = handler_ota_settings},
    {.uri = "/api/ota/install", .method = HTTP_POST, .handler = handler_ota_install},
    {.uri = "/api/ota/status", .method = HTTP_GET, .handler = handler_ota_status},
};
_Static_assert(sizeof(API_SYSTEM_ROUTES) / sizeof(API_SYSTEM_ROUTES[0]) == API_SYSTEM_ROUTE_COUNT,
               "update API_SYSTEM_ROUTE_COUNT in api.h");
