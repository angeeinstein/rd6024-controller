#pragma once

// The web server: the embedded web UI (static files), the REST API (api_system.c, api_psu.c) and
// the live WebSocket /ws. httpd settings follow VibraShock (PLAN 7.1).

#include <stdbool.h>

#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

// Starts the server and the ws push task. False (warn and continue) on failure.
bool web_server_start(void);

// The UI build hash (WEB_UI_HASH from the generated assets), or "" when no UI is embedded.
const char *web_server_ui_hash(void);

#ifdef __cplusplus
}
#endif
