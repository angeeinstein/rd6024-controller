#pragma once

// Notifications (docs/spec/mqtt-notify.md "Notifications"): a message on the phone through ntfy or
// a webhook when something worth knowing happens.
//
// The rules (which events, the rate limit and its fold, the queue, retries, the request bytes) are
// the portable core (core/notify). Here: the settings (NVS notify/cfg, notify/ntfy_token,
// notify/wh_secret, notify/events), one sending task with esp_http_client (https with the CA
// bundle), fed from the event ring, and the API.
//
// Never blocking: the queue is bounded work under a mutex; only the sending task waits for the
// network. The psu task, STOP and the web server never wait for a notification.

#include <stdbool.h>
#include <stddef.h>

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

// Loads the settings and starts the sending task. Warns and returns false when it cannot start
// (the firmware runs on without notifications; OTA rollback rule).
bool notifier_start(void);

// GET /api/notify: the <notify> object (api.md): both channels with their settings (no secrets:
// "token_set", "secret_set"), counts and test results, the MQTT event topic, and every known event
// with its title, level, default and whether it is sent. The ntfy topic and the webhook address are
// credentials: only with `admin`, else null with "topic_set"/"url_set". NULL without memory.
cJSON *notifier_json(bool admin);

// PUT /api/notify (the caller checked admin): a partial <notify config>. 200; 422 with a sentence
// in err; 500 when NVS could not save it (nothing changed).
int notifier_put(const cJSON *body, char *err, size_t err_len);

// POST /api/notify/test (admin): a test message through every channel that is on. 200, or 409 with
// a sentence when no channel is on.
int notifier_test(char *err, size_t err_len);

// The settings for the /api/config backup: what PUT /api/notify takes, without the token and the
// secret; without `admin` also without the ntfy topic and the webhook address (and their "on").
// NULL without memory.
cJSON *notifier_backup_json(bool admin);

#ifdef __cplusplus
}
#endif
