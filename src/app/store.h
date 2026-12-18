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
// | psu       | pname1..9    | str, < 25 chars      | names of presets M1..M9 (the supply has none) | no name               | 0.1.0 |
// | limits    | v_max_mv     | (retired, never reuse) was u32 mV; too coarse                          | -                     | -     |
// | limits    | i_max_ma     | (retired, never reuse) was u32 mA; too coarse for 0.1 mA models        | -                     | -     |
// | limits    | v_max_uv     | u32, µV (0 = none)   | user voltage limit                            | the model's rating    | 0.1.0 |
// | limits    | i_max_ua     | u32, µA (0 = none)   | user current limit                            | the model's rating    | 0.1.0 |
// | limits    | p_max_mw     | u32, mW              | user power limit                              | the model's rating    | 0.1.0 |
//
// Namespaces reserved for later: "charger", "bench".

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define STORE_NS_WIFI "wifi"
#define STORE_NS_BOOT "boot"
#define STORE_NS_ADMIN "admin"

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
