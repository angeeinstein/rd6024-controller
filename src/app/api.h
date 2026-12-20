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

#define API_SYSTEM_ROUTE_COUNT 23
extern const httpd_uri_t API_SYSTEM_ROUTES[API_SYSTEM_ROUTE_COUNT];

#define API_PSU_ROUTE_COUNT 15
extern const httpd_uri_t API_PSU_ROUTES[API_PSU_ROUTE_COUNT];

// Battery charging: profiles, the battery library, the session (api_charge.cpp).
#define API_CHARGE_ROUTE_COUNT 10
extern const httpd_uri_t API_CHARGE_ROUTES[API_CHARGE_ROUTE_COUNT];

// Automation: the programs library, a run (program or constant power) and its results, auto-off
// (api_run.cpp).
#define API_RUN_ROUTE_COUNT 14
extern const httpd_uri_t API_RUN_ROUTES[API_RUN_ROUTE_COUNT];

#ifdef __cplusplus
}
#endif
