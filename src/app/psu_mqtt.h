#pragma once

// The supply as typed values for MQTT and Benchlink (C++ only; docs/spec/mqtt-notify.md): what the core's
// payload builders (core/mqtt_payloads.h) and Home Assistant discovery (core/ha_discovery.h) need,
// copied from the psu service in one go.
//
// The psu task owns the bus; this only copies the service's state under its mutex (a few µs, the
// same copy GET /api/status makes) and converts it outside the lock. Missing data stays nullopt
// (null in the payloads), never 0.

#include <cstddef>
#include <cstdint>
#include <optional>

#include "mqtt_payloads.h"

// Not copyable: the summaries point into the strings below.
struct PsuMqttView {
    rdc::mqtt::State state;
    rdc::mqtt::Charge charge;       // the running charge, or the last one since boot
    rdc::mqtt::Run run;             // the running program or constant power, or the last one
    rdc::mqtt::Recording recording; // state.recording: active = false for null

    // The device, for Home Assistant discovery.
    char model[16] = "";     // "RD6024"; "" while not known
    char supply_fw[12] = ""; // the supply's firmware ("1.36"); "" while not known
    float v_step = 0.01f;    // the supply's steps (1 / divisor)
    float i_step = 0.001f;
    // For Benchlink: the battery terminal, the longest time the running program may take (0: no end),
    // and the supply's ratings (valid once the model is known).
    std::optional<float> v_bat;
    int64_t run_max_ms = 0;
    std::optional<float> ovp, ocp;                      // in force; nullopt until read after a change
    rdc::Protection trip = rdc::Protection::none;       // tripped and not reset yet (TripLatch)
    bool simulated = false;      // the simulated supply is in use, not a real one
    bool charge_waiting = false; // after a restart, a stored charge that may still resume
    bool ratings_known = false;
    float v_max = 0, i_max = 0, ovp_max = 0, ocp_max = 0;

    // Storage the summaries point into.
    char chg_battery[128] = "";
    char chg_profile[64] = "";
    char chg_text[160] = "";
    char run_name[64] = "";
    char run_text[160] = "";
    char rec_id[12] = "";
    char rec_name[200] = "";

    PsuMqttView() = default;
    PsuMqttView(const PsuMqttView &) = delete;
    PsuMqttView &operator=(const PsuMqttView &) = delete;
};

// Fills `out` from the service. Without the service: link "none" and every value null.
void psu_service_mqtt_view(PsuMqttView &out);
