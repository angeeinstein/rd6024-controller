#pragma once

// Route tables of the REST API. web_server.c registers them in this order, then /ws, then the
// static-file catch-all "/*" (wildcard matching: specific routes must come first).
//
// RULE (CLAUDE.md): max_uri_handlers must cover every endpoint, or the extra ones silently 404.
// web_server.c sizes it as the sum of the *_ROUTE_COUNT values below plus its own routes plus
// headroom, and each table has a _Static_assert that its count matches. Adding a route = adding it
// to the table and bumping the count (the build fails otherwise).

#include <stddef.h>

#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

#define API_SYSTEM_ROUTE_COUNT 25
extern const httpd_uri_t API_SYSTEM_ROUTES[API_SYSTEM_ROUTE_COUNT];

#define API_PSU_ROUTE_COUNT 16
extern const httpd_uri_t API_PSU_ROUTES[API_PSU_ROUTE_COUNT];

// Battery charging: profiles, the battery library, the session (api_charge.cpp).
#define API_CHARGE_ROUTE_COUNT 10
extern const httpd_uri_t API_CHARGE_ROUTES[API_CHARGE_ROUTE_COUNT];

// Automation: the programs library, a run (program or constant power) and its results, auto-off
// (api_run.cpp).
#define API_RUN_ROUTE_COUNT 15
extern const httpd_uri_t API_RUN_ROUTES[API_RUN_ROUTE_COUNT];

// Recording: the recordings, their data, CSV, markers and parts, the long history (api_rec.cpp).
#define API_REC_ROUTE_COUNT 8
extern const httpd_uri_t API_REC_ROUTES[API_REC_ROUTE_COUNT];
// Instrument interfaces: GET/PUT /api/interfaces (api_instruments.cpp).
#define API_INSTRUMENTS_ROUTE_COUNT 2
extern const httpd_uri_t API_INSTRUMENTS_ROUTES[API_INSTRUMENTS_ROUTE_COUNT];
// MQTT and notifications: GET/PUT /api/mqtt, GET/PUT /api/notify, POST /api/notify/test (api_mqtt.cpp).
#define API_MQTT_ROUTE_COUNT 5
extern const httpd_uri_t API_MQTT_ROUTES[API_MQTT_ROUTE_COUNT];

// Benchlink: GET/PUT /api/benchlink (api_benchlink.cpp).
#define API_BENCHLINK_ROUTE_COUNT 3
extern const httpd_uri_t API_BENCHLINK_ROUTES[API_BENCHLINK_ROUTE_COUNT];

// The recording API's workers (control, downloads): started at boot.
bool api_rec_start(void);

#ifdef __cplusplus
}
#endif
