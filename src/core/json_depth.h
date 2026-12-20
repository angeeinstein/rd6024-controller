// How deeply a JSON text nests, found without parsing it: a guard before a recursive parser.
//
// cJSON (the firmware's API parser) recurses once per nested object or list, about 64 bytes of
// stack each; 200 '[' in a request body would overflow the web server's 12 KB stack and reboot the
// controller. The firmware measures the depth first (http_util.c for every request body,
// web_server.c for WebSocket messages) and refuses more than kJsonMaxDepth. Strings (with their
// escapes) are skipped, so brackets inside text do not count. Malformed text is not judged here:
// the parser refuses it afterwards.
//
// C-callable (http_util.c and web_server.c are C). Pure: no heap, no I/O.
#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// The API's documents nest a handful of levels; a program 4 repeats deep is about 14.
#define RDC_JSON_MAX_DEPTH 32

// The deepest nesting of '{' and '[' in text[0..len) outside strings. 0 for a scalar or empty text.
size_t rdc_json_depth(const char *text, size_t len);

#ifdef __cplusplus
}
#endif
