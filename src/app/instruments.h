#pragma once

// The instrument interfaces (docs/spec/instruments.md): SCPI over a raw socket (TCP 5025) and
// VXI-11 (portmapper TCP/UDP 111, core channel TCP 9009), Modbus TCP (502) and the RTU bridge
// (8899), all served by one task.
//
// The protocols are the portable core (core/scpi, core/modbus_view, core/modbus_tcp,
// core/rtu_frame, core/oncrpc, core/netmask). Here: the network, the clients, the settings (NVS
// remote/cfg), mDNS, events, and the link to the psu service as source PSU_SRC_REMOTE, so the guard,
// the limits, the output owner, Local mode and the STOP latch apply exactly as for the web UI.
//
// Sockets: ESP-IDF 5.2 allows at most 16 BSD sockets (CONFIG_LWIP_MAX_SOCKETS has the range 1..16),
// and the web server alone keeps 10. So this task uses lwIP's netconn API directly (netconns are
// not counted against that limit) with an event callback that wakes the task: the same single-task
// "select" design, without socket descriptors.

#include <stdbool.h>
#include <stddef.h>

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

// Loads remote/cfg and starts the task. Warns and returns false when the task cannot start (the
// firmware runs on without the interfaces; OTA rollback rule).
bool instruments_start(void);

// GET /api/interfaces: the <interfaces> object (api.md). NULL without memory.
cJSON *instruments_json(void);

// PUT /api/interfaces (the caller checked admin): a partial <interfaces config>. 200, or 422 with
// a sentence in err. Saved in NVS and applied at once.
int instruments_put(const cJSON *body, char *err, size_t err_len);

// The settings for the /api/config backup, as PUT /api/interfaces takes them (no clients, no ports).
// NULL without memory.
cJSON *instruments_backup_json(void);

#ifdef __cplusplus
}
#endif
