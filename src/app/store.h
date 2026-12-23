#pragma once

// Typed NVS access with defaults. Every persistent setting of the firmware goes through here.
//
// RULES (CLAUDE.md):
// - The nvs partition never moves (partitions_ota.csv).
// - A key never changes its meaning, type or format. A new format gets a new key; the old one is
//   read once for migration and then left alone or erased.
// - Every key is listed in the table below, in the same change that adds it.
// - Namespace and key names are at most 15 characters (NVS limit).
//
// Key table
// | Namespace | Key          | Type                 | Meaning                                       | Absent means          | Since |
// |-----------|--------------|----------------------|-----------------------------------------------|-----------------------|-------|
// | wifi      | nets1        | blob, n x 248 bytes  | saved networks, wifi_net_rec_t v1 (wifi_manager.c), up to 8 | no saved networks | 0.1.0 |
// | wifi      | mdns_shared  | u8 (0/1)             | also answer to rd6024.local                   | 1 (on)                | 0.1.0 |
// | wifi      | ap_pass      | str, 8..63 chars     | access point password                         | DEFAULT_AP_PASSWORD   | 0.1.0 |
// | boot      | count        | u32                  | boots since the first flash                   | 0                     | 0.1.0 |
// | boot      | brn_count    | u8                   | consecutive brownout resets (TX power backoff)| 0                     | 0.1.0 |
// | admin     | pin          | blob, 48 bytes       | admin PIN: 16-byte salt, then SHA-256(salt || PIN) | default PIN "1234" | 0.1.0 |
// | psu       | baud         | u32                  | UART baud rate to the supply (menu: baud rate)| 115200                | 0.1.0 |
// | psu       | sim          | u8 (0/1)             | simulated supply instead of the UART          | 0 (real supply)       | 0.1.0 |
// | psu       | sim_model    | str, model name      | simulated model ("RD6024")                    | "RD6024"              | 0.1.0 |
// | psu       | sim_mohm     | u32, milliohm        | simulated resistive load                      | 10000 (10 ohm)        | 0.1.0 |
// | psu       | tz           | str, < 64 chars      | the controller's time zone as a POSIX rule (core/tz_rule.h), for the supply's clock | no zone: the clock is not set | 0.1.5 |
// | psu       | tz_name      | str, < 48 chars      | the name of that zone ("Europe/Vienna")       | no zone               | 0.1.5 |
// | psu       | clock_auto   | u8 (0/1)             | set the supply's clock by itself              | 1 (on)                | 0.1.5 |
// | psu       | pname1..9    | str, < 25 chars      | names of presets M1..M9 (the supply has none) | no name               | 0.1.0 |
// | psu       | sim_load     | u8 (0/1)             | simulated load: 0 resistor (sim_mohm), 1 battery (sim_batt) | 0 (resistor) | next  |
// | psu       | sim_batt     | blob, SimBatteryBlob v1 (psu_service.cpp): version, cells, profile_id, capacity_ah, soc, probe | simulated battery | li-ion-nmc-4v20, 1 cell, 2 Ah, 30 % | next |
// | charger   | session      | blob: StoredBlob v1 (charge_store.cpp): version, size, CRC-32, then rdc::SessionState (core/charger.h) and rdc::SessionMeta v1 (core/charge_session.h), each with its own version and size | the charge session for the resume after a reboot: the engine state, wall time of the save (Unix ms), battery id and name, the request's options, the summary tracker, M0 OVP/OCP before the session | no session to resume | next |
// | auto      | run          | blob: Blob<AutoMarker> v1 (auto_store.cpp): version, size, CRC-32, then rdc::AutoMarker v1 (core/automation_session.h): version, size, kind, name, start (Unix ms) | a program or constant power owns the output; at boot it is refused and the output switched off | no run was in progress | next |
// | auto      | auto_off     | blob: Blob<AutoOffSaved> v1 (auto_store.cpp): version, size, CRC-32, then rdc::AutoOffSaved v1 (core/auto_off.h): version, size, state, the conditions, on-since and save time (Unix ms), Ah, Wh, missed ms, the setpoints and last V and I | the armed auto-off watcher, re-armed after a reboot only when the output is still on with the same setpoints (D15) | nothing armed | next |
// | remote    | cfg          | blob: CfgBlob v1 (instruments.cpp), 56 bytes: version, size, CRC-32, then the modes of SCPI, Modbus TCP and the RTU bridge (0 off, 1 read, 2 control), VXI-11 on (0/1), the allow list (count, prefixes, host-order IPv4 addresses, up to 8) | the instrument interfaces' settings (docs/spec/instruments.md) | every interface off, VXI-11 on, any client | next |
// | mqtt      | cfg          | blob: CfgBlob v1 (mqtt_service.cpp), 348 bytes: version, size, CRC-32, then MQTT on, discovery on, commands on (0/1 each), a reserved byte, the broker address (132 bytes), the user name (68), the topic root (68, "" = default), the discovery prefix (68, "" = default) | MQTT settings (docs/spec/mqtt-notify.md) | MQTT off, discovery on, commands off | next |
// | mqtt      | pass         | str, at most 64 bytes | the broker password (secret: never sent by the API or the backup) | no password | next |
// | mqtt      | ca           | blob, PEM text without the final NUL, at most 6144 bytes | the broker's own CA certificate (secret like the password) | the built-in CA bundle | next |
// | notify    | cfg          | blob: CfgBlob v1 (notifier.cpp), 528 bytes: version, size, CRC-32, then ntfy on, webhook on (0/1 each), 2 reserved bytes, the ntfy server (192 bytes), the ntfy topic (68), the webhook address (256) | the notification channels | both off, server https://ntfy.sh | next |
// | notify    | ntfy_token   | str, at most 128 bytes | the ntfy access token (secret) | no token | next |
// | notify    | wh_secret    | str, at most 128 bytes | the webhook's signing secret (secret) | not signed | next |
// | notify    | events       | str, notify::Filter::to_text: "+write_failed,-stop", at most 64 entries | the owner's per-event choices (overrides of the defaults) | the defaults | next |
// | bench     | cfg          | blob: CfgBlob v1 (benchlink_service.cpp), 288 bytes: version, size, CRC-32, then Benchlink on (0/1), 3 reserved bytes, the seconds without Benchlink after which the output goes off (u32, 0 = never), the hub's address (204 bytes), the device ID (68) | the connection to Benchlink (docs/spec/benchlink.md) | Benchlink off | 0.1.7 |
// | bench     | key          | str, at most 128 bytes | the device key (secret: never sent by the API or the backup) | no key | 0.1.7 |
// | ota       | prerelease   | u8 (0/1)             | updates also take GitHub pre-releases        | 0 (full releases only)| 0.1.2 |
// | limits    | v_max_mv     | (retired, never reuse) was u32 mV; too coarse                          | -                     | -     |
// | limits    | i_max_ma     | (retired, never reuse) was u32 mA; too coarse for 0.1 mA models        | -                     | -     |
// | limits    | v_max_uv     | u32, µV (0 = none)   | user voltage limit                            | the model's rating    | 0.1.0 |
// | limits    | i_max_ua     | u32, µA (0 = none)   | user current limit                            | the model's rating    | 0.1.0 |
// | limits    | p_max_mw     | u32, mW              | user power limit                              | the model's rating    | 0.1.0 |
// | limits    | in_kind      | u8                   | input source: 0 none, 1 set by hand, 2 USB-C chip on I2C (core/input_source.h) | 0 (none) | 0.1.6 |
// | limits    | in_src_mw    | u32, mW              | power of the source set by hand               | 0                     | 0.1.6 |
// | limits    | in_share     | u32, 0.1 %           | share of the source's power usable at the output | 750 (75 %)         | 0.1.6 |
//
// "next": added after 0.1.0, in the next release.
// "charger/session" is one blob, so it is written as a whole (NVS keeps the old one until the new
// one is complete): before the output goes on, on every phase change, every 5 minutes, and once
// more (as ended) when the session ends; it is erased only after a status read shows the output
// off. A blob of another version or size, or with a wrong CRC, is never resumed: it is refused at
// boot like any other resume (output off).
// "auto/run" is written before a run's first "on" and erased once its end is read back; a run is
// never resumed, so any record found at boot (of any version) switches the output off.
// "auto/auto_off" is written on every change of the watcher and every 60 s while it watches, kept
// while a fired auto-off's off is unconfirmed (a reboot then switches the output off again), and
// erased when it is disarmed or its off is confirmed.
//
// "remote/cfg" is written by PUT /api/interfaces (httpd task) as one blob; one of another version
// or size, or with a wrong CRC, leaves every interface off.
// "mqtt/*" and "notify/*" are written by PUT /api/mqtt and PUT /api/notify (httpd task): the
// secrets first, then the settings blob. A blob of another version or size, or with a wrong CRC,
// leaves MQTT or the notification channels off.
// "bench/*" is written by PUT /api/benchlink (httpd task): the old key is removed first, then
// the settings blob is written, then the new key, so a power cut in between leaves no key, never one that
// belongs to another hub. A blob of another version or size, or with a wrong CRC, leaves Benchlink off.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define STORE_NS_WIFI "wifi"
#define STORE_NS_BOOT "boot"
#define STORE_NS_ADMIN "admin"
#define STORE_NS_OTA "ota"

// Getters return the stored value, or `def` when the key (or namespace) does not exist or has
// another type. They never fail loudly: a missing setting is a default, not an error.
uint8_t store_get_u8(const char *ns, const char *key, uint8_t def);
uint32_t store_get_u32(const char *ns, const char *key, uint32_t def);
int32_t store_get_i32(const char *ns, const char *key, int32_t def);

// Copies the string into out (always NUL-terminated). Returns true if the key existed; otherwise
// copies `def` (NULL = "") and returns false. A stored string longer than `len` counts as absent.
bool store_get_str(const char *ns, const char *key, char *out, size_t len, const char *def);

// Reads a blob. On entry *len is the buffer size; on success it is the stored size. Returns false
// if absent or larger than the buffer.
bool store_get_blob(const char *ns, const char *key, void *out, size_t *len);

// The size of a stored blob, whatever its size. False if absent (or not a blob).
bool store_blob_size(const char *ns, const char *key, size_t *size);

// Setters commit immediately. They return false on any NVS error (logged).
bool store_set_u8(const char *ns, const char *key, uint8_t value);
bool store_set_u32(const char *ns, const char *key, uint32_t value);
bool store_set_i32(const char *ns, const char *key, int32_t value);
bool store_set_str(const char *ns, const char *key, const char *value);
bool store_set_blob(const char *ns, const char *key, const void *data, size_t len);

// Erases one key. Returns true if it is gone afterwards (also when it never existed).
bool store_erase(const char *ns, const char *key);

#ifdef __cplusplus
}
#endif
