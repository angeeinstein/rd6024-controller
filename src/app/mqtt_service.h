#pragma once

// MQTT and Home Assistant discovery (docs/spec/mqtt-notify.md): the supply's state, the charge,
// the run, the recording and every event to a broker; commands from it (off by default).
//
// Every rule and every byte that goes out is the portable core (core/mqtt_topics,
// core/mqtt_payloads, core/mqtt_commands, core/ha_discovery). Here: esp-mqtt, the settings (NVS
// mqtt/cfg, mqtt/pass, mqtt/ca), the task and the link to the psu service as source PSU_SRC_MQTT,
// which the guard checks as manual control, exactly as the web UI's requests.

#include <stdbool.h>
#include <stddef.h>

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

// Loads the settings and starts the task (it connects only when MQTT is on). Warns and returns
// false when the task cannot start: the firmware runs on without MQTT (OTA rollback rule).
bool mqtt_start(void);

// GET /api/mqtt: the <mqtt> object (api.md). No secrets: "password_set" and "ca_set" only.
// NULL without memory.
cJSON *mqtt_json(void);

// PUT /api/mqtt (the caller checked admin): a partial <mqtt config>. 200; 422 with a sentence in
// err; 500 when NVS could not save it (nothing changed). Applied at once.
int mqtt_put(const cJSON *body, char *err, size_t err_len);

// The settings for the /api/config backup: what PUT /api/mqtt takes, without the password and the
// certificate. NULL without memory.
cJSON *mqtt_backup_json(void);

// For the notifications page: MQTT on, connected, and the event topic ("<root>/event").
typedef struct {
    bool enabled;
    bool connected;
    char event_topic[96];
} mqtt_brief_t;
void mqtt_brief(mqtt_brief_t *out);

#ifdef __cplusplus
}
#endif
