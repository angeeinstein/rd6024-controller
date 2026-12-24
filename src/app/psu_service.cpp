// The psu service: the seam of psu_service.h on top of the portable core (src/core).
//
// One task, "psu", owns the bus. It runs the loop of test_host/test_integration.cpp:
//   scheduler.next -> master (UART or simulator) -> decode into SupplyState -> scheduler.on_result
// Everything else (HTTP handlers, the button, the ws push task, the LED) goes through the
// functions below, which take a mutex for a few microseconds at most: no bus I/O ever happens
// under it. Writes are queued into the scheduler; the psu task sends them in its next slot.
//
// STOP never waits for anything: psu_service_stop() sets an atomic flag and wakes the task.
// The flag is applied (guard latch + scheduler STOP, which goes ahead of everything) by the next
// one to take the mutex, at the latest by the psu task before its next transaction. Status
// answers count a pending flag as latched, so STOP shows at once.
//
// Thread model:
//   g_mtx      guards the Service (scheduler, guard, state, events, counters)
//   g_hist_mtx guards the history ring (appended by the psu task; read by httpd and ws push)
//   lock order: g_mtx before g_hist_mtx; nobody takes g_mtx while holding g_hist_mtx.

#include "psu_service.h"

#include <atomic>
#include <cstdarg>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <limits>
#include <memory>
#include <new>
#include <optional>

#include "auto_off.h"
#include "auto_store.h"
#include "automation_session.h"
#include "battery_model.h"
#include "bench_rules.h"
#include "cJSON.h"
#include "charge_link.h"
#include "charge_profile.h"
#include "charge_session.h"
#include "charge_store.h"
#include "crc32.h"
#include "charger.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "expansions/input_power.h"
#include "health.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "events.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "guard.h"
#include "pending.h"
#include "history.h"
#include "input_source.h"
#include "mem.h"
#include "modbus_master.h"
#include "pins.h"
#include "poll_scheduler.h"
#include "psu_charge.h"
#include "psu_events.h"
#include "psu_input.h"
#include "psu_mqtt.h"
#include "psu_run.h"
#include "recorder.h"
#include "rd_models.h"
#include "sim_rd60xx.h"
#include "store.h"
#include "text_buf.h"
#include "timeutil.h"
#include "tz_rule.h"
#include "transport.h"
#include "uart_transport.h"

namespace {

using rdc::GroupId;
using rdc::LinkState;
using rdc::PollKind;
using rdc::PollTx;
using rdc::Reply;
using rdc::Setpoints;

const char *TAG = "psu";

// --- configuration ------------------------------------------------------------------------------
constexpr uint32_t kDefaultBaud = 115200;
constexpr const char *kNsPsu = "psu";
constexpr const char *kNsLimits = "limits";
constexpr const char *kDefaultSimModel = "RD6024";
constexpr float kDefaultSimOhms = 10.0f;
constexpr int64_t kSimLatencyUs = 40000; // the stock firmware answers after ~40 ms

// The psu task: above httpd (5) and the Wi-Fi task, below the button task (12). Pinned to core 1,
// away from the Wi-Fi/LWIP tasks on core 0, so bus timing does not depend on network load.
// Stack in internal RAM: PSRAM would be allowed (the task never writes flash), but this is the
// timing-critical bus owner, and internal RAM is faster and is not stalled by PSRAM cache misses.
// 10 KB: the deepest path, a charge that resumes after a restart, needs 7.7 KB without counting an
// interrupt's frame (measured in the built image).
constexpr UBaseType_t kTaskPriority = 10;
constexpr uint32_t kTaskStack = 10240;
constexpr BaseType_t kTaskCore = 1;
constexpr int64_t kRateWindowMs = 3000; // the readings per second are counted over this
constexpr int64_t kIdleWaitMaxMs = 200; // wake at least this often (link supervision)

// History: every channel of api.md, 5 a second (the newest reading of each 200 ms), ~30 min, in PSRAM.
constexpr int64_t kHistoryDtMs = 200;
constexpr size_t kHistoryCapacity = 9000; // 30 min at 5 Hz
constexpr size_t kChannelCount = 9;
struct ChannelInfo {
    const char *name;
    const char *unit;
    const char *label;
    int decimals;
};
constexpr ChannelInfo kChannels[kChannelCount] = {
    {"out1.v", "V", "Voltage", 3},
    {"out1.i", "A", "Current", 4},
    {"out1.p", "W", "Power", 3},
    {"out1.v_set", "V", "Voltage setpoint", 3},
    {"out1.i_set", "A", "Current setpoint", 4},
    {"out1.on", "", "Output on", 0},
    {"in.v", "V", "Input voltage", 2},
    {"temp.int", "\xC2\xB0" "C", "Internal temperature", 1},
    {"temp.ext", "\xC2\xB0" "C", "Probe temperature", 1},
};
constexpr int kDefaultMaxPoints = 2000;
constexpr int kMaxMaxPoints = 10000;

constexpr size_t kEventCapacity = 128; // 128 x ~200 B: above the PSRAM malloc threshold
constexpr size_t kSnapshotEvents = 20;
constexpr size_t kPresetNameLen = 25;
constexpr size_t kZoneNameLen = 48; // the longest IANA name has 32 characters
constexpr int64_t kStopRepeatMs = 2000;
constexpr int64_t kStopAlarmRepeatMs = 5000;
// Status reads after which an accepted write that still does not show is given up (it was lost or
// refused); the read values count again.
constexpr int kPendingMaxReads = 5; // about 0.6 s at the 8 to 9 readings a second of wide reads
// M0's OVP ceiling: 62 V on the 60 V models (RD60xx menu range), i.e. v_max x 62/60.
constexpr float kOvpCeilingFactor = 62.0f / 60.0f;
constexpr float kOcpCeilingFactor = 1.05f;

const float kNaN = std::numeric_limits<float>::quiet_NaN();

// ------------------------------------------------------------------------------------------------
// Globals that exist before psu_service_start() (events and STOP may come early)

// The mutexes are created on first use (from whichever task comes first: the LED task may ask
// before app_main reaches psu_service_start), not in a global constructor.
portMUX_TYPE g_init_mux = portMUX_INITIALIZER_UNLOCKED;
StaticSemaphore_t g_mtx_buf;
SemaphoreHandle_t g_mtx_handle = nullptr;
StaticSemaphore_t g_hist_mtx_buf;
SemaphoreHandle_t g_hist_mtx_handle = nullptr;

void create_mutexes() {
    taskENTER_CRITICAL(&g_init_mux);
    if (g_mtx_handle == nullptr) {
        g_mtx_handle = xSemaphoreCreateMutexStatic(&g_mtx_buf); // static: cannot fail
        g_hist_mtx_handle = xSemaphoreCreateMutexStatic(&g_hist_mtx_buf);
    }
    taskEXIT_CRITICAL(&g_init_mux);
}

SemaphoreHandle_t main_mtx() {
    if (g_mtx_handle == nullptr) {
        create_mutexes();
    }
    return g_mtx_handle;
}

SemaphoreHandle_t hist_mtx() {
    if (g_hist_mtx_handle == nullptr) {
        create_mutexes();
    }
    return g_hist_mtx_handle;
}

rdc::EventLog g_events(kEventCapacity); // one allocation at start-up (~26 KB, PSRAM)

std::atomic<bool> g_stop_req{false};
// Bumped by every stop of a run (STOP, the run's stop, "output off") and by a changed or deleted
// saved program: a run start still waiting for its fresh reading (psu_run_check) does not start
// when it changed meanwhile. Lock-free, so STOP stays lock-free.
std::atomic<uint32_t> g_run_gen{0};
// Every STOP asked for, any source (psu_service_stop_seq): commands queued before it do not run after it.
std::atomic<uint32_t> g_stop_seq{0};
// The start of a saved program on its way (psu_run_begin_pending), under g_mtx: one at a time.
char g_run_pending_id[kProgramIdSize] = "";
uint32_t g_run_pending_token = 0;
uint32_t g_run_pending_seq = 0;
// <run>.id: a new number for every start, from a random start at boot (esp_random), so two runs
// of the same program, also across reboots, are told apart. Under g_mtx.
uint32_t g_run_next_id = 0;

void end_pending_locked(uint32_t token) {
    if (token != 0 && token == g_run_pending_token) {
        g_run_pending_token = 0;
        g_run_pending_id[0] = '\0';
    }
}
std::atomic<int> g_stop_src{PSU_SRC_WEB};
TaskHandle_t g_task = nullptr;

rdc::History *g_history = nullptr; // under g_hist_mtx

// ------------------------------------------------------------------------------------------------
// The service (all under g_mtx, except the bus objects, which only the psu task touches)

// The simulated battery of POST /api/sim {"load": "battery"}.
struct SimBattery {
    char profile_id[rdc::kProfileIdSize] = "li-ion-nmc-4v20";
    uint16_t cells = 1;
    float capacity_ah = 2.0f;
    float soc = 0.3f;
    bool probe = false;
};
// NVS blob "sim_batt" (store.h), format 1.
struct SimBatteryBlob {
    uint16_t version = 1;
    uint16_t cells = 1;
    char profile_id[rdc::kProfileIdSize] = "";
    float capacity_ah = 0;
    float soc = 0;
    uint8_t probe = 0;
};
enum : uint8_t { kLoadResistor = 0, kLoadBattery = 1 };

struct ChargeCtx; // the charge session (below), in PSRAM
struct RunCtx;    // programs, constant power and auto-off (below), in PSRAM

// One request for everything that changes, as fast as the supply answers: 8 to 9 a second
// (docs/hardware/rd6024.md, D21). A supply that cannot do that gets the short reads at 5 Hz.
rdc::SchedulerConfig sched_config() {
    rdc::SchedulerConfig c;
    c.wide = true;
    c.status_hz = 10.0f;
    return c;
}

struct Service {
    // Bus objects: psu task only.
    rdcapp::EspClock clock;
    rdcapp::UartTransport uart;
    std::unique_ptr<rdc::SimRd60xx> sim;
    std::unique_ptr<rdc::LoadModel> load;
    std::unique_ptr<rdc::SimTransport> sim_transport;
    std::unique_ptr<rdc::ModbusMaster> master;
    // In simulator mode the UART stays open too, with its own master: a STOP must also reach a
    // real supply that may still be plugged in (it would otherwise keep its output on, unwatched).
    std::unique_ptr<rdc::ModbusMaster> uart_master;
    bool uart_stop_pending = false; // send one "output off" on the UART (sim mode), psu task

    // Mode (written by HTTP handlers as a request, applied by the psu task).
    bool sim_on = false;
    char sim_model[12] = "";
    float sim_ohms = kDefaultSimOhms;
    uint32_t baud = kDefaultBaud;
    bool transport_ok = false;
    bool switch_pending = true; // the first loop builds the transport
    bool want_sim = false;
    char want_model[12] = "";
    float want_ohms = kDefaultSimOhms;
    uint8_t sim_load = kLoadResistor;
    uint8_t want_load = kLoadResistor;
    SimBattery sim_batt;
    SimBattery want_batt;

    // Supply knowledge.
    rdc::PollScheduler sched{sched_config()};
    rdc::Guard guard;
    rdc::SupplyState state;
    const rdc::Model *model = nullptr;
    rdc::MasterStats stats; // copy of the master's, for /api/supply

    // Change tracking.
    uint32_t state_seq = 1;
    LinkState last_link = LinkState::none;
    bool wrote_since_read = false; // a write to 8..19 since the last status read
    bool check_limits = false;     // enforce the limits after the next status read
    // Where the supply's own power comes from (PLAN 4.3) and the budget in force because of it.
    rdc::InputSource input;
    rdc::InputSource::State input_state;
    rdc::InputSource::State input_logged; // what the last event said
    int64_t input_logged_ms = -1;
    // Setpoints we accepted and queued but have not yet seen in a status read. Every new request
    // is checked against the read values overlaid with these, so two requests between two reads
    // (e.g. 30 V, then 10 A) cannot together pass a limit that each passes alone.
    rdc::PendingSetpoints pending;
    // Bit n: preset n was written and no presets read has confirmed it yet. A recall would apply
    // the new values while the cache still holds the old ones, so it waits (see preset_recall).
    uint16_t presets_unconfirmed = 0;
    // When the cached setpoints may not be what the supply holds, power-relevant requests wait
    // for a status read SENT after this time (-1: no wait). Set after a failed write (writes
    // before it may have succeeded since the last read), when leaving Local mode (the front panel
    // may have changed anything) and when the link comes back after being lost.
    int64_t fresh_read_after_ms = -1;
    // The REAL supply's output could be on (or come on): set by every read that does not show it
    // off and by every accepted on-write (or preset recall); cleared only by a read showing it
    // off with nothing outstanding. Unlike the cached state it survives transport resets (baud
    // change, mode switch), so switching to the simulator can never abandon a running output
    // just because the new transport has not answered yet.
    bool real_out_maybe_on = false;
    bool unknown_reported = false;
    int64_t cc_cv_since_ms = -1;
    int64_t last_stop_ms = -1;
    int64_t last_stop_alarm_ms = -1; // rate limit of "output_on_during_stop"

    char preset_names[10][kPresetNameLen] = {};

    // When each register group was last read successfully (the time the read was sent); -1 =
    // never since the transport was set up. The charger counts a value only while it is fresh.
    // Status reads per second as they really come (the supply is slower than status_hz asks).
    int64_t rate_from_ms = -1;
    uint32_t rate_reads = 0;
    float rate_hz = NAN; // until a window is complete
    // The controller's time zone and the supply's clock (store.h: tz, tz_name, clock_auto).
    bool zone_known = false;
    rdc::TzRule zone;
    char zone_name[kZoneNameLen] = "";
    char zone_tz[rdc::kTzTextSize] = "";
    bool clock_auto = true;
    rdc::ClockKeeper clock_keeper;
    int64_t clock_set_ms = -1; // our write of it, until a read shows that it worked
    int64_t group_read_ms[rdc::kGroupCount] = {-1, -1, -1, -1, -1, -1, -1, -1};
    // A front-panel change since the charger's last tick (after_status_locked).
    bool front_panel_flag = false;

    ChargeCtx *chg = nullptr;
    bool orphan_stored = false; // a stored session, but no memory for the session (refused)
    bool orphan_erase = false;  // ... erased once the output reads off
    int64_t orphan_stop_done_ms = -1;

    RunCtx *run = nullptr;
    bool run_orphan_stored = false; // a stored run marker, but no memory for the session (refused)
    bool run_orphan_ending = false; // ... its off on the way (g_run_orphan_core)
    bool run_orphan_autooff_off = false; // a fired, unconfirmed auto-off stored, no memory for it
    // ... its off sent: the record stays until a status read after the confirmed STOP write shows
    // the output off (as the watcher does in off_sent); STOP latched once after kAutoOffConfirmMs.
    bool run_orphan_autooff_confirm = false;
    int64_t run_orphan_autooff_sent_ms = -1;
    int64_t run_orphan_autooff_done_ms = -1;
    bool run_orphan_autooff_latched = false;

    // The instrument interfaces (docs/spec/instruments.md).
    // The raw registers 0..119 as last read (group_read_ms says when each group was).
    uint16_t raw[PSU_COPY_REGS] = {};
    // When the last write transaction ended (-1: none since boot): *OPC? waits for a status read
    // sent after it.
    int64_t last_write_end_ms = -1;
    uint32_t settled_moments = 0; // status reads that found every write confirmed (psu_service_settled_mark)
    int64_t presets_write_end_ms = -1; // the last one that changed a preset, or OVP/OCP (M0)
    rdc::bench::TripLatch trip;        // a tripped protection nobody has reset yet
    char trip_by[48] = "";             // who asked for its reset last
    // A forwarded read (psu_service_ext_read_start): one at a time, run by the psu task.
    uint8_t xr_state = 0; // XrState
    uint16_t xr_start = 0;
    uint16_t xr_count = 0;
    uint8_t xr_exception = 0;
    int64_t xr_started_ms = -1;
    int64_t xr_ended_ms = -1;
    bool xr_timed_out = false; // the last forwarded read got no answer: the next waits 5 s
    uint32_t xr_token = 0;
    uint16_t xr_regs[rdc::modbus::kMaxReadCount] = {};
};
enum XrState : uint8_t { kXrIdle = 0, kXrQueued, kXrRunning, kXrDone, kXrFailed };

Service *g_svc = nullptr;

// ------------------------------------------------------------------------------------------------
// Helpers

int64_t now_ms() {
    return time_ms_since_boot();
}

// Events are logged on the console after the mutex is given back (a console write can take
// milliseconds): add_event_locked() queues the line here, under g_mtx, and flush_event_log() prints
// it from the Lock's destructor. A burst beyond the queue is counted, not printed.
struct LogLine {
    char name[24];
    char text[168];
};
LogLine g_log_q[4];
std::atomic<uint8_t> g_log_count{0};
uint32_t g_log_dropped = 0; // under g_mtx

void add_event_locked(rdc::EventLevel level, const char *name, const char *text) {
    g_events.add(now_ms(), level, name, text);
    const uint8_t n = g_log_count.load();
    if (n < sizeof(g_log_q) / sizeof(g_log_q[0])) {
        snprintf(g_log_q[n].name, sizeof(g_log_q[n].name), "%s", name);
        snprintf(g_log_q[n].text, sizeof(g_log_q[n].text), "%s", text);
        g_log_count.store(static_cast<uint8_t>(n + 1));
    } else {
        g_log_dropped++;
    }
}


// Prints the queued event lines. Call without g_mtx held.
void flush_event_log() {
    while (g_log_count.load() != 0) {
        LogLine line;
        uint32_t dropped;
        xSemaphoreTake(main_mtx(), portMAX_DELAY);
        const uint8_t n = g_log_count.load();
        if (n == 0) {
            xSemaphoreGive(main_mtx());
            return;
        }
        line = g_log_q[0];
        for (uint8_t k = 1; k < n; k++) {
            g_log_q[k - 1] = g_log_q[k];
        }
        g_log_count.store(static_cast<uint8_t>(n - 1));
        dropped = g_log_dropped;
        g_log_dropped = 0;
        xSemaphoreGive(main_mtx());
        ESP_LOGI(TAG, "event %s: %s", line.name, line.text);
        if (dropped > 0) {
            ESP_LOGI(TAG, "(%u more events not logged here; see /api/events)", static_cast<unsigned>(dropped));
        }
    }
}

rdc::EventLevel to_level(psu_event_level_t l) {
    switch (l) {
        case PSU_EV_WARNING: return rdc::EventLevel::warning;
        case PSU_EV_ALARM: return rdc::EventLevel::alarm;
        default: return rdc::EventLevel::info;
    }
}

// The name of the instrument-interface client of the current PSU_SRC_REMOTE call (under g_mtx).
char g_remote_name[48] = "an instrument interface";
std::atomic<uint32_t> g_write_failures{0};
std::atomic<int> g_remote_clients{0};
// state.mqtt: bit 0 enabled, bit 1 connected (psu_service_set_mqtt).
std::atomic<uint8_t> g_mqtt_bits{0};
// state.benchlink: the same bits (psu_service_set_benchlink).
std::atomic<uint8_t> g_bench_bits{0};
// The writer of the current PSU_SRC_REMOTE call: its writes carry this tag in the scheduler, so a
// failure is reported to that client alone. Only for calls from that task (under g_mtx).
uint32_t g_writer_tag = 0;
TaskHandle_t g_writer_task = nullptr;
// Failed writes per tag (a few clients at a time; the oldest entry makes room). Under g_mtx.
struct TagFailures {
    uint32_t tag;
    uint32_t count;
    uint32_t used;
};
TagFailures g_tag_failures[8] = {};
uint32_t g_tag_use = 0;

// One more failed (or dropped) write for this writer's tag; the least recently used slot makes
// room. Under g_mtx (the psu task).
void count_tag_failure_locked(uint32_t tag) {
    if (tag == 0) {
        return;
    }
    TagFailures *slot = &g_tag_failures[0];
    for (TagFailures &f : g_tag_failures) {
        if (f.tag == tag) {
            slot = &f;
            break;
        }
        if (f.used < slot->used) {
            slot = &f;
        }
    }
    if (slot->tag != tag) {
        *slot = TagFailures{tag, 0, 0};
    }
    slot->count++;
    slot->used = ++g_tag_use;
}
// The name of a remote STOP, lock-free (STOP never waits for a mutex): written into the next of
// four slots, then published by its index; apply_pending_stop_locked() copies the published slot.
char g_stop_names[4][48] = {};
std::atomic<uint8_t> g_stop_name_slot{0};

// Who asked through Benchlink ("Benchlink (Claude)"), for the events of the calls that this task makes.
// Another task's calls (the output's "off" while Benchlink is away) are not that person's. Under g_mtx.
// One place for each of the two tasks that make them (the benchlink task and its job).
struct BenchName {
    TaskHandle_t task;
    char name[48];
};
BenchName g_bench_names[2] = {};

const char *source_phrase(int src) {
    if (src == PSU_SRC_BENCHLINK) {
        for (const BenchName &b : g_bench_names) {
            if (b.task != nullptr && b.task == xTaskGetCurrentTaskHandle()) {
                return b.name;
            }
        }
    }
    switch (src) {
        case PSU_SRC_REMOTE: return g_remote_name;
        case PSU_SRC_BUTTON: return "the button";
        case PSU_SRC_BENCHLINK: return "Benchlink";
        case PSU_SRC_SYSTEM: return "the controller";
        case PSU_SRC_MQTT: return "MQTT";
        default: return "the web interface";
    }
}

void wake_task() {
    if (g_task != nullptr) {
        xTaskNotifyGive(g_task);
    }
}

void clear_pending_locked(); // below
bool writes_settled_locked(); // below
bool preset_write_waiting_locked();

// Forgets the cached presets and settings, which the status read does not cover: after Local mode
// or a lost link they may have been changed at the front panel, and a preset recall must never be
// checked against old values. Recalls are refused ("not read yet") until the scheduler has read
// them again (it reads every group fresh after Local mode and after a lost link).
void invalidate_slow_cache_locked() {
    for (auto &p : g_svc->state.presets) {
        p.reset();
    }
    g_svc->state.settings.reset();
    // The register copy too: until they are read again, no remote client sees the old presets or
    // settings as fresh, and no partial preset or settings write is completed with them (a front
    // panel change in Local mode would be undone).
    g_svc->group_read_ms[static_cast<size_t>(GroupId::presets)] = -1;
    g_svc->group_read_ms[static_cast<size_t>(GroupId::settings)] = -1;
}

// Applies a pending STOP. Caller holds g_mtx.
void apply_pending_stop_locked() {
    if (g_svc == nullptr || !g_stop_req.exchange(false)) {
        return;
    }
    // Idempotent: a second STOP while latched or within 2 s (e.g. WS and REST from one click)
    // is sent again to the supply but makes no second event.
    const int64_t now = now_ms();
    const bool repeat = g_svc->guard.stop_latched() ||
                        (g_svc->last_stop_ms >= 0 && now - g_svc->last_stop_ms < kStopRepeatMs);
    if (g_svc->sched.local()) {
        // The scheduler ends Local mode when it sends this STOP; the front panel may have changed
        // anything meanwhile (presets and settings included).
        invalidate_slow_cache_locked();
    }
    // STOP forgets the pending overlay, which may hold the only record of a write that already
    // succeeded: requests (after a release) wait for a fresh status read, as after a failed write.
    g_svc->fresh_read_after_ms = now;
    g_svc->guard.stop();
    g_svc->sched.request_stop(); // drops queued writes
    clear_pending_locked();
    Setpoints off;
    off.on = false; // the STOP write itself
    g_svc->pending.accept(off);
    if (g_svc->sim_on) {
        g_svc->uart_stop_pending = true; // and to a real supply on the UART (see Service)
    }
    g_svc->state_seq++;
    g_svc->last_stop_ms = now;
    if (repeat) {
        return;
    }
    char text[120];
    const int stop_src = g_stop_src.load();
    char who[48];
    if (stop_src == PSU_SRC_REMOTE || stop_src == PSU_SRC_BENCHLINK) { // both always give a name
        snprintf(who, sizeof(who), "%s", g_stop_names[g_stop_name_slot.load() & 3]);
    } else {
        snprintf(who, sizeof(who), "%s", source_phrase(stop_src));
    }
    snprintf(text, sizeof(text), "STOP from %s. The output is off and stays off until STOP is released.", who);
    add_event_locked(rdc::EventLevel::warning, "stop", text);
}

class Lock {
 public:
    Lock() {
        xSemaphoreTake(main_mtx(), portMAX_DELAY);
        apply_pending_stop_locked();
    }
    ~Lock() {
        xSemaphoreGive(main_mtx());
        if (g_log_count.load() != 0) {
            flush_event_log();
        }
    }
    Lock(const Lock &) = delete;
    Lock &operator=(const Lock &) = delete;
};

class HistLock {
 public:
    HistLock() { xSemaphoreTake(hist_mtx(), portMAX_DELAY); }
    ~HistLock() { xSemaphoreGive(hist_mtx()); }
    HistLock(const HistLock &) = delete;
    HistLock &operator=(const HistLock &) = delete;
};

// The setpoints in effect: the last read values, overlaid with accepted writes that have not been
// confirmed by a status read yet. Every check uses this, never the read values alone.
Setpoints current_locked() {
    Setpoints s;
    s.v_set = g_svc->state.v_set;
    s.i_set = g_svc->state.i_set;
    s.on = g_svc->state.output;
    return g_svc->pending.effective(s);
}

// Forget writes that will not happen (STOP, Local mode, a failed write, a mode switch): the read
// values are the truth again, and the limits are checked on them after the next read.
// Every accepted write has ended, and a status read sent after the last one shows what the supply holds.
bool writes_settled_locked() {
    const Service &s = *g_svc;
    return s.sched.pending_writes() == 0 && !s.sched.write_in_flight() && !s.sched.stop_pending() && s.pending.empty() &&
           (s.last_write_end_ms < 0 ||
            s.group_read_ms[static_cast<size_t>(GroupId::status)] >= s.last_write_end_ms);
}

// A write that changes a preset is queued or on the wire. M0 holds the OVP and OCP in force; a recall
// changes them as well.
bool preset_write_waiting_locked() {
    const rdc::PollScheduler &q = g_svc->sched;
    return q.write_waiting(rdc::reg::kPreset, rdc::reg::kPreset) ||
           q.write_waiting(rdc::reg::kPresetsFirst, rdc::reg::kPresetsFirst + 4 * 10 - 1);
}

void clear_pending_locked() {
    g_svc->pending.clear();
    g_svc->check_limits = true;
}

// Setpoint changes (and anything that can switch the output on) need a live link: a request
// checked against values that are seconds old could pass a limit it should not. Output OFF and
// STOP never come here. Returns false with the 409 sentence in err.
bool require_link_ok_locked(char *err, size_t len) {
    if (g_svc->sched.link(now_ms()) != LinkState::ok) {
        snprintf(err, len, "The supply is not answering right now; try again when the link is back.");
        return false;
    }
    if (g_svc->fresh_read_after_ms >= 0) {
        snprintf(err, len, "Waiting for a fresh reading of the supply (after Local mode, a lost link or a "
                           "failed write). Changes are accepted again in about a second.");
        return false;
    }
    return true;
}

// Rounds requested setpoints to what their registers will actually hold (the encoders round to
// the nearest step), so the guard checks, and the pending overlay keeps, the values that will
// apply: 0.016 A on a 10 mA supply is 0.02 A, and at 60 V that is 1.2 W, not 0.96 W. A value
// that cannot be encoded is left as it is; queueing refuses it later with the right sentence.
void normalize_to_registers_locked(Setpoints &sp) {
    const Service &s = *g_svc;
    if (s.model == nullptr) {
        return;
    }
    if (sp.v_set) {
        if (const std::optional<uint16_t> raw = rdc::encode_voltage(*s.model, *sp.v_set)) {
            sp.v_set = static_cast<float>(*raw) / static_cast<float>(s.model->v_div);
        }
    }
    if (sp.i_set) {
        const std::optional<uint16_t> div = rdc::current_divisor(*s.model, s.state.current_range);
        const std::optional<uint16_t> raw = rdc::encode_current(*s.model, *sp.i_set, s.state.current_range);
        if (div && raw) {
            sp.i_set = static_cast<float>(*raw) / static_cast<float>(*div);
        }
    }
}

// May the controller switch from the real supply to the simulator? Only when nothing can leave the
// real output running unsupervised: it must be off as READ from the supply (real_out_maybe_on
// survives transport resets, so a reset that makes the link "none" cannot skip this), and no write
// may be queued, on the wire or pending. With no supply ever seen since boot, the flag is clear.
bool sim_enable_allowed_locked(char *err, size_t len) {
    const Service &s = *g_svc;
    if (s.sim_on) {
        return true;
    }
    if (s.sched.pending_writes() > 0 || s.sched.write_in_flight() || !s.pending.empty() ||
        s.fresh_read_after_ms >= 0) {
        snprintf(err, len, "Writes to the real supply are still on their way. Try again in a moment.");
        return false;
    }
    if (s.real_out_maybe_on) {
        snprintf(err, len, "The real supply's output may be on. Switch it off, and let the controller read it back, "
                           "before switching to the simulator.");
        return false;
    }
    return true;
}

// The sentence (and status) when a value cannot be encoded: a range model whose current range is
// not read yet (409), or a value too large for the 16-bit register (422).
int encode_failed_locked(const char *what, float value, const char *unit, bool is_current, char *err, size_t len) {
    if (is_current && g_svc->model != nullptr && g_svc->model->has_ranges() && !g_svc->state.current_range) {
        snprintf(err, len, "The current range of the supply is not known yet. Try again in a moment.");
        return 409;
    }
    char a[16];
    rdc::format_number(value, a, sizeof(a));
    snprintf(err, len, "%s %s %s is above what this supply can store.", what, a, unit);
    return 422;
}

double round_to(float v, int decimals) {
    double m = 1.0;
    for (int k = 0; k < decimals; k++) {
        m *= 10.0;
    }
    return std::round(static_cast<double>(v) * m) / m;
}

void add_num(cJSON *o, const char *key, const std::optional<float> &v, int decimals) {
    if (v && std::isfinite(*v)) {
        cJSON_AddNumberToObject(o, key, round_to(*v, decimals));
    } else {
        cJSON_AddNullToObject(o, key);
    }
}

void add_bool(cJSON *o, const char *key, const std::optional<bool> &v) {
    if (v) {
        cJSON_AddBoolToObject(o, key, *v);
    } else {
        cJSON_AddNullToObject(o, key);
    }
}

// Prints obj into buf and deletes it. Returns the length, or -1 when it does not fit.
int print_into(cJSON *obj, char *buf, size_t len) {
    if (obj == nullptr) {
        return -1;
    }
    const bool ok = len > 5 && cJSON_PrintPreallocated(obj, buf, static_cast<int>(len) - 5, false);
    cJSON_Delete(obj);
    return ok ? static_cast<int>(strlen(buf)) : -1;
}

// "12.345" / "null", trailing zeros dropped. buf >= 24 bytes.
const char *fmt_float(float v, int decimals, char *buf, size_t len) {
    if (!std::isfinite(v)) {
        snprintf(buf, len, "null");
        return buf;
    }
    snprintf(buf, len, "%.*f", decimals, static_cast<double>(v));
    if (decimals > 0) {
        char *p = buf + strlen(buf) - 1;
        while (p > buf && *p == '0') {
            *p-- = '\0';
        }
        if (*p == '.') {
            *p = '\0';
        }
    }
    if (strcmp(buf, "-0") == 0) {
        snprintf(buf, len, "0");
    }
    return buf;
}

// Appends printf output to a buffer; tracks overflow.
struct Out {
    char *buf;
    size_t len;
    size_t off = 0;
    bool ok = true;
    void put(const char *fmt, ...) __attribute__((format(printf, 2, 3))) {
        if (!ok) {
            return;
        }
        va_list ap;
        va_start(ap, fmt);
        const int n = vsnprintf(buf + off, len - off, fmt, ap);
        va_end(ap);
        if (n < 0 || static_cast<size_t>(n) >= len - off) {
            ok = false;
            return;
        }
        off += static_cast<size_t>(n);
    }
    int result() const { return ok ? static_cast<int>(off) : -1; }
};

// --- model / refusals ---------------------------------------------------------------------------

// The 409 sentence when no model is known (never guess). Caller holds g_mtx.
void no_model_text_locked(char *err, size_t len) {
    const LinkState link = g_svc->sched.link(now_ms());
    if (g_svc->state.model_id && g_svc->model == nullptr) {
        snprintf(err, len,
                 "The supply reports model id %u, which this firmware does not know. Setpoints are "
                 "refused until it is added to the model table.",
                 static_cast<unsigned>(*g_svc->state.model_id));
    } else if (link == LinkState::local) {
        snprintf(err, len, "Local mode is on: the front panel is in use. Switch to Remote first.");
    } else if (link == LinkState::none) {
        snprintf(err, len, "No supply is connected.");
    } else {
        snprintf(err, len, "The supply's model is not known yet. Wait for the supply to answer, then try again.");
    }
}

// The HTTP status and sentence of a queue result. Caller holds g_mtx.
int queue_status_locked(rdc::QueueResult q, char *err, size_t len) {
    switch (q) {
        case rdc::QueueResult::queued:
        case rdc::QueueResult::coalesced:
            wake_task();
            return 200;
        case rdc::QueueResult::full:
            snprintf(err, len, "The supply is busy. Try again in a moment.");
            return 503;
        default:
            if (g_svc->sched.local()) {
                snprintf(err, len, "Local mode is on: the front panel is in use. Switch to Remote first.");
            } else {
                snprintf(err, len, "This write is not allowed.");
            }
            return 409;
    }
}

// Queues the writes of one request, all or none (PollScheduler::queue_writes): a request must
// never change the supply in part, so when the queue has no room for all of them, none is queued
// (503). One write is the same as queue_locked(). Caller holds g_mtx.
int queue_group_locked(const rdc::WriteSpan *writes, size_t n, char *err, size_t len) {
    // An on-write or a preset recall (which may switch on with "Take Out") to the real supply.
    if (!g_svc->sim_on) {
        for (size_t w = 0; w < n; w++) {
            for (size_t k = 0; k < writes[w].count; k++) {
                const uint16_t reg = static_cast<uint16_t>(writes[w].start + k);
                if ((reg == rdc::reg::kOutput && writes[w].values[k] != 0) || reg == rdc::reg::kPreset) {
                    g_svc->real_out_maybe_on = true;
                }
            }
        }
    }
    const uint32_t tag = (g_writer_task != nullptr && xTaskGetCurrentTaskHandle() == g_writer_task) ? g_writer_tag : 0;
    return queue_status_locked(g_svc->sched.queue_writes(writes, n, tag), err, len);
}

// Queues one write and maps the result to an HTTP status. Caller holds g_mtx.
int queue_locked(uint16_t start, const uint16_t *values, size_t count, char *err, size_t len) {
    rdc::WriteSpan w;
    w.start = start;
    w.values = values;
    w.count = count;
    return queue_group_locked(&w, 1, err, len);
}

// Turns accepted setpoints into writes (as test_integration's apply()). Caller holds g_mtx.
int queue_setpoints_locked(const Setpoints &sp, char *err, size_t len) {
    Service &s = *g_svc;
    std::optional<uint16_t> v, i;
    if ((sp.v_set || sp.i_set) && s.model == nullptr) {
        no_model_text_locked(err, len);
        return 409;
    }
    if (sp.v_set && !(v = rdc::encode_voltage(*s.model, *sp.v_set))) {
        return encode_failed_locked("The voltage", *sp.v_set, "V", false, err, len);
    }
    if (sp.i_set && !(i = rdc::encode_current(*s.model, *sp.i_set, s.state.current_range))) {
        return encode_failed_locked("The current", *sp.i_set, "A", true, err, len);
    }
    // All or nothing: a request must not change the supply in part (queue_group_locked).
    const uint16_t vi[2] = {v ? *v : uint16_t{0}, i ? *i : uint16_t{0}};
    const uint16_t on = (sp.on && *sp.on) ? 1 : 0;
    rdc::WriteSpan writes[2];
    size_t n = 0;
    if (v && i) {
        writes[n++] = rdc::WriteSpan{rdc::reg::kVSet, vi, 2};
    } else if (v) {
        writes[n++] = rdc::WriteSpan{rdc::reg::kVSet, &vi[0], 1};
    } else if (i) {
        writes[n++] = rdc::WriteSpan{rdc::reg::kISet, &vi[1], 1};
    }
    if (sp.on) {
        writes[n++] = rdc::WriteSpan{rdc::reg::kOutput, &on, 1};
    }
    const int status = n > 0 ? queue_group_locked(writes, n, err, len) : 200;
    if (status == 200) {
        s.pending.accept(sp);
    }
    return status;
}

// Lowers setpoints that are above the limits (after a front-panel change, new limits, or the
// model becoming known). Caller holds g_mtx.
void enforce_limits_locked(const char *why) {
    Service &s = *g_svc;
    if (!s.guard.hardware_known() || s.sched.local()) {
        return;
    }
    const Setpoints fix = s.guard.enforce(current_locked());
    if (!fix.v_set && !fix.i_set) {
        return;
    }
    char err[160];
    if (queue_setpoints_locked(fix, err, sizeof(err)) != 200) {
        // Queue full (503) or current range not read yet: try again after the next status read.
        ESP_LOGW(TAG, "could not lower the setpoints yet: %s", err);
        s.check_limits = true;
        return;
    }
    char text[160], a[16], b[16];
    if (fix.v_set && fix.i_set) {
        rdc::format_number(*fix.v_set, a, sizeof(a));
        rdc::format_number(*fix.i_set, b, sizeof(b));
        snprintf(text, sizeof(text), "Setpoints lowered to %s V and %s A to fit the limits (%s).", a, b, why);
    } else if (fix.v_set) {
        rdc::format_number(*fix.v_set, a, sizeof(a));
        snprintf(text, sizeof(text), "Voltage setpoint lowered to %s V to fit the limits (%s).", a, why);
    } else {
        rdc::format_number(*fix.i_set, b, sizeof(b));
        snprintf(text, sizeof(text), "Current setpoint lowered to %s A to fit the limits (%s).", b, why);
    }
    add_event_locked(rdc::EventLevel::warning, "setpoint_lowered", text);
}

// M0's OVP and OCP (registers 82, 83): the one write path for PUT /api/protection and the charger's
// backstop. `against` holds the setpoints the values must cover (OVP at least V set, OCP at least
// I set): for PUT /api/protection the ones in effect, for the charger the ones it is about to set.
// The ceilings are the model's (OVP v_max x 62/60, OCP i_max x 1.05). Caller holds g_mtx; the model
// is known.
int queue_protection_locked(std::optional<float> ovp, std::optional<float> ocp, const Setpoints &against, char *err,
                            size_t err_len) {
    Service &s = *g_svc;
    const Setpoints &cur = against;
    if ((ovp && !cur.v_set) || (ocp && !cur.i_set)) {
        snprintf(err, err_len, "The supply's setpoints are not known yet. Wait for the supply to answer, then try again.");
        return 409;
    }
    char a[16], b[16];
    std::optional<uint16_t> rovp, rocp;
    if (ovp) {
        const float ceiling = s.model->v_max * kOvpCeilingFactor;
        if (!std::isfinite(*ovp) || *ovp < *cur.v_set) {
            rdc::format_number(*ovp, a, sizeof(a));
            rdc::format_number(*cur.v_set, b, sizeof(b));
            snprintf(err, err_len, "OVP %s V is below the voltage setpoint of %s V.", a, b);
            return 422;
        }
        if (*ovp > ceiling + 1e-4f) {
            rdc::format_number(*ovp, a, sizeof(a));
            rdc::format_number(ceiling, b, sizeof(b));
            snprintf(err, err_len, "OVP %s V is above the supply's maximum of %s V.", a, b);
            return 422;
        }
        rovp = rdc::encode_voltage(*s.model, *ovp);
        if (!rovp) {
            return encode_failed_locked("OVP", *ovp, "V", false, err, err_len);
        }
    }
    if (ocp) {
        const float ceiling = s.model->i_max * kOcpCeilingFactor;
        if (!std::isfinite(*ocp) || *ocp < *cur.i_set) {
            rdc::format_number(*ocp, a, sizeof(a));
            rdc::format_number(*cur.i_set, b, sizeof(b));
            snprintf(err, err_len, "OCP %s A is below the current setpoint of %s A.", a, b);
            return 422;
        }
        if (*ocp > ceiling + 1e-5f) {
            rdc::format_number(*ocp, a, sizeof(a));
            rdc::format_number(ceiling, b, sizeof(b));
            snprintf(err, err_len, "OCP %s A is above the supply's maximum of %s A.", a, b);
            return 422;
        }
        rocp = rdc::encode_current(*s.model, *ocp, s.state.current_range);
        if (!rocp) {
            return encode_failed_locked("OCP", *ocp, "A", true, err, err_len);
        }
    }
    if (!rovp && !rocp) {
        return 200;
    }
    // M0 = registers 80..83 (V, I, OVP, OCP): OVP is 82, OCP 83.
    const uint16_t kOvpReg = rdc::reg::kPresetsFirst + 2;
    const uint16_t kOcpReg = rdc::reg::kPresetsFirst + 3;
    int status;
    if (rovp && rocp) {
        const uint16_t regs[2] = {*rovp, *rocp};
        status = queue_locked(kOvpReg, regs, 2, err, err_len);
    } else if (rovp) {
        status = queue_locked(kOvpReg, &*rovp, 1, err, err_len);
    } else {
        status = queue_locked(kOcpReg, &*rocp, 1, err, err_len);
    }
    if (status == 200) {
        s.sched.refresh(GroupId::presets); // read M0 back
    }
    return status;
}

// --- NVS ------------------------------------------------------------------------------------------

// Limits in NVS as u32 in units of 1/scale (V and A in micro, W in milli: finer than any model's
// step, so a limit reloads exactly; 60 V = 60,000,000 µV fits). 0 means "no limit". A value that
// would round to 0 is stored as 1 unit, so rounding can only make a limit stricter, never drop it.
std::optional<float> load_scaled(const char *key, double scale) {
    const uint32_t v = store_get_u32(kNsLimits, key, 0);
    if (v == 0) {
        return std::nullopt;
    }
    return static_cast<float>(static_cast<double>(v) / scale);
}

void save_scaled(const char *key, const std::optional<float> &v, double scale) {
    if (v && std::isfinite(*v) && *v > 0) {
        const long raw = std::lround(static_cast<double>(*v) * scale);
        store_set_u32(kNsLimits, key, static_cast<uint32_t>(raw < 1 ? 1 : raw));
    } else {
        store_erase(kNsLimits, key);
    }
}

rdc::UserLimits load_user_limits() {
    rdc::UserLimits u;
    u.v_max = load_scaled("v_max_uv", 1e6);
    u.i_max = load_scaled("i_max_ua", 1e6);
    u.p_max = load_scaled("p_max_mw", 1e3);
    return u;
}

void save_user_limits(const rdc::UserLimits &u) {
    save_scaled("v_max_uv", u.v_max, 1e6);
    save_scaled("i_max_ua", u.i_max, 1e6);
    save_scaled("p_max_mw", u.p_max, 1e3);
}

// The input source. The kind goes last, so a power cut between the writes never leaves a new kind with
// an old power.
rdc::InputConfig load_input_config() {
    rdc::InputConfig c;
    const uint8_t kind = store_get_u8(kNsLimits, "in_kind", 0);
    c.kind = kind <= static_cast<uint8_t>(rdc::InputKind::usb_pd) ? static_cast<rdc::InputKind>(kind) : rdc::InputKind::none;
    c.source_w = static_cast<float>(store_get_u32(kNsLimits, "in_src_mw", 0)) / 1000.0f;
    c.usable_pct = static_cast<float>(store_get_u32(kNsLimits, "in_share", 750)) / 10.0f;
    char why[120];
    if (!c.valid(why, sizeof(why))) {
        ESP_LOGW(TAG, "stored input source not used: %s", why);
        return rdc::InputConfig();
    }
    return c;
}

bool save_input_config(const rdc::InputConfig &c) {
    return store_set_u32(kNsLimits, "in_src_mw", static_cast<uint32_t>(std::lround(c.source_w * 1000.0f))) &&
           store_set_u32(kNsLimits, "in_share", static_cast<uint32_t>(std::lround(c.usable_pct * 10.0f))) &&
           store_set_u8(kNsLimits, "in_kind", static_cast<uint8_t>(c.kind));
}

void preset_key(int n, char *key, size_t len) {
    snprintf(key, len, "pname%d", n);
}

// ------------------------------------------------------------------------------------------------
// The psu task

// Builds the transport for the requested mode and forgets everything about the old supply.
// psu task only; holds g_mtx.
void apply_mode_locked() {
    Service &s = *g_svc;
    s.switch_pending = false;
    s.pending.clear(); // writes for the old transport will not happen
    s.master.reset();
    s.uart_master.reset();
    s.sim_transport.reset();
    s.sim.reset();
    s.load.reset();
    if (s.sim_on != s.want_sim) {
        if (s.trip.latched() != rdc::Protection::none) {
            add_event_locked(rdc::EventLevel::info, "protection_reset",
                             "Another supply is in use now: the tripped protection was the other one's.");
        }
        s.trip = rdc::bench::TripLatch(); // it was the other supply's
    }
    s.sim_on = s.want_sim;
    snprintf(s.sim_model, sizeof(s.sim_model), "%s", s.want_model);
    s.sim_ohms = s.want_ohms;
    s.sim_load = s.want_load;
    s.sim_batt = s.want_batt;

    rdc::Transport *transport = nullptr;
    if (s.sim_on) {
        const rdc::Model *m = rdc::model_by_name(s.sim_model);
        if (m == nullptr) {
            m = rdc::model_by_name(kDefaultSimModel);
        }
        s.sim = std::make_unique<rdc::SimRd60xx>(*m);
        rdc::Profile p;
        if (s.sim_load == kLoadBattery && rdc::find_builtin_profile(s.sim_batt.profile_id, p)) {
            // A battery model (core/battery_model.h): the charger can run end to end without hardware.
            rdc::BatteryModelParams bp = rdc::BatteryModelParams::for_profile(p, s.sim_batt.cells, s.sim_batt.capacity_ah,
                                                                              s.sim_batt.soc);
            bp.probe = s.sim_batt.probe;
            s.load = std::make_unique<rdc::BatteryModel>(bp);
        } else {
            s.sim_load = kLoadResistor;
            s.load = std::make_unique<rdc::ResistiveLoad>(s.sim_ohms);
        }
        s.sim->set_load(s.load.get());
        s.sim->set_reg(rdc::reg::kOutput, 0); // a new simulated supply starts with its output off
        s.sim_transport = std::make_unique<rdc::SimTransport>(*s.sim, s.clock, kSimLatencyUs, kDefaultBaud);
        transport = s.sim_transport.get();
    }
    // The UART is opened in both modes: in sim mode only for STOP (see Service::uart_master).
    if (!s.uart.ready() || s.uart.baud() != s.baud) {
        s.uart.begin(PSU_UART_NUM, PIN_PSU_TX, PIN_PSU_RX, s.baud);
    }
    if (!s.sim_on) {
        transport = s.uart.ready() ? static_cast<rdc::Transport *>(&s.uart) : nullptr;
    } else if (s.uart.ready()) {
        s.uart_master = std::make_unique<rdc::ModbusMaster>(s.uart, s.clock);
    }
    s.transport_ok = transport != nullptr;
    if (transport != nullptr) {
        s.master = std::make_unique<rdc::ModbusMaster>(*transport, s.clock);
    }

    // A different supply: nothing known about it yet. User limits, the input
    // power budget, a latched STOP and the owner of the output (a charge, or a resume waiting at boot) stay.
    const rdc::UserLimits user = s.guard.user_limits();
    const std::optional<float> budget = s.guard.budget_w();
    const bool latched = s.guard.stop_latched();
    const rdc::Source owner = s.guard.owner();
    const bool battery_fast = s.sched.battery_fast();
    // A STOP that was released before it reached the supply must still be sent.
    const bool stopped = latched || s.sched.stop_pending();
    s.guard = rdc::Guard();
    s.guard.restore_user_limits(user);
    s.guard.set_budget(budget, Setpoints());
    if (latched) {
        s.guard.stop();
    } else if (owner != rdc::Source::manual) {
        s.guard.take_ownership(owner);
    }
    s.sched = rdc::PollScheduler(sched_config());
    s.clock_keeper.reset();
    s.clock_set_ms = -1;
    s.rate_from_ms = -1;
    s.rate_hz = NAN;
    s.sched.set_battery_fast(battery_fast, now_ms());
    for (int64_t &t : s.group_read_ms) {
        t = -1;
    }
    if (stopped && s.sim_on) {
        s.uart_stop_pending = true; // the old (real) supply gets its "output off" too
    }
    if (stopped) {
        // The old scheduler's output-off write is gone with it: a latched STOP (also one pressed
        // before the first transport setup) must still reach the supply.
        s.sched.request_stop();
        Setpoints off;
        off.on = false;
        s.pending.accept(off);
    }
    s.state = rdc::SupplyState();
    s.model = nullptr;
    s.stats = rdc::MasterStats();
    s.last_link = LinkState::none;
    s.wrote_since_read = false;
    s.unknown_reported = false;
    s.cc_cv_since_ms = -1;
    s.state_seq++;
    {
        HistLock h;
        if (g_history != nullptr) {
            g_history->clear();
        }
    }
    ESP_LOGI(TAG, "supply link: %s", s.sim_on ? "simulator" : (s.transport_ok ? "UART" : "none (UART failed)"));
}

// The model from the identity block. Never guessed. Holds g_mtx.
void update_model_locked() {
    Service &s = *g_svc;
    const rdc::Model *m = rdc::model_for_id(*s.state.model_id);
    if (m == s.model) {
        if (m == nullptr && !s.unknown_reported) {
            s.unknown_reported = true;
            char text[160];
            snprintf(text, sizeof(text),
                     "The supply reports model id %u, which this firmware does not know. "
                     "Setpoints are refused until it is added.",
                     static_cast<unsigned>(*s.state.model_id));
            add_event_locked(rdc::EventLevel::alarm, "model_unknown", text);
        }
        return;
    }
    // Another (or an unknown) model: values scaled with the old model must not be shown as live.
    s.state.v_set.reset();
    s.state.i_set.reset();
    s.state.v_out.reset();
    s.state.i_out.reset();
    s.state.p_out.reset();
    s.state.v_in.reset();
    s.state.v_battery.reset();
    for (auto &preset : s.state.presets) {
        preset.reset(); // M0 holds the OVP/OCP in force
    }
    clear_pending_locked();
    s.model = m;
    s.sched.set_model(m);
    if (m == nullptr) {
        s.unknown_reported = false;
        update_model_locked(); // reports it
        return;
    }
    const uint16_t idiv = m->has_ranges() ? m->i_div_by_range[m->range_count - 1] : m->i_div;
    // The steps make the guard round the limits in force down to what the registers can hold.
    s.guard.set_hardware(rdc::hardware_limits(*m), 1.0f / static_cast<float>(idiv),
                         1.0f / static_cast<float>(m->v_div));
    s.check_limits = true;
    char fw[12] = "?";
    if (s.state.firmware_raw) {
        rdc::format_firmware(*s.state.firmware_raw, fw, sizeof(fw));
    }
    char text[120];
    snprintf(text, sizeof(text), "Found %s %s, firmware %s.", s.sim_on ? "a simulated" : "an", m->name, fw);
    add_event_locked(rdc::EventLevel::info, "psu_found", text);
}

// After every status read: front-panel changes, protection, CC/CV time, limits, history.
// Holds g_mtx. prev = the state before this read.
void after_status_locked(const rdc::SupplyState &prev, int64_t t_ms) {
    Service &s = *g_svc;
    const rdc::SupplyState &st = s.state;

    // Setpoints or output changed without a write from us: someone is at the front panel.
    if (!s.wrote_since_read) {
        const rdc::FrontPanel f = rdc::detect_front_panel(prev, st);
        if (f.kind != rdc::PanelChange::none) {
            // Manual mode: the UI just follows (info). An engine aborts on it at its next tick
            // (Measurement::front_panel_change), with its own alarm, except for the output going
            // off: that is the supply's own cut-off or protection, which the charger decides
            // about itself (done by the supply's cut-off, or output_off).
            const bool engine = s.guard.owner() != rdc::Source::manual;
            if (!engine || rdc::front_panel_counts_for_engine(f.kind)) {
                add_event_locked(engine ? rdc::EventLevel::warning : rdc::EventLevel::info, "front_panel_change",
                                 f.text);
                s.front_panel_flag = true;
            }
            s.check_limits = true;
        }
    }
    // The real output as read: only a read showing it off, with nothing outstanding, clears the flag.
    if (!s.sim_on) {
        const bool off_confirmed = st.output && !*st.output && s.pending.empty() &&
                                   s.sched.pending_writes() == 0 && !s.sched.write_in_flight();
        s.real_out_maybe_on = !off_confirmed;
    }

    // A status read sent after a failed write (with nothing outstanding) shows what the supply
    // holds: requests are accepted again.
    if (s.fresh_read_after_ms >= 0 && t_ms > s.fresh_read_after_ms && s.sched.pending_writes() == 0 &&
        !s.sched.write_in_flight()) {
        s.fresh_read_after_ms = -1;
    }

    // Backstop: after our own writes, check the limits on what the supply actually reports, so a
    // combination of writes can never leave it above them unnoticed.
    if (s.wrote_since_read) {
        s.check_limits = true;
    }
    s.wrote_since_read = false;

    // Pending setpoints the supply now reports are confirmed. If they do not show up within a few
    // reads (lost or refused write), forget them and trust the read values.
    if (!s.pending.empty()) {
        // Tolerance: a little more than half a raw step of this model.
        const float v_tol = s.model ? 0.6f / static_cast<float>(s.model->v_div) : 0.006f;
        const std::optional<uint16_t> i_div = s.model ? rdc::current_divisor(*s.model, st.current_range) : std::nullopt;
        const float i_tol = i_div ? 0.6f / static_cast<float>(*i_div) : 0.006f;
        Setpoints read;
        read.v_set = st.v_set;
        read.i_set = st.i_set;
        read.on = st.output;
        const bool outstanding = s.sched.pending_writes() > 0 || s.sched.write_in_flight();
        if (s.pending.on_status(read, v_tol, i_tol, kPendingMaxReads, outstanding)) {
            s.check_limits = true; // a write was lost or refused: check the read values
        }
    }

    // Protection trips.
    const rdc::Protection held = s.trip.latched();
    // Counted here, before a program's tick on this read may queue the next write.
    const bool settled = writes_settled_locked();
    if (settled) {
        s.settled_moments++;
    }
    s.trip.on_status(st.protection, st.output, settled);
    if (held != rdc::Protection::none && s.trip.latched() == rdc::Protection::none) {
        // Said only now that the supply reads back so, not when the reset was asked for.
        char text[120];
        if (st.output && *st.output) {
            snprintf(text, sizeof(text), "The output was switched on again: the tripped protection counts as reset.");
        } else {
            snprintf(text, sizeof(text), "Protection reset from %s. The output is off.", s.trip_by);
        }
        add_event_locked(rdc::EventLevel::info, "protection_reset", text);
    }
    if (st.protection && *st.protection != rdc::Protection::none &&
        (!prev.protection || *prev.protection == rdc::Protection::none)) {
        char text[120];
        snprintf(text, sizeof(text), "The supply's %s protection tripped. The output is off.",
                 *st.protection == rdc::Protection::other ? "over-temperature or other"
                                                          : rdc::protection_name(*st.protection));
        add_event_locked(rdc::EventLevel::alarm, "protection_tripped", text);
    }

    // The output is on although STOP is latched (and not in Local mode, where the front panel is
    // in charge): someone switched it on at the supply, or the STOP write was lost. Send STOP again.
    if (st.output && *st.output && s.guard.stop_latched() && !s.guard.local() && !s.sched.stop_pending()) {
        s.sched.request_stop();
        clear_pending_locked();
        Setpoints off;
        off.on = false;
        s.pending.accept(off);
        if (s.last_stop_alarm_ms < 0 || t_ms - s.last_stop_alarm_ms >= kStopAlarmRepeatMs) {
            s.last_stop_alarm_ms = t_ms;
            add_event_locked(rdc::EventLevel::alarm, "output_on_during_stop",
                             "The output is on although STOP is active. STOP was sent again.");
        }
    }

    // Since when CC or CV (or off) holds.
    if (st.output != prev.output || st.mode != prev.mode) {
        s.cc_cv_since_ms = t_ms;
    }

    if (s.check_limits) {
        s.check_limits = false;
        enforce_limits_locked("checked after a change");
    }

    // History: one sample per status read, at the time the read was sent.
    float v[kChannelCount] = {
        st.v_out.value_or(kNaN),
        st.i_out.value_or(kNaN),
        st.p_out.value_or(kNaN),
        st.v_set.value_or(kNaN),
        st.i_set.value_or(kNaN),
        st.output ? (*st.output ? 1.0f : 0.0f) : kNaN,
        st.v_in.value_or(kNaN),
        st.temp_int_c.value_or(kNaN),
        st.temp_ext_c.value_or(kNaN),
    };
    {
        HistLock h;
        if (g_history != nullptr) {
            g_history->append(t_ms, v);
        }
    }
    // The recorder (named recordings and the long history): a copy into its ring, never blocking.
    // A value is fresh when this read (the status block) or its own group's read, at most 5 s old,
    // brought it; a cached temperature older than that is missing, never 0.
    const auto group_fresh = [&](GroupId g) {
        const int64_t at = s.group_read_ms[static_cast<size_t>(g)];
        return at >= 0 && t_ms - at <= rdc::kAutoTempMaxAgeMs;
    };
    bool fresh[kChannelCount];
    for (size_t c = 0; c < 7; c++) {
        fresh[c] = std::isfinite(v[c]); // the status block: out1.*, in.v
    }
    fresh[7] = std::isfinite(v[7]) && group_fresh(GroupId::temperature);
    fresh[8] = std::isfinite(v[8]) && group_fresh(GroupId::battery) && v[8] >= rdc::kProbeMinC && v[8] <= rdc::kProbeMaxC;
    recorder_push(t_ms, v, fresh);
}

// Link supervision events. Holds g_mtx.
void check_link_locked(int64_t now) {
    Service &s = *g_svc;
    const LinkState link = s.sched.link(now);
    if (link == s.last_link) {
        return;
    }
    if (link == LinkState::lost && s.last_link != LinkState::none) {
        add_event_locked(rdc::EventLevel::warning, "link_lost", "The supply stopped answering.");
    } else if (link == LinkState::ok && s.last_link == LinkState::lost) {
        add_event_locked(rdc::EventLevel::info, "link_restored", "The supply answers again.");
        // Anything may have changed while it did not answer: wait for a fresh status read, and
        // forget the presets and settings until they are read again.
        s.fresh_read_after_ms = now;
        s.clock_keeper.reset(); // perhaps switched off and on
        s.clock_set_ms = -1;
        s.rate_from_ms = -1;
        s.rate_hz = NAN;
        invalidate_slow_cache_locked();
    }
    s.last_link = link;
    s.state_seq++;
}

// Sets the supply's clock when it is wrong (called after each read of it). Only while nothing else
// controls the output and nothing is queued: the clock can wait. Holds g_mtx.
void keep_clock_locked(int64_t now) {
    Service &s = *g_svc;
    if (!s.clock_auto || !s.zone_known || !time_is_valid() || s.model == nullptr || !s.state.clock ||
        s.guard.owner() != rdc::Source::manual || s.sched.local() || s.sched.stop_pending() ||
        s.sched.pending_writes() > 0 || !s.pending.empty()) {
        return;
    }
    const rdc::ClockValue local = rdc::tz_local_time(s.zone, time_unix_ms() / 1000);
    const std::optional<int64_t> should = rdc::clock_seconds(local);
    // A clock that shows no real date (a flat battery) counts as wrong.
    const int64_t shown = rdc::clock_seconds(*s.state.clock).value_or(0);
    const int64_t read_ms = s.group_read_ms[static_cast<size_t>(GroupId::clock)];
    if (should && s.clock_keeper.due(shown, read_ms, *should, now)) {
        const std::array<uint16_t, 6> regs = rdc::clock_registers(local);
        char err[160];
        if (queue_locked(rdc::reg::kYear, regs.data(), regs.size(), err, sizeof(err)) == 200) {
            s.sched.refresh(GroupId::clock);
            s.clock_set_ms = now; // said only once a read shows that the supply took it
        }
    } else if (should && s.clock_set_ms >= 0 && read_ms >= s.clock_set_ms) {
        if (std::llabs(shown - *should) <= rdc::ClockKeeper::kMaxOffS) {
            char text[120];
            snprintf(text, sizeof(text), "The supply's clock was wrong; it now shows the time in %s.", s.zone_name);
            add_event_locked(rdc::EventLevel::info, "supply_clock", text);
            s.clock_set_ms = -1;
        }
    }
    if (s.clock_keeper.take_gave_up()) {
        add_event_locked(rdc::EventLevel::warning, "supply_clock",
                         "The supply does not keep the time it is given, so its clock is no longer set.");
    }
}

void charge_poll_locked(int64_t now, bool status_read); // the charge session (below)
void charge_write_failed_locked(int64_t now);
void engines_poll_locked(int64_t now, bool status_read); // the charge session and the run (below)
void run_write_failed_locked(int64_t now);

bool run_owns_locked(); // below

// Why a forwarded read may not run now (PSU_XREAD_QUEUED: it may). Holds g_mtx.
psu_xread_t xread_refusal_locked(int64_t now) {
    Service &s = *g_svc;
    if (s.guard.owner() != rdc::Source::manual || run_owns_locked()) {
        return PSU_XREAD_ENGINE; // a charge or run needs its readings on time
    }
    if (s.sched.local()) {
        return PSU_XREAD_LOCAL;
    }
    if (s.master == nullptr || s.sched.link(now) != LinkState::ok) {
        return PSU_XREAD_LINK;
    }
    return PSU_XREAD_QUEUED;
}

Reply run_tx(rdc::ModbusMaster &m, const PollTx &tx) {
    if (tx.kind == PollKind::read) {
        return m.read_holding(tx.start, tx.count);
    }
    if (tx.single()) {
        return m.write_single(tx.start, tx.values[0]);
    }
    return m.write_multiple(tx.start, tx.values.data(), tx.count);
}

void apply_input_locked(int64_t now); // below

void psu_task(void *arg) {
    (void)arg;
    Service &s = *g_svc;
    for (;;) {
        PollTx tx;
        bool xread = false;
        int64_t wait_ms = kIdleWaitMaxMs;
        rdc::ModbusMaster *master = nullptr;
        rdc::ModbusMaster *uart_stop = nullptr;
        int64_t t_start = 0;
        {
            Lock lock;
            if (s.switch_pending) {
                apply_mode_locked();
            }
            if (s.uart_stop_pending) {
                s.uart_stop_pending = false;
                uart_stop = s.uart_master.get();
            }
            master = s.master.get();
            const int64_t now = now_ms();
            check_link_locked(now);
            apply_input_locked(now);
            engines_poll_locked(now, false); // STOP, a resume waiting, ticks without status reads
            // A forwarded read of an instrument interface: after STOP and the queued writes, ahead
            // of the scheduler's own reads (at most 2 a second, so it never starves them).
            if (master != nullptr && s.xr_state == kXrQueued && !s.sched.stop_pending() &&
                s.sched.pending_writes() == 0) {
                const psu_xread_t why = xread_refusal_locked(now);
                if (why != PSU_XREAD_QUEUED) {
                    s.xr_state = kXrFailed;
                    s.xr_exception = why == PSU_XREAD_LINK ? 0x0B : 0x06;
                    s.xr_ended_ms = now;
                    s.xr_timed_out = false;
                } else {
                    s.xr_state = kXrRunning;
                    xread = true;
                }
            }
            if (master != nullptr && !xread) {
                tx = s.sched.next(now);
                if (tx.none()) {
                    const int64_t due = s.sched.next_due_ms(now);
                    if (due - now < wait_ms) {
                        wait_ms = due - now;
                    }
                }
            }
            t_start = now;
        }
        if (uart_stop != nullptr) {
            // Simulator mode: one "output off" (register 18 = 0) to whatever is on the UART. Sent
            // from this task so STOP never blocks its caller; waits at most the master's usual
            // timeout (0.5 s); the answer (or none, with nothing plugged in) is ignored.
            (void)uart_stop->write_single(rdc::reg::kOutput, 0);
        }
        if (xread) {
            const Reply xr = master->read_holding(s.xr_start, s.xr_count); // bus I/O, no lock held
            Lock lock;
            s.xr_timed_out = !xr.answered();
            if (xr.ok() && xr.count == s.xr_count) {
                for (size_t k = 0; k < xr.count; k++) {
                    s.xr_regs[k] = xr.regs[k];
                }
                s.xr_state = kXrDone;
            } else {
                s.xr_state = kXrFailed;
                s.xr_exception = xr.result == rdc::modbus::Result::exception ? xr.exception_code : 0x0B;
            }
            s.xr_ended_ms = now_ms();
            s.stats = master->stats();
            continue;
        }
        if (tx.none()) {
            // Sleep until due, or until a write, STOP or mode switch wakes us.
            ulTaskNotifyTake(pdTRUE, rdcapp::ticks_for_us(wait_ms > 0 ? wait_ms * 1000 : 1));
            continue;
        }

        const Reply r = run_tx(*master, tx); // bus I/O, no lock held

        Lock lock;
        const int64_t now = now_ms();
        if (tx.kind == PollKind::write || tx.kind == PollKind::stop) {
            if (tx.start <= rdc::reg::kPreset && tx.start + tx.count > rdc::reg::kVSet) {
                s.wrote_since_read = true; // our own change, not the front panel's
            }
        }
        if (tx.kind == PollKind::write || tx.kind == PollKind::stop) {
            s.last_write_end_ms = now;
            // M0 holds the OVP and OCP in force; a recall changes them as well.
            if (tx.start + tx.count > rdc::reg::kPresetsFirst ||
                (tx.start <= rdc::reg::kPreset && tx.start + tx.count > rdc::reg::kPreset)) {
                s.presets_write_end_ms = now;
            }
        }
        bool status_read = false;
        if (tx.kind == PollKind::read && r.ok()) {
            const rdc::SupplyState prev = s.state;
            rdc::decode_block(s.model, tx.start, r.regs.data(), r.count, s.state);
            for (size_t g = 0; g < rdc::kGroupCount; g++) { // a wide read brings several groups
                if (tx.covers(rdc::group(static_cast<GroupId>(g), s.model))) {
                    s.group_read_ms[g] = t_start;
                }
            }
            for (size_t k = 0; k < r.count && tx.start + k < PSU_COPY_REGS; k++) {
                s.raw[tx.start + k] = r.regs[k]; // the instrument interfaces' copy
            }
            status_read = tx.group == GroupId::status;
            if (tx.group == GroupId::identity && s.state.model_id) {
                update_model_locked();
            }
            // With no write to a preset queued, this read shows what the supply holds, so every written
            // preset is confirmed (or, if its write was dropped, the cache shows the old values
            // the supply still has). The bus task is the only one sending, so a write queued
            // while this read was on the wire is still pending here and keeps its mark.
            if (tx.group == GroupId::presets && !preset_write_waiting_locked()) {
                s.presets_unconfirmed = 0;
            }
            if (tx.group == GroupId::status) {
                if (s.rate_from_ms < 0 || now - s.rate_from_ms > 2 * kRateWindowMs) { // the first, or after a gap
                    s.rate_from_ms = now;
                    s.rate_reads = 0;
                    s.rate_hz = NAN;
                } else {
                    s.rate_reads++;
                    if (now - s.rate_from_ms >= kRateWindowMs) {
                        s.rate_hz = static_cast<float>(s.rate_reads) * 1000.0f / static_cast<float>(now - s.rate_from_ms);
                        s.rate_from_ms = now;
                        s.rate_reads = 0;
                    }
                }
                after_status_locked(prev, t_start);
            }
            s.state_seq++;
        }
        const bool clock_read = tx.kind == PollKind::read && r.ok() && tx.group == GroupId::clock;
        const bool write_failed = s.sched.on_result(tx, r.result, now) == rdc::TxOutcome::failed &&
                                  (tx.kind == PollKind::write || tx.kind == PollKind::stop);
        if (write_failed && tx.kind == PollKind::write && rdc::clock_only_write(tx.start, tx.count)) {
            // Nothing else was checked on the assumption that the clock is set: the writes queued after
            // it (an "output off" among them) still go out. Our own write is tried again by the clock
            // keeper, which reports a supply that never takes it.
            if (s.clock_set_ms >= 0) {
                s.clock_set_ms = -1;
            } else {
                g_write_failures.fetch_add(1);
                count_tag_failure_locked(tx.tag);
                add_event_locked(rdc::EventLevel::warning, "write_failed", "The supply's clock could not be set. Try again.");
            }
        } else if (write_failed) {
            // The write will not happen. Writes queued after it were checked on the assumption
            // that it would (lower I, then raise V): cancel them all, so no later write goes out
            // on its own, and check everything again on fresh read values. A STOP stays.
            const bool had_more = s.sched.pending_writes() > 0;
            s.sched.cancel_writes();
            clear_pending_locked();
            // Writes before this one may have succeeded after the last status read: until a fresh
            // read shows what the supply now holds, power-relevant requests are refused.
            s.fresh_read_after_ms = now;
            // A running charge ends when the write was one of its own registers (setpoints, output,
            // M0 OVP/OCP); a cancelled setpoint write of its own is caught by its read-back check.
            // A run likewise (the same registers: setpoints, output, M0 OVP/OCP).
            if (tx.kind == PollKind::write && rdc::charge_relevant_write(tx.start, tx.count)) {
                charge_write_failed_locked(now);
                run_write_failed_locked(now);
            }
            g_write_failures.fetch_add(1);
            count_tag_failure_locked(tx.tag);
            add_event_locked(rdc::EventLevel::warning, "write_failed",
                             had_more ? "A write to the supply failed, so the changes queued after it were cancelled. "
                                        "Check the values and try again."
                                      : "A write to the supply failed. Check the values and try again.");
        }
        // Writes a cancel or a STOP dropped from the queue never reached the supply: their writers
        // hear of it as a failure too (a SCPI *OPC? must not answer as if they were done).
        {
            uint32_t dropped[rdc::kWriteQueueSize]; // every queued write can be dropped at once
            const size_t n = s.sched.take_dropped_tags(dropped, sizeof(dropped) / sizeof(dropped[0]));
            for (size_t k = 0; k < n; k++) {
                count_tag_failure_locked(dropped[k]);
            }
        }
        s.stats = master->stats();
        check_link_locked(now);
        engines_poll_locked(now_ms(), status_read); // the engines tick right after a status read
        if (clock_read) {
            keep_clock_locked(now_ms()); // after the engines: never ahead of something they write
        }
    }
}

// ------------------------------------------------------------------------------------------------
// The charge session (psu_charge.h, docs/spec/api.md "Battery charging")
//
// The session itself is core/charge_session (tested on the PC with the same loop): it ticks the
// engine, writes the backstop and the setpoints, ends with a STOP write that is read back, saves
// and resumes. Here is its ChargePort on top of the service (every call under g_mtx, from the psu
// task, or from the charge request worker for check/start). NVS and history writes go to the
// charge store's worker, never to the flash from here.

constexpr int64_t kChargeFreshWaitMs = 2000; // a check waits this long for a fresh reading
// No session object (no PSRAM at boot) but a stored session: refused at the first poll after this.
constexpr int64_t kOrphanRefuseAfterMs = 1000;

struct ChargeCtx {
    rdc::ChargeSession session;
};

float v_step_locked() {
    return g_svc->model != nullptr ? 1.0f / static_cast<float>(g_svc->model->v_div) : 0.01f;
}

float i_step_locked() {
    const std::optional<uint16_t> d =
        g_svc->model != nullptr ? rdc::current_divisor(*g_svc->model, g_svc->state.current_range) : std::nullopt;
    return d ? 1.0f / static_cast<float>(*d) : 0.01f;
}

rdc::LinkSnapshot snapshot_locked(int64_t now) {
    const Service &s = *g_svc;
    rdc::LinkSnapshot snap;
    snap.state = &s.state;
    snap.link = s.sched.link(now);
    snap.now_ms = now;
    const int64_t st = s.group_read_ms[static_cast<size_t>(GroupId::status)];
    const int64_t bt = s.group_read_ms[static_cast<size_t>(GroupId::battery)];
    const int64_t tt = s.group_read_ms[static_cast<size_t>(GroupId::temperature)];
    if (st >= 0) {
        snap.status_read_ms = st;
    }
    if (bt >= 0) {
        snap.battery_read_ms = bt;
    }
    if (tt >= 0) {
        snap.temperature_read_ms = tt; // the internal temperature (a program's temp_int)
    }
    snap.front_panel_change = s.front_panel_flag;
    snap.fast_bus = s.sched.fast_bus();
    return snap;
}

// "Output off" as the scheduler's STOP write: ahead of everything, retried until the supply
// confirms it (an ordinary write is dropped after 3 tries). The guard's STOP latch is not set.
void stop_write_locked() {
    Service &s = *g_svc;
    s.sched.request_stop();
    clear_pending_locked();
    Setpoints off;
    off.on = false;
    s.pending.accept(off);
    s.state_seq++;
    wake_task();
}

class ServicePort final : public rdc::ChargePort {
 public:
    Setpoints current() override { return current_locked(); }
    float v_step() override { return v_step_locked(); }
    float i_step() override { return i_step_locked(); }
    bool writes_outstanding() override {
        const Service &s = *g_svc;
        return s.sched.pending_writes() > 0 || s.sched.write_in_flight() || !s.pending.empty();
    }
    int set_setpoints(const Setpoints &sp, char *why, size_t len) override {
        Service &s = *g_svc;
        Setpoints n = sp;
        normalize_to_registers_locked(n);
        const rdc::Decision d = s.guard.check(rdc::Source::charger, n, current_locked());
        if (!d.ok()) {
            snprintf(why, len, "%s", d.text());
            return d.http();
        }
        return queue_setpoints_locked(d.setpoints, why, len);
    }
    int set_protection(std::optional<float> ovp, std::optional<float> ocp, const Setpoints &against, char *why,
                       size_t len) override {
        if (g_svc->model == nullptr) {
            snprintf(why, len, "the model is not known.");
            return 409;
        }
        return queue_protection_locked(ovp, ocp, against, why, len);
    }
    bool model_known() override { return g_svc->model != nullptr; }
    float ovp_ceiling() override { return rdc::ovp_ceiling(*g_svc->model); }
    float ocp_ceiling() override { return rdc::ocp_ceiling(*g_svc->model); }
    void stop_write() override { stop_write_locked(); }
    bool stop_write_pending() override { return g_svc->sched.stop_pending(); }
    void latch_stop() override {
        // As the STOP button (applied at once: this runs under g_mtx).
        g_stop_seq.fetch_add(1);
        g_stop_src.store(PSU_SRC_SYSTEM);
        g_stop_req.store(true);
        apply_pending_stop_locked();
        wake_task();
    }
    void release_output() override {
        g_svc->guard.release_ownership(rdc::Source::charger);
        g_svc->state_seq++;
    }
    void battery_fast(bool on) override { g_svc->sched.set_battery_fast(on, now_ms()); }
    void event(rdc::EventLevel level, const char *name, const char *text) override {
        add_event_locked(level, name, text);
    }
    void save(const rdc::SessionState &state, const rdc::SessionMeta &meta) override { charge_store_save(state, meta); }
    bool save_committed() override { return charge_store_committed(); }
    void erase() override { charge_store_erase(); }
    void history(const char *battery_id, const rdc::SessionSummary &summary) override {
        charge_store_session(battery_id, summary);
    }
    int64_t unix_ms() override { return time_unix_ms(); }
};

ServicePort g_port;

// Every loop of the psu task (and after each transaction): the session's STOP check, resume,
// ticks, end confirmation and protection restore.
void charge_poll_locked(int64_t now, bool status_read) {
    Service &s = *g_svc;
    if (s.orphan_stored) {
        // A stored session, but no memory for the session at boot: refused like any other resume.
        if (now < kOrphanRefuseAfterMs) {
            return;
        }
        s.orphan_stored = false;
        add_event_locked(rdc::EventLevel::alarm, "charge_resume_refused",
                         "The charge was not resumed: the controller has no memory for the charge engine.");
        // The charge ended here as any refused resume does: its recording records 60 s more and
        // ends (the normal path is the session's mode turning idle, below).
        recorder_session_ended(1);
        const Setpoints cur = current_locked();
        if (!cur.on || *cur.on) {
            stop_write_locked();
        }
        s.guard.release_ownership(rdc::Source::charger);
        // The stored session stays until a status read shows the output off (a reboot before
        // that refuses it again and switches off).
        s.orphan_erase = true;
        s.orphan_stop_done_ms = -1;
        return;
    }
    if (s.orphan_erase) {
        const int64_t st = s.group_read_ms[static_cast<size_t>(GroupId::status)];
        if (s.sched.stop_pending()) {
            s.orphan_stop_done_ms = -1;
        } else if (s.orphan_stop_done_ms < 0) {
            s.orphan_stop_done_ms = now;
        } else if (st > s.orphan_stop_done_ms && s.state.output && !*s.state.output) {
            s.orphan_erase = false;
            charge_store_erase();
        }
    }
    if (s.chg == nullptr) {
        return;
    }
    ChargeCtx &x = *s.chg;
    const rdc::ChargeSession::Mode before = x.session.mode();
    const int64_t elapsed = x.session.charger().status().elapsed_ms;
    // The flag is cleared by engines_poll_locked once the run has seen it too (each session keeps it
    // until its next tick).
    x.session.poll(g_port, snapshot_locked(now), s.guard.owner() == rdc::Source::charger, status_read);
    if (x.session.mode() != before || x.session.charger().status().elapsed_ms != elapsed) {
        s.state_seq++;
    }
    if (before != rdc::ChargeSession::Mode::idle && x.session.mode() == rdc::ChargeSession::Mode::idle) {
        recorder_session_ended(1); // its recording ends 60 s later
    }
}

void charge_write_failed_locked(int64_t now) {
    if (g_svc->chg != nullptr) {
        g_svc->chg->session.write_failed(g_port, now);
    }
}

void abort_run_for_limits_locked(bool lowered, const char *what); // below
bool run_owns_locked();                          // below

// PUT /api/limits and a configuration restore that lower a limit in force during a charge or a
// run: it ends (before the lowered setpoints are queued). A refused request, a raise, a removed or
// an unchanged limit leave it running.
constexpr const char *kLimitsChanged = "The limits were changed";

void abort_charge_for_limits_locked(bool lowered, const char *what = kLimitsChanged) {
    Service &s = *g_svc;
    if (lowered && s.chg != nullptr && (s.chg->session.running() ||
                             s.chg->session.mode() == rdc::ChargeSession::Mode::resume_pending)) {
        char text[160];
        snprintf(text, sizeof(text), "%s during the charge; it stopped.", what);
        s.chg->session.abort(g_port, now_ms(), rdc::AbortReason::external, text);
        s.state_seq++;
    }
    abort_run_for_limits_locked(lowered, what);
}

// The input source's budget as it is now, into the guard. A lower one takes the setpoints down with
// it at once; an engine whose setpoints no longer fit ends first, as with lowered limits. One whose
// setpoints still fit goes on: the guard refuses it later if it asks for more. Called from the psu
// task's loop (a report of the USB-C reader wakes it) and with every change of the setting. Caller holds g_mtx.
void apply_input_locked(int64_t now) {
    Service &s = *g_svc;
    const rdc::InputSource::State st = s.input.state(now);
    if (!(st == s.input_state)) {
        s.input_state = st;
        const rdc::Decision d = s.guard.set_budget(st.budget_w, current_locked());
        if (d.ok() && s.guard.hardware_known() && (d.setpoints.v_set || d.setpoints.i_set)) {
            abort_charge_for_limits_locked(true, "The input power dropped");
            char err[160];
            if (queue_setpoints_locked(d.setpoints, err, sizeof(err)) == 200) {
                add_event_locked(rdc::EventLevel::warning, "setpoint_lowered",
                                 "Setpoints above the input power were lowered.");
            }
        }
        s.check_limits = true; // and again on the next read (retries a lowering that failed)
        s.state_seq++;
    }
    // One event for a change, at most every 10 s: a source may negotiate several times.
    if (st == s.input_logged || (st.active && !st.source_w) ||
        (s.input_logged_ms >= 0 && now - s.input_logged_ms < 10000)) {
        return;
    }
    const bool less = st.fallback || (st.budget_w && s.input_logged.budget_w && *st.budget_w < *s.input_logged.budget_w);
    char text[160];
    if (!st.active) {
        snprintf(text, sizeof(text), "Input power: no source is set any more; only the limits apply.");
    } else {
        char src[64], a[16], b[16];
        s.input.text(now, src, sizeof(src));
        rdc::format_number(*st.source_w, a, sizeof(a));
        rdc::format_number(floorf(*st.budget_w * 10.0f + 0.001f) / 10.0f, b, sizeof(b));
        snprintf(text, sizeof(text), "Input power: %s W (%s), %s W usable at the output.", a, src, b);
    }
    add_event_locked(less ? rdc::EventLevel::warning : rdc::EventLevel::info, "input_power", text);
    s.input_logged = st;
    s.input_logged_ms = now;
}

// The 409 reasons of check and start (api.md). `output_too`: also the output state (checked after
// the wait for a fresh reading, so an "output off" sent just before the check can land first).
// Caller holds g_mtx.
bool charge_ready_locked(char *err, size_t len, bool output_too) {
    Service &s = *g_svc;
    if (s.chg == nullptr) {
        snprintf(err, len, "Charging is not available: the controller has no memory for it.");
        return false;
    }
    if (s.chg->session.owns_output()) {
        snprintf(err, len, s.chg->session.mode() == rdc::ChargeSession::Mode::ending
                               ? "The last charge is still ending (waiting for the supply to confirm its output is off)."
                               : "A charge is running. Stop it first.");
        return false;
    }
    if (run_owns_locked()) {
        snprintf(err, len, "A program or constant power is running. Stop it first: only one of them can control the "
                           "output.");
        return false;
    }
    if (s.guard.local()) {
        snprintf(err, len, "Local mode is on: the front panel is in use. Switch to Remote first.");
        return false;
    }
    if (s.guard.stop_latched() || g_stop_req.load()) {
        snprintf(err, len, "STOP is active. Release STOP first.");
        return false;
    }
    if (s.guard.owner() != rdc::Source::manual) {
        snprintf(err, len, "The output is controlled by another source. Stop it first.");
        return false;
    }
    if (s.model == nullptr) {
        no_model_text_locked(err, len);
        return false;
    }
    if (!require_link_ok_locked(err, len)) {
        return false;
    }
    if (!output_too) {
        return true;
    }
    const Setpoints cur = current_locked();
    if (!cur.on) {
        snprintf(err, len, "The supply has not reported its output state yet. Try again in a moment.");
        return false;
    }
    if (*cur.on || s.sched.pending_writes() > 0 || s.sched.write_in_flight()) {
        snprintf(err, len, *cur.on ? "The output is on. Switch it off first: the check needs the battery at rest."
                                   : "Writes to the supply are still on their way. Try again in a moment.");
        return false;
    }
    return true;
}

// What <charge> needs, copied under the lock.
struct ChargeView {
    bool present = false;
    rdc::SessionMeta meta;
    char profile_id[rdc::kProfileIdSize] = "";
    char profile_name[rdc::kProfileNameSize] = "";
    char stage_name[rdc::kStageNameSize] = "";
    rdc::ChargeMethod method = rdc::ChargeMethod::cccv;
    rdc::ChargeStatus st;
    int64_t start_unix_ms = 0;
    std::optional<float> v, i;
    rdc::Backstop backstop;
    bool have_backstop = false;
    uint8_t not_set = 0;
};

void charge_view_locked(ChargeView &v) {
    const rdc::ChargeSession &x = g_svc->chg->session;
    v.present = true;
    v.meta = x.meta();
    const rdc::Profile &p = x.charger().profile();
    snprintf(v.profile_id, sizeof(v.profile_id), "%s", p.id);
    snprintf(v.profile_name, sizeof(v.profile_name), "%s", p.name);
    v.method = p.method;
    v.st = x.charger().status();
    if (p.method == rdc::ChargeMethod::stages && v.st.stage_index < p.stages.count) {
        snprintf(v.stage_name, sizeof(v.stage_name), "%s", p.stages.list[v.st.stage_index].name);
    }
    v.start_unix_ms = x.running() ? x.meta().tracker.start_unix_ms() : x.start_unix_ms();
    v.v = x.last_v(); // null once the session ended (api.md)
    v.i = x.last_i();
    v.backstop = x.backstop();
    v.have_backstop = x.have_backstop();
    v.not_set = x.not_set();
}

void add_opt(cJSON *o, const char *key, const std::optional<float> &v, int decimals) {
    add_num(o, key, v && std::isfinite(*v) ? v : std::nullopt, decimals);
}

void add_utc(cJSON *o, const char *key, int64_t unix_ms) {
    char iso[32];
    if (unix_ms > 0 && time_format_iso(unix_ms, iso, sizeof(iso))) {
        cJSON_AddStringToObject(o, key, iso);
    } else {
        cJSON_AddNullToObject(o, key);
    }
}

cJSON *charge_options_object(const rdc::RequestEcho &o) {
    cJSON *x = cJSON_CreateObject();
    cJSON_AddStringToObject(x, "terminal", o.terminal == rdc::Terminal::battery ? "battery" : "output");
    add_opt(x, "current_a", o.current_a, 3);
    add_utc(x, "finish_by_utc", o.finish_by_unix_ms);
    cJSON_AddBoolToObject(x, "storage", o.storage);
    cJSON_AddBoolToObject(x, "equalize", o.equalize);
    cJSON_AddBoolToObject(x, "maintain", o.maintain);
    return x;
}

void add_phase(cJSON *o, const char *key, rdc::ChargePhase p) {
    if (p != rdc::ChargePhase::idle) {
        cJSON_AddStringToObject(o, key, rdc::phase_key(p));
    } else {
        cJSON_AddNullToObject(o, key);
    }
}

// <charge> (api.md).
cJSON *charge_object(const ChargeView &v) {
    const rdc::ChargeStatus &st = v.st;
    const bool running = st.outcome == rdc::ChargeOutcome::running;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "active", running);
    cJSON *b = cJSON_AddObjectToObject(o, "battery");
    if (v.meta.battery_id[0] != '\0') {
        cJSON_AddStringToObject(b, "id", v.meta.battery_id);
    } else {
        cJSON_AddNullToObject(b, "id");
    }
    cJSON_AddStringToObject(b, "name", v.meta.battery_name);
    cJSON *p = cJSON_AddObjectToObject(o, "profile");
    cJSON_AddStringToObject(p, "id", v.profile_id);
    cJSON_AddStringToObject(p, "name", v.profile_name);
    cJSON_AddStringToObject(p, "method", rdc::method_name(v.method));
    cJSON_AddItemToObject(o, "options", charge_options_object(v.meta.echo()));
    cJSON_AddStringToObject(o, "phase", rdc::phase_key(st.phase));
    cJSON_AddStringToObject(o, "phase_name", rdc::phase_name(st.phase, v.method));
    add_phase(o, "first_phase", st.first_phase);
    add_phase(o, "ended_in", running ? rdc::ChargePhase::idle : st.ended_in);
    if (v.method == rdc::ChargeMethod::stages && st.stage_count > 0) {
        cJSON *sg = cJSON_AddObjectToObject(o, "stage");
        cJSON_AddNumberToObject(sg, "index", st.stage_index);
        cJSON_AddNumberToObject(sg, "count", st.stage_count);
        cJSON_AddStringToObject(sg, "name", v.stage_name);
    } else {
        cJSON_AddNullToObject(o, "stage");
    }
    cJSON_AddStringToObject(o, "outcome", rdc::outcome_key(st.outcome));
    if (st.done != rdc::DoneReason::none) {
        cJSON_AddStringToObject(o, "done_reason", rdc::done_reason_name(st.done));
    } else {
        cJSON_AddNullToObject(o, "done_reason");
    }
    if (st.abort != rdc::AbortReason::none) {
        cJSON_AddStringToObject(o, "abort_reason", rdc::abort_reason_name(st.abort));
    } else {
        cJSON_AddNullToObject(o, "abort_reason");
    }
    cJSON_AddStringToObject(o, "text", st.text);
    // The start on the wall clock; set later than the start, it follows from the elapsed time.
    int64_t start = v.start_unix_ms;
    const int64_t unix_now = time_unix_ms();
    if (start <= 0 && unix_now > 0 && running) {
        start = unix_now - st.elapsed_ms;
    }
    add_utc(o, "started_utc", start);
    cJSON_AddNumberToObject(o, "elapsed_ms", static_cast<double>(st.elapsed_ms));
    cJSON_AddNumberToObject(o, "phase_ms", static_cast<double>(st.phase_ms));
    // An ended session: v, i, temp and remaining_ms are null (the output is off); ah, wh, soc and
    // ir_ohm keep their last values.
    add_opt(o, "v", running ? v.v : std::nullopt, 3);
    add_opt(o, "i", running ? v.i : std::nullopt, 3);
    add_opt(o, "temp", running ? st.temp_c : std::nullopt, 1);
    cJSON_AddNumberToObject(o, "ah", round_to(st.ah, 3));
    cJSON_AddNumberToObject(o, "wh", round_to(st.wh, 2));
    add_opt(o, "soc", st.soc, 3);
    if (running && st.remaining_ms) {
        cJSON_AddNumberToObject(o, "remaining_ms", static_cast<double>(*st.remaining_ms));
    } else {
        cJSON_AddNullToObject(o, "remaining_ms");
    }
    add_opt(o, "ir_ohm", st.ir_ohm, 4);
    add_opt(o, "ir_unc_ohm", st.ir_ohm ? st.ir_uncertainty_ohm : std::nullopt, 4);
    add_opt(o, "i_charge", st.i_charge_a > 0 ? std::optional<float>(st.i_charge_a) : std::nullopt, 3);
    add_opt(o, "v_final", st.v_final_v > 0 ? std::optional<float>(st.v_final_v) : std::nullopt, 3);
    add_opt(o, "term_a", st.term_a > 0 ? std::optional<float>(st.term_a) : std::nullopt, 3);
    cJSON_AddBoolToObject(o, "term_raised", st.term_raised);
    cJSON_AddBoolToObject(o, "charged", st.charged);
    if (v.have_backstop) {
        cJSON *bs = cJSON_AddObjectToObject(o, "backstop");
        add_opt(bs, "ovp", v.backstop.ovp_v > 0 ? std::optional<float>(v.backstop.ovp_v) : std::nullopt, 2);
        add_opt(bs, "ocp", v.backstop.ocp_a > 0 ? std::optional<float>(v.backstop.ocp_a) : std::nullopt, 3);
        add_opt(bs, "max_power_w",
                v.backstop.max_power_w > 0 ? std::optional<float>(v.backstop.max_power_w) : std::nullopt, 1);
        // null: the supply's lowest value (float, trickle, nickel, the output terminal).
        add_opt(bs, "cutoff_current_a", v.backstop.cutoff_current_a, 3);
        add_opt(bs, "cutoff_temp_c", v.backstop.cutoff_temp_c, 1);
        cJSON *ns = cJSON_AddArrayToObject(bs, "not_set");
        const char *names[3];
        const size_t n = rdc::backstop_not_set_names(v.not_set, names, 3);
        for (size_t k = 0; k < n; k++) {
            cJSON_AddItemToArray(ns, cJSON_CreateString(names[k]));
        }
    } else {
        cJSON_AddNullToObject(o, "backstop");
    }
    return o;
}

// <check> (api.md, from CheckResult).
cJSON *check_object(const rdc::CheckResult &r, const std::optional<float> &v_measured) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", r.ok);
    cJSON_AddStringToObject(o, "message", r.message);
    cJSON *notes = cJSON_AddArrayToObject(o, "notes");
    for (size_t k = 0; k < r.note_count && k < r.notes.size(); k++) {
        cJSON_AddItemToArray(notes, cJSON_CreateString(r.notes[k].data()));
    }
    if (!r.plausible.empty() && v_measured) {
        cJSON *pc = cJSON_AddObjectToObject(o, "plausible_cells");
        cJSON_AddNumberToObject(pc, "min", r.plausible.min);
        cJSON_AddNumberToObject(pc, "max", r.plausible.max);
    } else {
        cJSON_AddNullToObject(o, "plausible_cells");
    }
    add_opt(o, "soc", r.soc, 3);
    add_phase(o, "first_phase", r.first_phase);
    add_opt(o, "i_charge", r.i_charge_a > 0 ? std::optional<float>(r.i_charge_a) : std::nullopt, 3);
    add_opt(o, "v_final", r.v_final_v > 0 ? std::optional<float>(r.v_final_v) : std::nullopt, 3);
    add_opt(o, "term_a", r.term_a > 0 ? std::optional<float>(r.term_a) : std::nullopt, 3);
    cJSON_AddBoolToObject(o, "term_raised", r.term_raised);
    add_opt(o, "v_measured", v_measured, 3);
    return o;
}

// ------------------------------------------------------------------------------------------------
// Programs, constant power and auto-off (psu_run.h, docs/spec/api.md "Automation")
//
// The session is core/automation_session (tested on the PC with the same loop, test_host/
// auto_station.h): it ticks the sequencer or the regulator, passes their setpoints through the
// guard as Source::sequence, ends with a STOP write that is read back, and refuses a stored
// marker after a reboot. The auto-off watcher (core/auto_off) does not own the output; it is
// polled with the owner's state and only ever switches the output off. Here is their AutoPort on
// top of the service (every call under g_mtx). NVS writes go to the store worker (auto_store.h).

constexpr int64_t kRunFreshWaitMs = 2000; // a check waits this long for a fresh reading
// A stored marker but no memory for the session: refused at the first poll after this.
constexpr int64_t kRunOrphanRefuseAfterMs = 1000;

struct RunCtx {
    rdc::AutomationSession session;
    rdc::AutoOffWatcher watcher;
    char program_id[kProgramIdSize] = ""; // of the running or last run ("" inline, builder, power)
    int64_t started_t_ms = 0;
    // The start on the wall clock, fixed once: at the start, or (the clock set later) at the first
    // poll with the clock, as now minus the time run. Stable during the run and after it.
    int64_t started_unix_ms = 0;
    uint32_t run_id = 0; // <run>.id
    // The auto-off record on its way to NVS: one at a time; the watcher is marked saved only once
    // the store worker has written it, and a failed write is tried again after kAutoOffRetryMs.
    bool ao_in_flight = false;
    uint32_t ao_seq = 0;
    uint32_t ao_revision = 0;
    int64_t ao_queued_ms = 0;
    int64_t ao_retry_at_ms = 0;
    bool stack_logged = false;
};

constexpr int64_t kAutoOffRetryMs = 5000;
// The psu task's stack is logged once a run has ticked this long (its deepest paths have run).
constexpr int64_t kStackLogAfterMs = 5000;

// The end of a stored run marker when there is no memory for the session: the same end as a
// session's (core/session_core.h): the off as a STOP write, owned until a status read shows it off,
// STOP latched after 30 s without that, the marker erased once the output reads off.
rdc::SessionCore g_run_orphan_core{"program_off_unconfirmed"};

class RunPort final : public rdc::AutoPort {
 public:
    Setpoints current() override { return current_locked(); }
    float v_step() override { return v_step_locked(); }
    float i_step() override { return i_step_locked(); }
    bool writes_outstanding() override {
        const Service &s = *g_svc;
        return s.sched.pending_writes() > 0 || s.sched.write_in_flight() || !s.pending.empty();
    }
    int set_setpoints(const Setpoints &sp, char *why, size_t len) override {
        Service &s = *g_svc;
        Setpoints n = sp;
        normalize_to_registers_locked(n);
        const rdc::Decision d = s.guard.check(rdc::Source::sequence, n, current_locked());
        if (!d.ok()) {
            snprintf(why, len, "%s", d.text());
            return d.http();
        }
        return queue_setpoints_locked(d.setpoints, why, len);
    }
    void stop_write() override { stop_write_locked(); }
    bool stop_write_pending() override { return g_svc->sched.stop_pending(); }
    void latch_stop() override {
        // As the STOP button (applied at once: this runs under g_mtx).
        g_stop_seq.fetch_add(1);
        g_stop_src.store(PSU_SRC_SYSTEM);
        g_stop_req.store(true);
        apply_pending_stop_locked();
        wake_task();
    }
    void release_output() override {
        g_svc->guard.release_ownership(rdc::Source::sequence);
        g_svc->state_seq++;
    }
    void event(rdc::EventLevel level, const char *name, const char *text) override {
        add_event_locked(level, name, text);
    }
    int64_t unix_ms() override { return time_unix_ms(); }
    void probe_fast(bool on) override { g_svc->sched.set_battery_fast(on, now_ms()); }
    void save_marker(const rdc::AutoMarker &m) override { auto_store_save_marker(m); }
    bool marker_committed() override { return auto_store_marker_committed(); }
    void erase_marker() override { auto_store_erase_marker(); }
};

RunPort g_run_port;

bool run_owns_locked() {
    return g_svc->run != nullptr && g_svc->run->session.owns_output();
}

// Every loop of the psu task (and after each transaction): the run's STOP check, ticks, end
// confirmation, the refusal of a stored marker; then the auto-off watcher and its NVS record.
void run_poll_locked(int64_t now, bool status_read) {
    Service &s = *g_svc;
    if (s.run_orphan_stored) {
        // A stored marker, but no memory for the session at boot: refused like any stored run.
        if (now < kRunOrphanRefuseAfterMs) {
            return;
        }
        s.run_orphan_stored = false;
        add_event_locked(rdc::EventLevel::alarm, "program_resume_refused",
                         "A program or constant power was running when the controller restarted. Runs do not resume "
                         "after a restart; the output is switched off.");
        const Setpoints cur = current_locked();
        if (!cur.on || *cur.on) {
            // Owned until the off is read back; the marker stays until then (a reboot meanwhile
            // refuses it again and switches off).
            g_run_orphan_core.begin_ending(g_run_port, now);
            s.run_orphan_ending = true;
        } else {
            s.guard.release_ownership(rdc::Source::sequence);
            auto_store_erase_marker();
        }
        return;
    }
    if (s.run_orphan_ending) {
        const rdc::SessionCore::EndStep step = g_run_orphan_core.poll_ending(
            g_run_port, snapshot_locked(now), s.guard.owner() == rdc::Source::sequence);
        if (step != rdc::SessionCore::EndStep::waiting) {
            s.run_orphan_ending = false;
            s.guard.release_ownership(rdc::Source::sequence);
            s.state_seq++;
            if (!g_run_orphan_core.erase_pending()) {
                auto_store_erase_marker(); // else once a read shows the output off (below)
            }
        }
    } else if (g_run_orphan_core.poll_erase(g_run_port, snapshot_locked(now))) {
        auto_store_erase_marker();
    }
    if (s.run_orphan_autooff_off) {
        // A fired auto-off whose off was not confirmed before the reboot, and no memory for the
        // watcher: switch off all the same (as the watcher would, auto_off.h).
        if (now < kRunOrphanRefuseAfterMs) {
            return;
        }
        s.run_orphan_autooff_off = false;
        stop_write_locked();
        add_event_locked(rdc::EventLevel::info, "autooff_fired",
                         "The auto-off had switched the output off just before the controller restarted, but the "
                         "supply had not confirmed it; the output is switched off again.");
        s.run_orphan_autooff_confirm = true;
        s.run_orphan_autooff_sent_ms = now;
        s.run_orphan_autooff_done_ms = -1;
        s.run_orphan_autooff_latched = false;
    }
    if (s.run_orphan_autooff_confirm) {
        // As AutoOffWatcher in off_sent: done only once a status read taken after the confirmed STOP
        // write shows the output off; a read that still shows it on sends the off again. The record
        // is erased only then.
        const int64_t st = s.group_read_ms[static_cast<size_t>(GroupId::status)];
        if (s.sched.stop_pending()) {
            s.run_orphan_autooff_done_ms = -1;
        } else if (s.run_orphan_autooff_done_ms < 0) {
            s.run_orphan_autooff_done_ms = now;
        } else if (st > s.run_orphan_autooff_done_ms && s.state.output) {
            if (!*s.state.output) {
                s.run_orphan_autooff_confirm = false;
                auto_store_erase_auto_off();
            } else {
                stop_write_locked();
                s.run_orphan_autooff_done_ms = -1;
            }
        }
        if (s.run_orphan_autooff_confirm && !s.run_orphan_autooff_latched &&
            now - s.run_orphan_autooff_sent_ms >= rdc::AutoOffWatcher::kConfirmMs) {
            s.run_orphan_autooff_latched = true;
            g_run_port.latch_stop();
            add_event_locked(rdc::EventLevel::alarm, "autooff_unconfirmed",
                             "Auto-off: no confirmed off within 30 s, so STOP is now latched. The supply has not "
                             "confirmed the off; it is sent again until it reads off.");
        }
    }
    if (s.run == nullptr) {
        return;
    }
    RunCtx &x = *s.run;
    const rdc::LinkSnapshot snap = snapshot_locked(now);
    const rdc::AutomationSession::Mode before = x.session.mode();
    const int64_t elapsed = x.session.status().elapsed_ms;
    x.session.poll(g_run_port, snap, s.guard.owner() == rdc::Source::sequence, status_read);
    if (x.session.mode() != before || x.session.status().elapsed_ms != elapsed) {
        s.state_seq++;
    }
    if (before != rdc::AutomationSession::Mode::idle && x.session.mode() == rdc::AutomationSession::Mode::idle) {
        recorder_session_ended(2); // its recording ends 60 s later
    }
    if (x.started_unix_ms <= 0 && x.session.running() && x.session.status().end != rdc::AutoEnd::reboot) {
        const int64_t unix_now = time_unix_ms();
        if (unix_now > 0) {
            x.started_unix_ms = unix_now - x.session.status().elapsed_ms; // the clock was set after the start
        }
    }
    const rdc::AutoOffWatcher::State w_before = x.watcher.state();
    const bool rearmed = x.watcher.rearmed(), pending = x.watcher.restore_pending();
    x.watcher.poll(g_run_port, snap, s.guard.owner() == rdc::Source::manual, status_read);
    if (x.watcher.state() != w_before || x.watcher.rearmed() != rearmed || x.watcher.restore_pending() != pending) {
        s.state_seq++;
    }
    // D15: the record of an armed watcher (or of a fired one whose off is unconfirmed), on every
    // change and every 60 s while watching. Marked saved only once NVS has it; a failure is tried
    // again, so a stale "watching" record can never outlive a disarm.
    if (x.ao_in_flight) {
        const AutoStoreResult r = auto_store_auto_off_result(x.ao_seq);
        if (r == AutoStoreResult::done) {
            x.watcher.mark_saved(x.ao_queued_ms, x.ao_revision);
            x.ao_in_flight = false;
        } else if (r == AutoStoreResult::failed) {
            x.ao_in_flight = false;
            x.ao_retry_at_ms = now + kAutoOffRetryMs;
        }
    }
    if (!x.ao_in_flight && now >= x.ao_retry_at_ms && x.watcher.save_due(now)) {
        x.ao_revision = x.watcher.revision();
        x.ao_queued_ms = now;
        x.ao_seq = x.watcher.should_store() ? auto_store_save_auto_off(x.watcher.save(now, time_unix_ms()))
                                            : auto_store_erase_auto_off();
        x.ao_in_flight = true;
    }
    // The psu task's stack (10 KB, internal RAM): its deepest paths are a run's ticks and a charge's
    // resume. Logged once, after a run has ticked for a while.
    if (!x.stack_logged && x.session.running() && x.session.status().elapsed_ms >= kStackLogAfterMs) {
        x.stack_logged = true;
        ESP_LOGI(TAG, "psu task stack: %u of %u bytes never used (after %lld ms of a run)",
                 static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)), static_cast<unsigned>(kTaskStack),
                 static_cast<long long>(x.session.status().elapsed_ms));
    }
}

void run_write_failed_locked(int64_t now) {
    if (g_svc->run != nullptr) {
        g_svc->run->session.write_failed(g_run_port, now);
    }
}

// Lowered limits end a running program or constant power, as they end a charge
// (abort_charge_for_limits_locked).
void abort_run_for_limits_locked(bool lowered, const char *what) {
    Service &s = *g_svc;
    if (!lowered || s.run == nullptr) {
        return;
    }
    rdc::AutomationSession &x = s.run->session;
    if (x.mode() == rdc::AutomationSession::Mode::running || x.mode() == rdc::AutomationSession::Mode::finishing) {
        char text[160];
        snprintf(text, sizeof(text), "%s during %s; it stopped.", what,
                 x.kind() == rdc::AutoKind::power ? "constant power" : "the program");
        x.abort(g_run_port, now_ms(), rdc::AutoEnd::external, text);
        s.state_seq++;
    }
}

// Both engines, with one front-panel flag: each session keeps a change until its next tick, so the
// flag is cleared only after both have seen it.
void engines_poll_locked(int64_t now, bool status_read) {
    charge_poll_locked(now, status_read);
    run_poll_locked(now, status_read);
    g_svc->front_panel_flag = false;
}

// The 409 reasons of a run's check and start (api.md). `output_too`: also the output state (checked
// after the wait for a fresh reading, so an "output off" sent just before can land first). Caller
// holds g_mtx.
bool run_ready_locked(char *err, size_t len, bool output_too) {
    Service &s = *g_svc;
    if (s.run == nullptr) {
        snprintf(err, len, "Programs and constant power are not available: the controller has no memory for them.");
        return false;
    }
    if (s.run->session.owns_output()) {
        const rdc::AutomationSession::Mode m = s.run->session.mode();
        snprintf(err, len, m == rdc::AutomationSession::Mode::ending
                               ? "The last run is still ending (waiting for the supply to confirm its output is off)."
                           : m == rdc::AutomationSession::Mode::finishing
                               ? "The last run is still ending (waiting for its last setpoints to be read back)."
                               : "A program or constant power is running. Stop it first.");
        return false;
    }
    if (s.chg != nullptr && s.chg->session.owns_output()) {
        snprintf(err, len, "A charge is running. Stop it first: only one of them can control the output.");
        return false;
    }
    if (s.guard.local()) {
        snprintf(err, len, "Local mode is on: the front panel is in use. Switch to Remote first.");
        return false;
    }
    if (s.guard.stop_latched() || g_stop_req.load()) {
        snprintf(err, len, "STOP is active. Release STOP first.");
        return false;
    }
    if (s.guard.owner() != rdc::Source::manual) {
        snprintf(err, len, "The output is controlled by another source. Stop it first.");
        return false;
    }
    if (s.model == nullptr) {
        no_model_text_locked(err, len);
        return false;
    }
    if (!require_link_ok_locked(err, len)) {
        return false;
    }
    if (!output_too) {
        return true;
    }
    const Setpoints cur = current_locked();
    if (!cur.on) {
        snprintf(err, len, "The supply has not reported its output state yet. Try again in a moment.");
        return false;
    }
    if (*cur.on) {
        snprintf(err, len, "The output is on. Switch it off first: a program or constant power starts from the output off.");
        return false;
    }
    if (s.sched.pending_writes() > 0 || s.sched.write_in_flight()) {
        snprintf(err, len, "Writes to the supply are still on their way. Try again in a moment.");
        return false;
    }
    return true;
}

// What <run> needs, copied under the lock.
struct RunView {
    bool present = false;
    uint32_t id = 0;
    rdc::AutoKind kind = rdc::AutoKind::none;
    rdc::AutomationSession::Mode mode = rdc::AutomationSession::Mode::idle;
    rdc::AutoStatus st;
    char name[rdc::kProgramNameSize] = "";
    char program_id[kProgramIdSize] = "";
    int64_t max_duration_ms = 0;
    bool end_hold = false;
    bool have_step = false;
    rdc::StepKind step_kind = rdc::StepKind::hold;
    bool adjust_i = false;
    float target_w = 0;
    int64_t start_unix_ms = 0;
    std::optional<float> v, i, p; // live, while the run owns the output
};

void run_view_locked(RunView &v) {
    const Service &s = *g_svc;
    const RunCtx &x = *s.run;
    v.present = true;
    v.kind = x.session.kind();
    v.mode = x.session.mode();
    v.st = x.session.status();
    snprintf(v.program_id, sizeof(v.program_id), "%s", x.program_id);
    v.id = x.run_id;
    if (v.st.end == rdc::AutoEnd::reboot) {
        snprintf(v.name, sizeof(v.name), "%s", x.session.marker().name); // refused after a reboot
        v.program_id[0] = '\0';
    } else if (v.kind == rdc::AutoKind::power) {
        const rdc::RegulatorConfig &c = x.session.regulator();
        snprintf(v.name, sizeof(v.name), "%s", c.name);
        v.max_duration_ms = c.duration_ms;
        v.adjust_i = c.adjust_i;
        v.target_w = c.target_w;
    } else {
        const rdc::Program &p = x.session.program();
        snprintf(v.name, sizeof(v.name), "%s", p.name);
        v.max_duration_ms = p.max_duration_ms;
        v.end_hold = p.end == rdc::EndState::hold;
        if (v.st.step < p.step_count) {
            v.have_step = true;
            v.step_kind = p.steps[v.st.step].kind;
        }
    }
    v.start_unix_ms = v.st.end == rdc::AutoEnd::reboot ? x.session.marker().started_unix_ms : x.started_unix_ms;
    // Live readings while the run owns the output; null when stale (missing data is never 0).
    if (v.mode != rdc::AutomationSession::Mode::idle) {
        const rdc::AutoReading r = rdc::make_auto_reading(snapshot_locked(now_ms()), false, true);
        v.v = r.v;
        v.i = r.i;
        v.p = r.p;
    }
}

const char *run_outcome_key(const RunView &v) {
    switch (v.mode) {
        case rdc::AutomationSession::Mode::running: return "running";
        case rdc::AutomationSession::Mode::finishing: return "finishing";
        case rdc::AutomationSession::Mode::ending:
        case rdc::AutomationSession::Mode::refuse_pending: return "ending";
        case rdc::AutomationSession::Mode::idle: break;
    }
    return v.st.outcome == rdc::AutoOutcome::done ? "done" : "aborted";
}

cJSON *run_object(const RunView &v) {
    const rdc::AutoStatus &st = v.st;
    const bool ended = v.mode == rdc::AutomationSession::Mode::idle;
    const bool power = v.kind == rdc::AutoKind::power;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "id", static_cast<double>(v.id)); // different for every start
    cJSON_AddStringToObject(o, "kind", power ? "power" : "program");
    cJSON_AddStringToObject(o, "name", v.name);
    if (v.program_id[0] != '\0') {
        cJSON_AddStringToObject(o, "program_id", v.program_id);
    } else {
        cJSON_AddNullToObject(o, "program_id");
    }
    cJSON_AddStringToObject(o, "outcome", run_outcome_key(v));
    if (st.outcome != rdc::AutoOutcome::running && st.end != rdc::AutoEnd::none) {
        cJSON_AddStringToObject(o, "end", rdc::auto_end_key(st.end));
    } else {
        cJSON_AddNullToObject(o, "end");
    }
    cJSON_AddStringToObject(o, "text", st.text);
    add_utc(o, "started_utc", v.start_unix_ms); // fixed once (RunCtx::started_unix_ms)
    cJSON_AddNumberToObject(o, "elapsed_ms", static_cast<double>(st.elapsed_ms));
    if (v.max_duration_ms > 0) {
        cJSON_AddNumberToObject(o, "max_duration_s", static_cast<double>(v.max_duration_ms) / 1000.0);
    } else {
        cJSON_AddNullToObject(o, "max_duration_s"); // constant power until stopped
    }
    if (!power && v.have_step) {
        cJSON *sp = cJSON_AddObjectToObject(o, "step");
        cJSON_AddNumberToObject(sp, "index", st.step);
        cJSON_AddNumberToObject(sp, "count", st.step_count);
        cJSON_AddStringToObject(sp, "kind", rdc::step_kind_key(v.step_kind));
        cJSON *rep = cJSON_AddArrayToObject(sp, "repeat");
        for (size_t k = 0; k < st.depth && k < rdc::kMaxRepeatDepth; k++) {
            cJSON *r = cJSON_CreateObject();
            cJSON_AddNumberToObject(r, "pass", st.pass[k]);
            cJSON_AddNumberToObject(r, "times", st.times[k]);
            cJSON_AddItemToArray(rep, r);
        }
    } else {
        cJSON_AddNullToObject(o, "step");
    }
    if (power) {
        cJSON *pw = cJSON_AddObjectToObject(o, "power");
        cJSON_AddNumberToObject(pw, "target_w", round_to(v.target_w, 3));
        add_opt(pw, "p_w", st.p_w, 3);
        cJSON_AddStringToObject(pw, "adjust", v.adjust_i ? "i" : "v");
    } else {
        cJSON_AddNullToObject(o, "power");
    }
    add_opt(o, "v_set", st.v_cmd, 3);
    add_opt(o, "i_set", st.i_cmd, 4);
    cJSON_AddBoolToObject(o, "on", st.on_cmd);
    add_opt(o, "v", ended ? std::nullopt : v.v, 3);
    add_opt(o, "i", ended ? std::nullopt : v.i, 4);
    add_opt(o, "p", ended ? std::nullopt : v.p, 3);
    cJSON_AddNumberToObject(o, "ah", round_to(st.ah, 4));
    cJSON_AddNumberToObject(o, "wh", round_to(st.wh, 3));
    cJSON_AddNumberToObject(o, "missed_ms", static_cast<double>(st.missed_ms));
    cJSON_AddNumberToObject(o, "rows", st.rows);
    // Whether the end switches the output off: every abort does; a done end unless "end": "hold".
    cJSON_AddBoolToObject(o, "end_off", st.outcome == rdc::AutoOutcome::aborted || !v.end_hold);
    return o;
}

// What <auto_off> needs, copied under the lock.
struct AutoOffView {
    bool present = false;
    rdc::AutoOffWatcher::State state = rdc::AutoOffWatcher::State::disarmed;
    bool paused = false;
    rdc::AutoOffConfig config;
    char text[160] = "";
    int64_t on_since_unix_ms = 0;
    float ah = 0, wh = 0;
    int64_t missed_ms = 0;
    bool rearmed = false;
};

void auto_off_view_locked(AutoOffView &v) {
    const Service &s = *g_svc;
    const rdc::AutoOffWatcher &w = s.run->watcher;
    v.present = true;
    v.state = w.state();
    v.paused = w.armed() && s.guard.owner() != rdc::Source::manual;
    v.config = w.config();
    snprintf(v.text, sizeof(v.text), "%s", w.text());
    const int64_t unix_now = time_unix_ms();
    if (v.state == rdc::AutoOffWatcher::State::watching && unix_now > 0) {
        v.on_since_unix_ms = unix_now - w.on_ms(now_ms());
    }
    v.ah = w.ah();
    v.wh = w.wh();
    v.missed_ms = w.missed_ms();
    v.rearmed = w.rearmed();
}

cJSON *auto_off_config_object(const rdc::AutoOffConfig &c) {
    cJSON *o = cJSON_CreateObject();
    add_opt(o, "i_below_a", c.i_below_a, 4);
    if (c.i_below_a) {
        cJSON_AddNumberToObject(o, "i_below_for_s", static_cast<double>(c.i_below_for_ms) / 1000.0);
    } else {
        cJSON_AddNullToObject(o, "i_below_for_s");
    }
    add_opt(o, "ah_above", c.ah_above, 4);
    add_opt(o, "wh_above", c.wh_above, 3);
    add_opt(o, "v_above", c.v_above, 3);
    add_opt(o, "temp_above_c", c.temp_above_c, 1);
    add_utc(o, "at_utc", c.at_unix_ms.value_or(0));
    if (c.on_for_ms) {
        cJSON_AddNumberToObject(o, "on_for_s", static_cast<double>(*c.on_for_ms) / 1000.0);
    } else {
        cJSON_AddNullToObject(o, "on_for_s");
    }
    return o;
}

cJSON *auto_off_object(const AutoOffView &v) {
    cJSON *o = cJSON_CreateObject();
    const char *state = "disarmed";
    switch (v.state) {
        case rdc::AutoOffWatcher::State::disarmed: state = "disarmed"; break;
        case rdc::AutoOffWatcher::State::armed: state = v.paused ? "paused" : "armed"; break;
        case rdc::AutoOffWatcher::State::watching: state = v.paused ? "paused" : "watching"; break;
        case rdc::AutoOffWatcher::State::off_sent: state = "off_sent"; break;
    }
    cJSON_AddStringToObject(o, "state", state);
    if (v.state != rdc::AutoOffWatcher::State::disarmed) {
        cJSON_AddItemToObject(o, "config", auto_off_config_object(v.config));
    } else {
        cJSON_AddNullToObject(o, "config");
    }
    cJSON_AddStringToObject(o, "text", v.text);
    add_utc(o, "on_since_utc", v.on_since_unix_ms);
    cJSON_AddNumberToObject(o, "ah", round_to(v.ah, 4));
    cJSON_AddNumberToObject(o, "wh", round_to(v.wh, 3));
    cJSON_AddNumberToObject(o, "missed_ms", static_cast<double>(v.missed_ms));
    cJSON_AddBoolToObject(o, "rearmed", v.rearmed);
    return o;
}

// ------------------------------------------------------------------------------------------------
// JSON building from a consistent copy (built outside the lock)

struct Snap {
    rdc::SupplyState st;
    const rdc::Model *model = nullptr;
    LinkState link = LinkState::none;
    bool sim = false;
    char sim_model[12] = "";
    float sim_ohms = kDefaultSimOhms;
    bool transport_ok = false;
    bool stop_latched = false;
    bool local = false;
    rdc::Source owner = rdc::Source::manual;
    bool hw_known = false;
    rdc::InputConfig input_cfg;
    rdc::InputSource::State input;
    char input_text[96] = "";
    const char *input_chip = "";
    rdc::Limits limits;
    rdc::Limits hw;
    rdc::UserLimits user;
    uint32_t seq = 0;
    int64_t cc_cv_since_ms = -1;
    rdc::MasterStats stats;
    uint32_t baud = 0;
    float rate_hz = NAN;
    char names[10][kPresetNameLen] = {};
    char zone_name[kZoneNameLen] = ""; // "": not set
    char zone_tz[rdc::kTzTextSize] = "";
    bool clock_auto = true;
    ChargeView charge; // present only while a session runs (state.charge)
    RunView run;       // present only while a run owns the output (state.run)
    AutoOffView auto_off;
    recorder_status_t rec{}; // state.recording (a lock-free copy)
};

void add_budget(cJSON *o, const Snap &s); // below

// Caller holds g_mtx.
void snap_locked(Snap &o) {
    Service &s = *g_svc;
    o.st = s.state;
    o.model = s.model;
    o.link = s.sched.link(now_ms());
    o.sim = s.sim_on;
    snprintf(o.sim_model, sizeof(o.sim_model), "%s", s.sim_model);
    o.sim_ohms = s.sim_ohms;
    o.transport_ok = s.transport_ok;
    o.stop_latched = s.guard.stop_latched() || g_stop_req.load();
    o.local = s.guard.local();
    o.owner = s.guard.owner();
    o.hw_known = s.guard.hardware_known();
    o.input_cfg = s.input.config();
    o.input = s.input_state;
    s.input.text(now_ms(), o.input_text, sizeof(o.input_text));
    o.input_chip = rdc::pd_chip_name(s.input.device().chip);
    o.limits = s.guard.limits();
    o.hw = s.guard.hardware();
    o.user = s.guard.user_limits();
    o.seq = s.state_seq;
    o.cc_cv_since_ms = s.cc_cv_since_ms;
    o.stats = s.stats;
    o.baud = s.sim_on ? kDefaultBaud : s.baud;
    o.rate_hz = o.link == LinkState::ok ? s.rate_hz : NAN;
    memcpy(o.names, s.preset_names, sizeof(o.names));
    memcpy(o.zone_name, s.zone_name, sizeof(o.zone_name));
    memcpy(o.zone_tz, s.zone_tz, sizeof(o.zone_tz));
    o.clock_auto = s.clock_auto;
    // state.charge: the running session; while it ends (until the output is read back off) the
    // ended session; then null.
    if (s.chg != nullptr && (s.chg->session.running() || s.chg->session.mode() == rdc::ChargeSession::Mode::ending) &&
        s.chg->session.any()) {
        charge_view_locked(o.charge);
    }
    recorder_status(&o.rec);
    // state.run: the run while it owns the output (running, finishing, ending); then null, as for
    // the charge (GET /api/run keeps the last one).
    if (s.run != nullptr) {
        const rdc::AutomationSession::Mode m = s.run->session.mode();
        if (m == rdc::AutomationSession::Mode::running || m == rdc::AutomationSession::Mode::finishing ||
            m == rdc::AutomationSession::Mode::ending) {
            run_view_locked(o.run);
        }
        auto_off_view_locked(o.auto_off);
    }
}

ext_ptr<Snap> take_snap() {
    ext_ptr<Snap> s = ext_new<Snap>();
    if (!s) {
        abort(); // out of memory, as plain `new` was before
    }
    if (g_svc == nullptr) {
        s->stop_latched = g_stop_req.load();
        return s;
    }
    Lock lock;
    snap_locked(*s);
    return s;
}

void status_members(cJSON *o, const Snap &s) {
    cJSON *psu = cJSON_AddObjectToObject(o, "psu");
    cJSON_AddStringToObject(psu, "link", rdc::link_state_name(s.link));
    if (s.model != nullptr) {
        cJSON_AddStringToObject(psu, "model", s.model->name);
    } else {
        cJSON_AddNullToObject(psu, "model");
    }
    if (s.st.firmware_raw) {
        char fw[12];
        cJSON_AddStringToObject(psu, "firmware", rdc::format_firmware(*s.st.firmware_raw, fw, sizeof(fw)));
    } else {
        cJSON_AddNullToObject(psu, "firmware");
    }
    cJSON_AddBoolToObject(psu, "sim", s.sim);

    cJSON *out = cJSON_AddObjectToObject(o, "out");
    add_bool(out, "on", s.st.output);
    if (s.st.output && !*s.st.output) {
        cJSON_AddStringToObject(out, "mode", "OFF");
    } else if (s.st.output && s.st.mode) {
        cJSON_AddStringToObject(out, "mode", rdc::mode_name(*s.st.mode));
    } else {
        cJSON_AddNullToObject(out, "mode");
    }
    add_num(out, "v_set", s.st.v_set, 3);
    add_num(out, "i_set", s.st.i_set, 4);
    add_num(out, "v", s.st.v_out, 3);
    add_num(out, "i", s.st.i_out, 4);
    add_num(out, "p", s.st.p_out, 3);
    cJSON_AddStringToObject(o, "owner", rdc::source_name(s.owner));
    cJSON_AddBoolToObject(o, "stop_latched", s.stop_latched);
    cJSON_AddBoolToObject(o, "local", s.local);
    if (s.charge.present) {
        cJSON_AddItemToObject(o, "charge", charge_object(s.charge));
    } else {
        cJSON_AddNullToObject(o, "charge");
    }
    if (s.run.present) {
        cJSON_AddItemToObject(o, "run", run_object(s.run));
    } else {
        cJSON_AddNullToObject(o, "run");
    }
    if (s.auto_off.present) {
        cJSON_AddItemToObject(o, "auto_off", auto_off_object(s.auto_off));
    } else {
        cJSON_AddNullToObject(o, "auto_off"); // no memory for the automation engines
    }
    cJSON *remote = cJSON_AddObjectToObject(o, "remote");
    cJSON_AddNumberToObject(remote, "clients", g_remote_clients.load());
    const uint8_t mq = g_mqtt_bits.load();
    cJSON *mqtt = cJSON_AddObjectToObject(o, "mqtt");
    cJSON_AddBoolToObject(mqtt, "enabled", (mq & 1) != 0);
    cJSON_AddBoolToObject(mqtt, "connected", (mq & 2) != 0);
    const uint8_t bl = g_bench_bits.load();
    cJSON *bench = cJSON_AddObjectToObject(o, "benchlink");
    cJSON_AddBoolToObject(bench, "enabled", (bl & 1) != 0);
    cJSON_AddBoolToObject(bench, "connected", (bl & 2) != 0);
    if (s.rec.active) {
        cJSON *r = cJSON_AddObjectToObject(o, "recording");
        cJSON_AddStringToObject(r, "id", s.rec.id);
        cJSON_AddStringToObject(r, "name", s.rec.name);
        cJSON_AddStringToObject(r, "source", s.rec.source == 1 ? "charge" : s.rec.source == 2 ? "run" : "manual");
        cJSON_AddNumberToObject(r, "elapsed_s", round_to(static_cast<float>(s.rec.elapsed_s), 1));
        cJSON_AddNumberToObject(r, "bytes", static_cast<double>(s.rec.bytes));
        if (s.rec.left_s >= 0) {
            cJSON_AddNumberToObject(r, "left_s", static_cast<double>(s.rec.left_s));
        } else {
            cJSON_AddNullToObject(r, "left_s");
        }
        cJSON_AddNumberToObject(r, "step_s", s.rec.step_s);
    } else {
        cJSON_AddNullToObject(o, "recording");
    }
}

void add_limits(cJSON *o, const char *key, const rdc::Limits &l, bool known) {
    cJSON *x = cJSON_AddObjectToObject(o, key);
    if (known) {
        cJSON_AddNumberToObject(x, "v_max", round_to(l.v_max, 3));
        cJSON_AddNumberToObject(x, "i_max", round_to(l.i_max, 4));
        cJSON_AddNumberToObject(x, "p_max", round_to(l.p_max, 2));
    } else {
        cJSON_AddNullToObject(x, "v_max");
        cJSON_AddNullToObject(x, "i_max");
        cJSON_AddNullToObject(x, "p_max");
    }
}

cJSON *state_object(const Snap &s) {
    cJSON *o = cJSON_CreateObject();
    status_members(o, s);
    add_num(o, "v_in", s.st.v_in, 2);
    add_num(o, "temp_int", s.st.temp_int_c, 1);
    add_num(o, "temp_ext", s.st.temp_ext_c, 1);
    add_num(o, "ah", s.st.ah, 3);
    add_num(o, "wh", s.st.wh, 3);
    if (s.st.protection) {
        cJSON_AddStringToObject(o, "protection", rdc::protection_name(*s.st.protection));
    } else {
        cJSON_AddNullToObject(o, "protection");
    }
    // OVP/OCP in force: preset M0 holds the active values.
    std::optional<float> ovp, ocp;
    if (s.st.presets[0]) {
        ovp = s.st.presets[0]->ovp;
        ocp = s.st.presets[0]->ocp;
    }
    add_num(o, "ovp", ovp, 2);
    add_num(o, "ocp", ocp, 3);
    if (s.cc_cv_since_ms >= 0) {
        cJSON_AddNumberToObject(o, "cc_cv_since_ms", static_cast<double>(s.cc_cv_since_ms));
    } else {
        cJSON_AddNullToObject(o, "cc_cv_since_ms");
    }
    add_limits(o, "limits", s.limits, s.hw_known);
    add_budget(o, s);
    if (s.st.battery_mode) {
        cJSON *b = cJSON_AddObjectToObject(o, "battery");
        cJSON_AddBoolToObject(b, "mode", *s.st.battery_mode);
        add_num(b, "v", s.st.v_battery, 3);
    } else {
        cJSON_AddNullToObject(o, "battery");
    }
    return o;
}

void event_object(cJSON *o, const rdc::Event &e) {
    cJSON_AddNumberToObject(o, "id", e.id);
    cJSON_AddNumberToObject(o, "t_ms", static_cast<double>(e.t_ms));
    // The ring keeps t_ms only; the wall time follows from the clock now, if it is set.
    const int64_t unix_now = time_unix_ms();
    char iso[32];
    if (unix_now > 0 && time_format_iso(unix_now - (now_ms() - e.t_ms), iso, sizeof(iso))) {
        cJSON_AddStringToObject(o, "utc", iso);
    } else {
        cJSON_AddNullToObject(o, "utc");
    }
    cJSON_AddStringToObject(o, "level", rdc::event_level_name(e.level));
    cJSON_AddStringToObject(o, "name", e.name.data());
    cJSON_AddStringToObject(o, "text", e.text.data());
}

int send_json(cJSON *o, psu_write_fn write, void *ctx) {
    if (o == nullptr) {
        return -1;
    }
    char *text = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (text == nullptr) {
        return -1;
    }
    const int r = write(ctx, text, strlen(text));
    cJSON_free(text);
    return r;
}

// Body helpers.
cJSON *parse_object(const char *body, char *err, size_t len) {
    cJSON *o = cJSON_Parse(body != nullptr ? body : "");
    if (!cJSON_IsObject(o)) {
        cJSON_Delete(o);
        snprintf(err, len, "The request body is not a JSON object.");
        return nullptr;
    }
    return o;
}

// Reads an optional number. Returns false (with err) if present but not a number.
bool opt_number(const cJSON *o, const char *key, std::optional<float> &out, char *err, size_t len) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    if (v == nullptr || cJSON_IsNull(v)) {
        return true;
    }
    if (!cJSON_IsNumber(v)) {
        snprintf(err, len, "\"%s\" must be a number.", key);
        return false;
    }
    out = static_cast<float>(v->valuedouble);
    return true;
}

// "budget" of the state and of GET /api/limits: null without an input source. The powers are null
// while the USB-C chip has not been heard yet.
void add_budget(cJSON *o, const Snap &s) {
    if (!s.input.active) {
        cJSON_AddNullToObject(o, "budget");
        return;
    }
    cJSON *b = cJSON_AddObjectToObject(o, "budget");
    cJSON_AddStringToObject(b, "source", rdc::input_kind_name(s.input_cfg.kind));
    add_num(b, "source_w", s.input.source_w, 2);
    // Rounded down: the number shown is never more than what is allowed.
    std::optional<float> usable = s.input.budget_w;
    if (usable) {
        *usable = floorf(*usable * 10.0f + 0.001f) / 10.0f;
    }
    add_num(b, "available_w", usable, 2);
    if (s.input_text[0] != '\0') {
        cJSON_AddStringToObject(b, "text", s.input_text);
    } else {
        cJSON_AddNullToObject(b, "text");
    }
}

// The setting, as PUT /api/limits and a restore take it.
void input_members(cJSON *in, const rdc::InputConfig &c) {
    cJSON_AddStringToObject(in, "source", rdc::input_kind_name(c.kind));
    if (c.source_w > 0) {
        cJSON_AddNumberToObject(in, "source_w", round_to(c.source_w, 3));
    } else {
        cJSON_AddNullToObject(in, "source_w");
    }
    cJSON_AddNumberToObject(in, "usable_pct", round_to(c.usable_pct, 1));
}

// "input": {"source", "source_w"?, "usable_pct"?}. Missing members keep their value; a missing
// "input" leaves `out` empty. False: `err` has the sentence.
bool read_input(const cJSON *in, std::optional<rdc::InputConfig> &out, char *err, size_t err_len) {
    if (in == nullptr) {
        return true;
    }
    if (!cJSON_IsObject(in)) {
        snprintf(err, err_len, "\"input\" must be an object with source, source_w and usable_pct.");
        return false;
    }
    rdc::InputConfig c;
    if (g_svc != nullptr) {
        Lock lock;
        c = g_svc->input.config();
    }
    const cJSON *kind = cJSON_GetObjectItemCaseSensitive(in, "source");
    if (kind != nullptr) {
        const std::optional<rdc::InputKind> k = rdc::input_kind_from(cJSON_IsString(kind) ? kind->valuestring : nullptr);
        if (!k) {
            snprintf(err, err_len, "The input source is \"none\", \"manual\" or \"usb_pd\".");
            return false;
        }
        c.kind = *k;
    }
    std::optional<float> w, pct;
    if (!opt_number(in, "source_w", w, err, err_len) || !opt_number(in, "usable_pct", pct, err, err_len)) {
        return false;
    }
    if (w) c.source_w = *w;
    if (pct) c.usable_pct = *pct;
    // The power is kept while another source is chosen, so it must be possible then too.
    rdc::InputConfig probe = c;
    if (w) probe.kind = rdc::InputKind::manual;
    if (!probe.valid(err, err_len)) {
        return false;
    }
    out = c;
    return true;
}

// Puts a checked setting in force and stores it. Not under g_mtx.
int apply_input_config(const rdc::InputConfig &c, char *err, size_t err_len) {
    {
        Lock lock;
        Service &s = *g_svc;
        const int64_t now = now_ms();
        s.input.configure(now, c);
        s.input_logged_ms = -1; // the owner's change gets its event at once
        apply_input_locked(now);
        s.state_seq++; // the setting itself is shown too
    }
    input_power_update();
    if (!save_input_config(c)) {
        snprintf(err, err_len, "The input source works now but could not be saved; it is lost at the next restart.");
        return 500;
    }
    return 200;
}

}  // namespace

// ================================================================================================
// Seam implementation

extern "C" {

bool psu_service_start(void) {
    Service *s = new Service();
    // Settings from NVS (store.h key table).
    s->baud = store_get_u32(kNsPsu, "baud", kDefaultBaud);
    s->want_sim = store_get_u8(kNsPsu, "sim", 0) != 0;
    store_get_str(kNsPsu, "sim_model", s->want_model, sizeof(s->want_model), kDefaultSimModel);
    if (rdc::model_by_name(s->want_model) == nullptr) {
        snprintf(s->want_model, sizeof(s->want_model), "%s", kDefaultSimModel);
    }
    const uint32_t mohm = store_get_u32(kNsPsu, "sim_mohm", 0);
    s->want_ohms = mohm > 0 ? static_cast<float>(mohm) / 1000.0f : kDefaultSimOhms;
    s->want_load = store_get_u8(kNsPsu, "sim_load", kLoadResistor) == kLoadBattery ? kLoadBattery : kLoadResistor;
    {
        SimBatteryBlob b;
        size_t len = sizeof(b);
        rdc::Profile p;
        if (store_get_blob(kNsPsu, "sim_batt", &b, &len) && len == sizeof(b) && b.version == 1 &&
            b.profile_id[sizeof(b.profile_id) - 1] == '\0' && rdc::find_builtin_profile(b.profile_id, p) &&
            b.cells >= 1 && b.cells <= 64 && b.capacity_ah > 0 && b.soc >= 0 && b.soc <= 1) {
            snprintf(s->want_batt.profile_id, sizeof(s->want_batt.profile_id), "%s", b.profile_id);
            s->want_batt.cells = b.cells;
            s->want_batt.capacity_ah = b.capacity_ah;
            s->want_batt.soc = b.soc;
            s->want_batt.probe = b.probe != 0;
        } else if (s->want_load == kLoadBattery) {
            s->want_load = kLoadResistor;
        }
    }
    s->guard.restore_user_limits(load_user_limits());
    s->input.configure(now_ms(), load_input_config());
    for (int n = 1; n <= 9; n++) {
        char key[12];
        preset_key(n, key, sizeof(key));
        store_get_str(kNsPsu, key, s->preset_names[n], kPresetNameLen, "");
    }

    s->clock_auto = store_get_u8(kNsPsu, "clock_auto", 1) != 0;
    if (store_get_str(kNsPsu, "tz", s->zone_tz, sizeof(s->zone_tz), "") &&
        store_get_str(kNsPsu, "tz_name", s->zone_name, sizeof(s->zone_name), "") && s->zone_name[0] != '\0' &&
        rdc::tz_parse(s->zone_tz, &s->zone)) {
        s->zone_known = true;
    } else {
        s->zone_tz[0] = '\0';
        s->zone_name[0] = '\0';
    }

    // History ring in PSRAM (9 channels x 9000 samples x 4 bytes = 324 KB).
    const size_t bytes = kChannelCount * kHistoryCapacity * sizeof(float);
    float *storage = static_cast<float *>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    {
        HistLock h;
        if (storage != nullptr) {
            g_history = new rdc::History(kChannelCount, kHistoryCapacity, kHistoryDtMs, storage);
        } else {
            ESP_LOGW(TAG, "no PSRAM for the history: keeping 5 min in internal RAM");
            g_history = new rdc::History(kChannelCount, 1500, kHistoryDtMs);
        }
    }

    // The charge session: the engine is several KB, so it lives in PSRAM (CLAUDE.md: internal RAM
    // is the real limit). Without it the controller runs, only charging is refused.
    {
        // A session stored before a reboot: the charger owns the output until the resume rule has
        // decided (wall clock, fresh readings), so nobody else changes it meanwhile.
        rdc::SessionState *saved = static_cast<rdc::SessionState *>(mem_alloc_ext(sizeof(rdc::SessionState)));
        ChargeMeta *meta = static_cast<ChargeMeta *>(mem_alloc_ext(sizeof(ChargeMeta)));
        char why[160] = "";
        StoredSession stored = StoredSession::none;
        if (saved != nullptr && meta != nullptr) {
            new (saved) rdc::SessionState();
            new (meta) ChargeMeta();
            stored = charge_store_load(saved, meta, why, sizeof(why));
        } else {
            stored = charge_store_exists() ? StoredSession::invalid : StoredSession::none;
            snprintf(why, sizeof(why), "The charge was not resumed: the controller has no memory for it.");
        }
        if (void *mem = mem_calloc_ext(1, sizeof(ChargeCtx))) {
            s->chg = new (mem) ChargeCtx();
            if (stored == StoredSession::valid) {
                s->chg->session.stored(saved, meta, nullptr);
            } else if (stored == StoredSession::invalid) {
                s->chg->session.stored(nullptr, nullptr, why);
            }
        } else {
            ESP_LOGW(TAG, "no memory for the charge engine: charging is not available");
        }
        recorder_boot_charge_pending(stored != StoredSession::none); // its recording goes on only if it resumes
        if (stored != StoredSession::none) {
            s->guard.take_ownership(rdc::Source::charger);
            s->sched.set_battery_fast(true, 0);
            ESP_LOGI(TAG, "a charge session was stored before the reboot: deciding whether it resumes");
        }
        free(saved);
        free(meta);
        // No session object for a stored session: still refused like any resume, with the output
        // off (charge_poll_locked).
        s->orphan_stored = s->chg == nullptr && stored != StoredSession::none;
    }
    ESP_LOGI(TAG, "charge engine %u B in %s", static_cast<unsigned>(sizeof(ChargeCtx)),
             s->chg != nullptr && esp_ptr_external_ram(s->chg) ? "PSRAM" : "not allocated");

    // <run>.id differs across reboots too: random, mixed with the boot counter (before Wi-Fi is up
    // the hardware RNG is not fully random).
    g_run_next_id = esp_random() ^ (static_cast<uint32_t>(health_boot_count()) * 2654435761u);
    // Programs, constant power and auto-off: the session holds a whole program and its result table
    // (about 35 KB), so it lives in PSRAM. Without it the controller runs, only those are refused.
    {
        if (void *mem = mem_calloc_ext(1, sizeof(RunCtx))) {
            s->run = new (mem) RunCtx();
        } else {
            ESP_LOGW(TAG, "no memory for the automation engines: programs, constant power and auto-off are not available");
        }
        // A run that owned the output before the reboot is never resumed: it is refused at the first
        // poll with the output off, and owned by the sequence source until then.
        rdc::AutoMarker m;
        const StoredRecord marker = auto_store_load_marker(&m);
        if (marker != StoredRecord::none) {
            if (s->run != nullptr) {
                s->run->session.stored(marker == StoredRecord::valid ? &m : nullptr);
                s->run->run_id = g_run_next_id++; // the refused run is a run of its own in GET /api/run
            } else {
                s->run_orphan_stored = true;
            }
            if (!s->guard.take_ownership(rdc::Source::sequence).ok()) {
                ESP_LOGW(TAG, "a run marker and a charge were both stored: the run's refusal switches the output off");
            }
            ESP_LOGI(TAG, "a run was stored before the reboot: it is refused, the output goes off");
        }
        // D15: an armed auto-off, re-armed only when the output is still on with the same setpoints.
        rdc::AutoOffSaved a;
        const StoredRecord ao = auto_store_load_auto_off(&a);
        if (ao != StoredRecord::none && s->run != nullptr) {
            s->run->watcher.stored(ao == StoredRecord::valid ? &a : nullptr);
            ESP_LOGI(TAG, "an auto-off was armed before the reboot: deciding whether it is armed again");
        } else if (ao != StoredRecord::none) {
            // No watcher to decide on it: erased, so a later boot with memory does not re-arm an old
            // record. One that had fired without its off confirmed still switches the output off.
            s->run_orphan_autooff_off =
                ao == StoredRecord::valid && a.state == static_cast<uint8_t>(rdc::AutoOffWatcher::State::off_sent);
            if (!s->run_orphan_autooff_off) {
                auto_store_erase_auto_off();
            } // else kept until the off is read back (run_poll_locked), so a reboot meanwhile still
              // finds it and switches off again
            ESP_LOGW(TAG, "an auto-off was stored, but there is no memory for the watcher: not armed again");
        }
    }
    ESP_LOGI(TAG, "automation engines %u B in %s", static_cast<unsigned>(sizeof(RunCtx)),
             s->run != nullptr && esp_ptr_external_ram(s->run) ? "PSRAM" : "not allocated");

    {
        Lock lock;
        g_svc = s;
        apply_pending_stop_locked(); // a STOP pressed during boot
    }
    if (xTaskCreatePinnedToCore(psu_task, "psu", kTaskStack, nullptr, kTaskPriority, &g_task, kTaskCore) !=
        pdPASS) {
        ESP_LOGE(TAG, "psu task could not start");
        psu_service_event(PSU_EV_ALARM, "psu_failed", "The supply service could not start.");
        return false;
    }
    ESP_LOGI(TAG, "started (%s, %lu baud)", s->want_sim ? "simulator" : "UART", static_cast<unsigned long>(s->baud));
    return true;
}

void psu_service_brief(psu_brief_t *out) {
    memset(out, 0, sizeof(*out));
    out->stop_latched = g_stop_req.load();
    if (g_svc == nullptr) {
        return;
    }
    Lock lock;
    const Service &s = *g_svc;
    switch (s.sched.link(now_ms())) {
        case LinkState::ok: out->link = PSU_LINK_OK; break;
        case LinkState::stale: out->link = PSU_LINK_STALE; break;
        case LinkState::lost: out->link = PSU_LINK_LOST; break;
        case LinkState::local: out->link = PSU_LINK_LOCAL; break;
        default: out->link = PSU_LINK_NONE; break;
    }
    out->output_on = s.state.output.value_or(false);
    out->output_known = s.state.output.has_value();
    out->stop_latched = out->stop_latched || s.guard.stop_latched();
    out->local = s.guard.local();
    out->engine_active = s.guard.owner() == rdc::Source::charger || s.guard.owner() == rdc::Source::sequence;
}

// "zone" and "tz" of the supply's clock settings, null while no zone is set.
static void clock_zone_members(cJSON *o, const char *name, const char *tz) {
    if (name[0] != '\0') {
        cJSON_AddStringToObject(o, "zone", name);
        cJSON_AddStringToObject(o, "tz", tz);
    } else {
        cJSON_AddNullToObject(o, "zone");
        cJSON_AddNullToObject(o, "tz");
    }
}

int psu_service_status_json(char *buf, size_t len) {
    ext_ptr<Snap> s = take_snap();
    cJSON *o = cJSON_CreateObject();
    status_members(o, *s);
    // The browser gives the controller its zone when this is null (web/src/store/live.ts).
    if (s->zone_name[0] != '\0') {
        cJSON *z = cJSON_AddObjectToObject(o, "zone");
        cJSON_AddStringToObject(z, "name", s->zone_name);
        cJSON_AddStringToObject(z, "tz", s->zone_tz);
    } else {
        cJSON_AddNullToObject(o, "zone");
    }
    return print_into(o, buf, len);
}

int psu_service_state_json(char *buf, size_t len) {
    ext_ptr<Snap> s = take_snap();
    return print_into(state_object(*s), buf, len);
}

int psu_service_supply_json(char *buf, size_t len) {
    ext_ptr<Snap> sp = take_snap();
    const Snap &s = *sp;
    cJSON *o = cJSON_CreateObject();
    cJSON *info = cJSON_AddObjectToObject(o, "info");
    if (s.model != nullptr) {
        cJSON_AddStringToObject(info, "model", s.model->name);
    } else {
        cJSON_AddNullToObject(info, "model");
    }
    if (s.st.model_id) {
        cJSON_AddNumberToObject(info, "model_id", *s.st.model_id);
    } else {
        cJSON_AddNullToObject(info, "model_id");
    }
    if (s.st.serial) {
        cJSON_AddNumberToObject(info, "serial", static_cast<double>(*s.st.serial));
    } else {
        cJSON_AddNullToObject(info, "serial");
    }
    if (s.st.firmware_raw) {
        char fw[12];
        cJSON_AddStringToObject(info, "firmware", rdc::format_firmware(*s.st.firmware_raw, fw, sizeof(fw)));
    } else {
        cJSON_AddNullToObject(info, "firmware");
    }
    cJSON_AddStringToObject(info, "interface", s.sim ? "sim" : "ttl");

    cJSON *set = cJSON_AddObjectToObject(o, "settings");
    auto flag = [&](const char *key, std::optional<uint16_t> v) {
        add_bool(set, key, v ? std::optional<bool>(*v != 0) : std::nullopt);
    };
    auto num = [&](const char *key, std::optional<uint16_t> v) {
        if (v) {
            cJSON_AddNumberToObject(set, key, *v);
        } else {
            cJSON_AddNullToObject(set, key);
        }
    };
    const std::optional<rdc::SettingsValue> &sv = s.st.settings;
    num("backlight", sv ? std::optional<uint16_t>(sv->backlight) : std::nullopt);
    flag("buzzer", sv ? std::optional<uint16_t>(sv->buzzer) : std::nullopt);
    flag("boot_power", sv ? std::optional<uint16_t>(sv->boot_power) : std::nullopt);
    flag("take_ok", sv ? std::optional<uint16_t>(sv->take_ok) : std::nullopt);
    flag("take_out", sv ? std::optional<uint16_t>(sv->take_out) : std::nullopt);
    flag("logo", sv ? std::optional<uint16_t>(sv->logo) : std::nullopt);
    num("language", sv ? std::optional<uint16_t>(sv->language) : std::nullopt);

    cJSON *presets = cJSON_AddArrayToObject(o, "presets");
    for (int n = 1; n <= 9; n++) {
        cJSON *p = cJSON_CreateObject();
        cJSON_AddNumberToObject(p, "n", n);
        const std::optional<rdc::PresetValue> &pv = s.st.presets[n];
        add_num(p, "v", pv ? std::optional<float>(pv->v) : std::nullopt, 3);
        add_num(p, "i", pv ? std::optional<float>(pv->i) : std::nullopt, 4);
        add_num(p, "ovp", pv ? std::optional<float>(pv->ovp) : std::nullopt, 2);
        add_num(p, "ocp", pv ? std::optional<float>(pv->ocp) : std::nullopt, 3);
        if (s.names[n][0] != '\0') {
            cJSON_AddStringToObject(p, "name", s.names[n]);
        } else {
            cJSON_AddNullToObject(p, "name");
        }
        cJSON_AddItemToArray(presets, p);
    }
    if (s.st.calibration) {
        cJSON *cal = cJSON_AddObjectToObject(o, "calibration");
        cJSON *raw = cJSON_AddArrayToObject(cal, "raw");
        for (uint16_t v : *s.st.calibration) {
            cJSON_AddItemToArray(raw, cJSON_CreateNumber(v));
        }
        cJSON_AddNumberToObject(cal, "first_register", rdc::reg::kCalibrationFirst);
    } else {
        cJSON_AddNullToObject(o, "calibration");
    }
    cJSON *ck = cJSON_AddObjectToObject(o, "clock");
    if (s.st.clock && rdc::clock_seconds(*s.st.clock)) {
        const rdc::ClockValue &c = *s.st.clock;
        char text[24];
        snprintf(text, sizeof(text), "%04u-%02u-%02uT%02u:%02u:%02u", c.year % 10000u, c.month % 100u, c.day % 100u,
                 c.hour % 100u, c.minute % 100u, c.second % 100u);
        cJSON_AddStringToObject(ck, "shown", text);
    } else {
        cJSON_AddNullToObject(ck, "shown");
    }
    cJSON_AddBoolToObject(ck, "auto", s.clock_auto);
    clock_zone_members(ck, s.zone_name, s.zone_tz);
    cJSON *mb = cJSON_AddObjectToObject(o, "modbus");
    cJSON_AddNumberToObject(mb, "baud", s.baud);
    if (std::isfinite(s.rate_hz)) {
        cJSON_AddNumberToObject(mb, "rate_hz", round_to(s.rate_hz, 2));
    } else {
        cJSON_AddNullToObject(mb, "rate_hz"); // counted over 3 s: not known yet
    }
    cJSON *errors = cJSON_AddObjectToObject(mb, "errors");
    cJSON_AddNumberToObject(errors, "timeout", s.stats.count(rdc::modbus::Result::timeout));
    cJSON_AddNumberToObject(errors, "crc", s.stats.count(rdc::modbus::Result::crc));
    cJSON_AddNumberToObject(errors, "exception", s.stats.count(rdc::modbus::Result::exception));
    cJSON_AddNumberToObject(errors, "frame", s.stats.count(rdc::modbus::Result::frame));
    cJSON_AddNumberToObject(mb, "ok", s.stats.count(rdc::modbus::Result::ok));
    add_num(mb, "latency_ms_median", s.stats.latency_ms_median(), 1);
    add_num(mb, "latency_ms_p95", s.stats.latency_ms_p95(), 1);
    cJSON_AddBoolToObject(mb, "transport_ok", s.transport_ok);
    return print_into(o, buf, len);
}

int psu_service_limits_json(char *buf, size_t len) {
    ext_ptr<Snap> sp = take_snap();
    const Snap &s = *sp;
    cJSON *o = cJSON_CreateObject();
    if (s.hw_known) {
        cJSON_AddNumberToObject(o, "v_max", round_to(s.limits.v_max, 3));
        cJSON_AddNumberToObject(o, "i_max", round_to(s.limits.i_max, 4));
        cJSON_AddNumberToObject(o, "p_max", round_to(s.limits.p_max, 2));
    } else {
        cJSON_AddNullToObject(o, "v_max");
        cJSON_AddNullToObject(o, "i_max");
        cJSON_AddNullToObject(o, "p_max");
    }
    add_limits(o, "hardware", s.hw, s.hw_known);
    cJSON *u = cJSON_AddObjectToObject(o, "user");
    add_num(u, "v_max", s.user.v_max, 3);
    add_num(u, "i_max", s.user.i_max, 4);
    add_num(u, "p_max", s.user.p_max, 2);
    add_budget(o, s);
    cJSON *in = cJSON_AddObjectToObject(o, "input");
    input_members(in, s.input_cfg);
    if (s.input_chip[0] != '\0') {
        cJSON_AddStringToObject(in, "chip", s.input_chip);
    } else {
        cJSON_AddNullToObject(in, "chip");
    }
    return print_into(o, buf, len);
}

int psu_service_history(int64_t since_ms, const char *channels, int max_points, psu_write_fn write, void *ctx,
                        char *err, size_t err_len) {
    // Which channels.
    size_t sel[kChannelCount];
    size_t nsel = 0;
    if (channels == nullptr || channels[0] == '\0') {
        for (size_t c = 0; c < kChannelCount; c++) {
            sel[nsel++] = c;
        }
    } else {
        const char *p = channels;
        while (*p != '\0') {
            const char *end = strchr(p, ',');
            const size_t n = end != nullptr ? static_cast<size_t>(end - p) : strlen(p);
            bool found = false;
            for (size_t c = 0; c < kChannelCount; c++) {
                if (strlen(kChannels[c].name) == n && strncmp(kChannels[c].name, p, n) == 0) {
                    bool dup = false;
                    for (size_t k = 0; k < nsel; k++) {
                        dup = dup || sel[k] == c;
                    }
                    if (!dup) {
                        sel[nsel++] = c;
                    }
                    found = true;
                    break;
                }
            }
            if (!found && n > 0) {
                snprintf(err, err_len, "Unknown channel \"%.*s\".", static_cast<int>(n > 24 ? 24 : n), p);
                return 422;
            }
            p = end != nullptr ? end + 1 : p + n;
        }
    }
    if (max_points <= 0) {
        max_points = kDefaultMaxPoints;
    }
    if (max_points > kMaxMaxPoints) {
        max_points = kMaxMaxPoints;
    }

    // Copy what is needed under the lock (the network may be slow; the psu task must not wait).
    rdc::History::Span span;
    rdc::History::Buckets plan;
    float *data = nullptr; // raw: nsel x count; bucketed: nsel x count x 3 (min, max, mean)
    {
        HistLock h;
        if (g_history != nullptr) {
            span = g_history->since(since_ms < 0 ? std::numeric_limits<int64_t>::min() : since_ms);
            plan = rdc::History::plan(span, static_cast<size_t>(max_points));
            const size_t per = plan.bucketed ? 3 : 1;
            if (plan.count > 0) {
                data = static_cast<float *>(mem_alloc_ext(nsel * plan.count * per * sizeof(float)));
                if (data == nullptr) {
                    snprintf(err, err_len, "Out of memory.");
                    return 500;
                }
                for (size_t k = 0; k < nsel; k++) {
                    for (size_t j = 0; j < plan.count; j++) {
                        float *d = data + (k * plan.count + j) * per;
                        if (plan.bucketed) {
                            const rdc::History::Bucket b = g_history->bucket(sel[k], span, plan, j);
                            d[0] = b.min;
                            d[1] = b.max;
                            d[2] = b.mean;
                        } else {
                            d[0] = g_history->at(sel[k], span.first + j);
                        }
                    }
                }
            }
        }
    }

    // Stream it.
    char *chunk = static_cast<char *>(mem_alloc_ext(2048));
    if (chunk == nullptr) {
        free(data);
        snprintf(err, err_len, "Out of memory.");
        return 500;
    }
    size_t off = 0;
    bool failed = false;
    auto put = [&](const char *s) {
        const size_t n = strlen(s);
        if (off + n >= 2048) {
            failed = failed || write(ctx, chunk, off) != 0;
            off = 0;
        }
        memcpy(chunk + off, s, n);
        off += n;
    };
    char num[32];
    const bool empty = plan.count == 0;
    if (empty) {
        put("{\"t0_ms\":null");
    } else {
        snprintf(num, sizeof(num), "{\"t0_ms\":%lld", static_cast<long long>(span.t0_ms));
        put(num);
    }
    snprintf(num, sizeof(num), ",\"dt_ms\":%lld,\"ch\":", static_cast<long long>(kHistoryDtMs));
    put(num);
    if (!plan.bucketed) {
        put("{");
        for (size_t k = 0; k < nsel; k++) {
            put(k == 0 ? "\"" : ",\"");
            put(kChannels[sel[k]].name);
            put("\":[");
            for (size_t j = 0; j < plan.count; j++) {
                if (j > 0) {
                    put(",");
                }
                put(fmt_float(data[k * plan.count + j], kChannels[sel[k]].decimals, num, sizeof(num)));
            }
            put("]");
        }
        put("},\"buckets\":null}");
    } else {
        // buckets.t0_ms is the start of the first bucket (clients draw each at its middle).
        put("null,\"buckets\":{");
        snprintf(num, sizeof(num), "\"t0_ms\":%lld,", static_cast<long long>(plan.t0_ms));
        put(num);
        snprintf(num, sizeof(num), "\"dt_ms\":%lld,\"ch\":{", static_cast<long long>(plan.dt_ms));
        put(num);
        static const char *const kParts[3] = {"min", "max", "mean"};
        for (size_t k = 0; k < nsel; k++) {
            put(k == 0 ? "\"" : ",\"");
            put(kChannels[sel[k]].name);
            put("\":{");
            for (int part = 0; part < 3; part++) {
                put(part == 0 ? "\"" : ",\"");
                put(kParts[part]);
                put("\":[");
                for (size_t j = 0; j < plan.count; j++) {
                    if (j > 0) {
                        put(",");
                    }
                    put(fmt_float(data[(k * plan.count + j) * 3 + static_cast<size_t>(part)],
                                  kChannels[sel[k]].decimals, num, sizeof(num)));
                }
                put("]");
            }
            put("}");
        }
        put("}}}");
    }
    if (off > 0 && !failed) {
        write(ctx, chunk, off);
    }
    free(chunk);
    free(data);
    return 200;
}

int psu_service_events(int limit, psu_write_fn write, void *ctx) {
    if (limit <= 0) {
        limit = 100;
    }
    if (limit > static_cast<int>(kEventCapacity)) {
        limit = static_cast<int>(kEventCapacity);
    }
    rdc::Event *ev = static_cast<rdc::Event *>(mem_calloc_ext(static_cast<size_t>(limit), sizeof(rdc::Event)));
    if (ev == nullptr) {
        write(ctx, "[]", 2);
        return 500;
    }
    size_t n;
    {
        xSemaphoreTake(main_mtx(), portMAX_DELAY);
        n = g_events.newest(ev, static_cast<size_t>(limit));
        xSemaphoreGive(main_mtx());
    }
    if (write(ctx, "[", 1) == 0) {
        for (size_t k = 0; k < n; k++) {
            if (k > 0 && write(ctx, ",", 1) != 0) {
                break;
            }
            cJSON *o = cJSON_CreateObject();
            event_object(o, ev[k]);
            if (send_json(o, write, ctx) != 0) {
                break;
            }
        }
        write(ctx, "]", 1);
    }
    free(ev);
    return 200;
}

int psu_service_set_output(psu_source_t src, const char *body, char *resp, size_t resp_len, char *err,
                           size_t err_len) {
    // Every web/benchlink request is "manual" until ownership by source exists; src names it.
    cJSON *o = parse_object(body, err, err_len);
    if (o == nullptr) {
        return 400;
    }
    Setpoints req;
    bool ok = opt_number(o, "v_set", req.v_set, err, err_len) && opt_number(o, "i_set", req.i_set, err, err_len);
    const cJSON *on = cJSON_GetObjectItemCaseSensitive(o, "on");
    if (ok && on != nullptr && !cJSON_IsNull(on)) {
        if (!cJSON_IsBool(on)) {
            snprintf(err, err_len, "\"on\" must be true or false.");
            ok = false;
        } else {
            req.on = cJSON_IsTrue(on) != 0;
        }
    }
    cJSON_Delete(o);
    if (!ok) {
        return 400;
    }
    if (!req.v_set && !req.i_set && !req.on) {
        snprintf(err, err_len, "Send at least one of v_set, i_set and on.");
        return 400;
    }
    if (g_svc == nullptr) {
        snprintf(err, err_len, "The supply service is not running.");
        return 409;
    }
    {
        Lock lock;
        Service &s = *g_svc;
        const bool off_only = !req.v_set && !req.i_set && req.on && !*req.on;
        if (off_only) {
            g_run_gen.fetch_add(1); // "output off" also cancels a run start still waiting
        }
        int status;
        if (off_only && s.guard.owner() != rdc::Source::manual) {
            // Switching the output off always passes (api.md), also while an engine owns the
            // output: it ends that engine's session, with the output off.
            const int64_t now = now_ms();
            char text[120];
            if (s.chg != nullptr && s.chg->session.owns_output()) {
                // Ends the session; its "off" goes out as a STOP write and is read back.
                snprintf(text, sizeof(text), "The output was switched off from %s; the charge is stopped.",
                         source_phrase(src));
                s.chg->session.abort(g_port, now, rdc::AbortReason::stop, text);
            } else if (run_owns_locked()) {
                // The same for a program or constant power (an end already under way sends the off again).
                snprintf(text, sizeof(text), "The output was switched off from %s; %s stopped.", source_phrase(src),
                         s.run->session.kind() == rdc::AutoKind::power ? "constant power" : "the program");
                s.run->session.abort(g_run_port, now, rdc::AutoEnd::stop, text);
            } else {
                stop_write_locked();
            }
            status = 200;
        } else if (!off_only && s.model == nullptr && s.state.model_id) {
            no_model_text_locked(err, err_len); // a known id that is not in the table
            status = 409;
        } else if (!off_only && !require_link_ok_locked(err, err_len)) {
            status = 409;
        } else {
            Setpoints normalized = req;
            normalize_to_registers_locked(normalized); // check what the registers will hold
            const rdc::Decision d = s.guard.check(rdc::Source::manual, normalized, current_locked());
            if (!d.ok()) {
                snprintf(err, err_len, "%s", d.text());
                status = d.http();
            } else {
                status = queue_setpoints_locked(d.setpoints, err, err_len);
            }
        }
        if (status != 200) {
            add_event_locked(rdc::EventLevel::warning, "setpoint_refused", err);
            return status;
        }
        s.state_seq++;
    }
    ext_ptr<Snap> sp = take_snap();
    cJSON *r = cJSON_CreateObject();
    cJSON_AddItemToObject(r, "state", state_object(*sp));
    if (print_into(r, resp, resp_len) < 0) {
        snprintf(resp, resp_len, "{\"ok\":true}");
    }
    return 200;
}

uint32_t psu_service_stop_seq(void) {
    return g_stop_seq.load();
}

void psu_service_stop(psu_source_t src) {
    // Lock-free: never blocks the button or the httpd task. Applied at the next lock.
    g_stop_seq.fetch_add(1); // commands queued before it (MQTT) do not run after it
    g_run_gen.fetch_add(1); // a run start still waiting does not start
    g_stop_src.store(src);
    g_stop_req.store(true);
    wake_task();
}

int psu_service_stop_release(psu_source_t src, char *err, size_t err_len) {
    (void)err;
    (void)err_len;
    if (g_svc == nullptr) {
        g_stop_req.store(false);
        return 200;
    }
    Lock lock; // applies a pending STOP first, so a release never overtakes it
    Service &s = *g_svc;
    if (s.guard.stop_latched()) {
        s.guard.release_stop();
        s.state_seq++;
        char text[96];
        snprintf(text, sizeof(text), "STOP released from %s. The output stays off.", source_phrase(src));
        add_event_locked(rdc::EventLevel::info, "stop_released", text);
    }
    return 200;
}

int psu_service_set_local(psu_source_t src, bool on, char *err, size_t err_len) {
    if (g_svc == nullptr) {
        snprintf(err, err_len, "The supply service is not running.");
        return 409;
    }
    Lock lock;
    Service &s = *g_svc;
    if (s.guard.local() == on) {
        return 200;
    }
    if (on && s.sched.stop_pending()) {
        // Local mode stops all traffic, so a STOP still on its way would never arrive.
        snprintf(err, err_len, "STOP has not reached the supply yet; Local mode is possible once it has.");
        return 409;
    }
    const rdc::Decision d = s.guard.set_local(on);
    if (!d.ok()) {
        snprintf(err, err_len, "%s", d.text());
        return d.http();
    }
    s.sched.set_local(on, now_ms()); // Local mode drops queued writes
    if (on) {
        clear_pending_locked();
    } else {
        // The front panel may have changed anything during Local mode: requests wait for a status
        // read sent from now on, and presets and settings count as unknown until they are read
        // again (the scheduler reads everything fresh at once).
        s.fresh_read_after_ms = now_ms();
        invalidate_slow_cache_locked();
    }
    s.state_seq++;
    wake_task();
    char text[120];
    snprintf(text, sizeof(text),
             on ? "Local mode on from %s: the controller stops talking, the front panel unlocks within 3 s."
                : "Local mode off from %s: the controller reads the supply again.",
             source_phrase(src));
    add_event_locked(rdc::EventLevel::info, on ? "local_on" : "local_off", text);
    return 200;
}

int psu_service_protection_reset(psu_source_t src, char *err, size_t err_len) {
    if (g_svc == nullptr) {
        snprintf(err, err_len, "The supply service is not running.");
        return 409;
    }
    Lock lock;
    Service &s = *g_svc;
    if (s.model == nullptr) {
        no_model_text_locked(err, err_len);
        return 409;
    }
    // The register map has no documented "clear protection" register; switching the output off
    // clears the supply's protection state, and the output has to stay off anyway (api.md).
    const uint16_t off = 0;
    const int status = queue_locked(rdc::reg::kOutput, &off, 1, err, err_len);
    if (status == 200) {
        s.trip.reset();
        snprintf(s.trip_by, sizeof(s.trip_by), "%s", source_phrase(src));
        if (s.trip.latched() == rdc::Protection::none) { // else the event comes with the supply's answer
            char text[96];
            snprintf(text, sizeof(text), "Protection reset from %s: the output is switched off.", source_phrase(src));
            add_event_locked(rdc::EventLevel::info, "protection_reset", text);
        }
    }
    return status;
}

int psu_service_protection_set(psu_source_t src, const char *body, char *err, size_t err_len) {
    (void)src;
    cJSON *o = parse_object(body, err, err_len);
    if (o == nullptr) {
        return 400;
    }
    std::optional<float> ovp, ocp;
    const bool ok = opt_number(o, "ovp", ovp, err, err_len) && opt_number(o, "ocp", ocp, err, err_len);
    cJSON_Delete(o);
    if (!ok) {
        return 422;
    }
    if (!ovp && !ocp) {
        snprintf(err, err_len, "Send at least one of ovp and ocp.");
        return 422;
    }
    if (g_svc == nullptr) {
        snprintf(err, err_len, "The supply service is not running.");
        return 409;
    }
    Lock lock;
    Service &s = *g_svc;
    if (s.model == nullptr) {
        no_model_text_locked(err, err_len);
        return 409;
    }
    if (!require_link_ok_locked(err, err_len)) {
        return 409;
    }
    if (s.guard.owner() != rdc::Source::manual) {
        // The charger sets OVP and OCP as its backstop (docs/spec/charging.md).
        if (s.guard.owner() == rdc::Source::charger) {
            snprintf(err, err_len, "The output is controlled by the charger, which sets OVP and OCP itself. Stop it first.");
        } else if (s.guard.owner() == rdc::Source::sequence) {
            snprintf(err, err_len, "A program or constant power controls the output. Stop it before changing OVP or OCP.");
        } else {
            snprintf(err, err_len, "The output is controlled by another source. Stop it first.");
        }
        return 409;
    }
    // Compared with the setpoints in effect, including accepted writes not read back yet.
    const int status = queue_protection_locked(ovp, ocp, current_locked(), err, err_len);
    if (status != 200) {
        return status;
    }
    char a[16], b[16];
    char text[120];
    if (ovp && ocp) {
        rdc::format_number(*ovp, a, sizeof(a));
        rdc::format_number(*ocp, b, sizeof(b));
        snprintf(text, sizeof(text), "Protection set: OVP %s V, OCP %s A.", a, b);
    } else if (ovp) {
        rdc::format_number(*ovp, a, sizeof(a));
        snprintf(text, sizeof(text), "Protection set: OVP %s V.", a);
    } else {
        rdc::format_number(*ocp, b, sizeof(b));
        snprintf(text, sizeof(text), "Protection set: OCP %s A.", b);
    }
    s.sched.refresh(GroupId::presets); // OVP and OCP are read with them
    add_event_locked(rdc::EventLevel::info, "protection_changed", text);
    return 200;
}

int psu_service_supply_settings(psu_source_t src, const char *body, char *err, size_t err_len) {
    (void)src;
    cJSON *o = parse_object(body, err, err_len);
    if (o == nullptr) {
        return 400;
    }
    struct Field {
        const char *key;
        uint16_t reg;
        uint16_t max; // 1 = boolean
    };
    // Registers 66..72 only (api.md); ranges as far as known (RD6006 community map).
    static const Field kFields[] = {
        {"take_ok", rdc::reg::kTakeOk, 1},     {"take_out", rdc::reg::kTakeOut, 1},
        {"boot_power", rdc::reg::kBootPower, 1}, {"buzzer", rdc::reg::kBuzzer, 1},
        {"logo", rdc::reg::kLogo, 1},          {"language", rdc::reg::kLanguage, 15},
        {"backlight", rdc::reg::kBacklight, 5},
    };
    uint16_t values[7];
    bool present[7] = {};
    int count = 0;
    for (size_t k = 0; k < 7; k++) {
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, kFields[k].key);
        if (v == nullptr) {
            continue;
        }
        double x;
        if (cJSON_IsBool(v)) {
            x = cJSON_IsTrue(v) ? 1 : 0;
        } else if (cJSON_IsNumber(v)) {
            x = v->valuedouble;
        } else {
            snprintf(err, err_len, "\"%s\" must be a number or true/false.", kFields[k].key);
            cJSON_Delete(o);
            return 422;
        }
        if (x < 0 || x > kFields[k].max || x != std::floor(x)) {
            snprintf(err, err_len, "\"%s\" must be a whole number from 0 to %u.", kFields[k].key,
                     static_cast<unsigned>(kFields[k].max));
            cJSON_Delete(o);
            return 422;
        }
        values[k] = static_cast<uint16_t>(x);
        present[k] = true;
        count++;
    }
    cJSON_Delete(o);
    if (count == 0) {
        snprintf(err, err_len, "No known setting in the request (registers 66..72 only for now).");
        return 422;
    }
    if (g_svc == nullptr) {
        snprintf(err, err_len, "The supply service is not running.");
        return 409;
    }
    Lock lock;
    if (g_svc->model == nullptr) {
        no_model_text_locked(err, err_len);
        return 409;
    }
    // "Boot power" and "Take Out" switch the output on later (at power-up, on a recall): not
    // while STOP is active.
    if (g_svc->guard.stop_latched()) {
        for (size_t k = 0; k < 7; k++) {
            if (present[k] && values[k] != 0 &&
                (kFields[k].reg == rdc::reg::kBootPower || kFields[k].reg == rdc::reg::kTakeOut)) {
                snprintf(err, err_len, "STOP is active, and \"%s\" would switch the output on later. Release STOP first.",
                         kFields[k].key);
                return 409;
            }
        }
    }
    // One write per setting (as the supply has always been written), queued all or none: with
    // room for only some of them, none is queued and the request answers 503, so a request never
    // changes the settings in part (a Modbus write of 66..67 answers exception 0x06 then).
    rdc::WriteSpan writes[7];
    size_t n = 0;
    for (size_t k = 0; k < 7; k++) {
        if (present[k]) {
            writes[n++] = rdc::WriteSpan{kFields[k].reg, &values[k], 1};
        }
    }
    const int status = queue_group_locked(writes, n, err, err_len);
    if (status != 200) {
        return status;
    }
    g_svc->sched.refresh_all(); // read the settings back soon
    return 200;
}

int psu_service_preset_put(psu_source_t src, int n, const char *body, char *err, size_t err_len) {
    (void)src;
    if (n < 1 || n > 9) {
        snprintf(err, err_len, "Presets are numbered 1 to 9.");
        return 404;
    }
    cJSON *o = parse_object(body, err, err_len);
    if (o == nullptr) {
        return 400;
    }
    std::optional<float> v, i, ovp, ocp;
    bool ok = opt_number(o, "v", v, err, err_len) && opt_number(o, "i", i, err, err_len) &&
              opt_number(o, "ovp", ovp, err, err_len) && opt_number(o, "ocp", ocp, err, err_len);
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(o, "name");
    char name_buf[kPresetNameLen] = "";
    bool has_name = false;
    if (ok && name != nullptr && !cJSON_IsNull(name)) {
        if (!cJSON_IsString(name) || strlen(name->valuestring) >= kPresetNameLen) {
            snprintf(err, err_len, "\"name\" must be text of up to %u characters.",
                     static_cast<unsigned>(kPresetNameLen - 1));
            ok = false;
        } else {
            snprintf(name_buf, sizeof(name_buf), "%s", name->valuestring);
            has_name = true;
        }
    }
    cJSON_Delete(o);
    if (!ok) {
        return 422;
    }
    if (!v || !i || !ovp || !ocp) {
        snprintf(err, err_len, "A preset needs v, i, ovp and ocp.");
        return 422;
    }
    if (g_svc == nullptr) {
        snprintf(err, err_len, "The supply service is not running.");
        return 409;
    }
    int status;
    {
        Lock lock;
        Service &s = *g_svc;
        if (s.model == nullptr) {
            no_model_text_locked(err, err_len);
            return 409;
        }
        // Presets can be recalled at the front panel without the guard: they must fit the limits
        // in force now. OVP/OCP have the same caps as PUT /api/protection.
        const rdc::Limits &l = s.guard.limits();
        char a[16], b[16];
        if (!(*v >= 0) || *v > l.v_max) {
            rdc::format_number(*v, a, sizeof(a));
            rdc::format_number(l.v_max, b, sizeof(b));
            snprintf(err, err_len, "%s V is above the limit of %s V.", a, b);
            return 422;
        }
        if (!(*i >= 0) || *i > l.i_max) {
            rdc::format_number(*i, a, sizeof(a));
            rdc::format_number(l.i_max, b, sizeof(b));
            snprintf(err, err_len, "%s A is above the limit of %s A.", a, b);
            return 422;
        }
        const float ovp_cap = s.model->v_max * kOvpCeilingFactor;
        const float ocp_cap = s.model->i_max * kOcpCeilingFactor;
        if (!(*ovp >= 0) || *ovp > ovp_cap + 1e-4f) {
            rdc::format_number(*ovp, a, sizeof(a));
            rdc::format_number(ovp_cap, b, sizeof(b));
            snprintf(err, err_len, "OVP %s V is above the supply's maximum of %s V.", a, b);
            return 422;
        }
        if (!(*ocp >= 0) || *ocp > ocp_cap + 1e-5f) {
            rdc::format_number(*ocp, a, sizeof(a));
            rdc::format_number(ocp_cap, b, sizeof(b));
            snprintf(err, err_len, "OCP %s A is above the supply's maximum of %s A.", a, b);
            return 422;
        }
        const std::optional<uint16_t> rv = rdc::encode_voltage(*s.model, *v);
        if (!rv) {
            return encode_failed_locked("The voltage", *v, "V", false, err, err_len);
        }
        const std::optional<uint16_t> ri = rdc::encode_current(*s.model, *i, s.state.current_range);
        if (!ri) {
            return encode_failed_locked("The current", *i, "A", true, err, err_len);
        }
        const std::optional<uint16_t> rovp = rdc::encode_voltage(*s.model, *ovp);
        if (!rovp) {
            return encode_failed_locked("OVP", *ovp, "V", false, err, err_len);
        }
        const std::optional<uint16_t> rocp = rdc::encode_current(*s.model, *ocp, s.state.current_range);
        if (!rocp) {
            return encode_failed_locked("OCP", *ocp, "A", true, err, err_len);
        }
        const uint16_t regs[4] = {*rv, *ri, *rovp, *rocp};
        status = queue_locked(static_cast<uint16_t>(rdc::reg::kPresetsFirst + 4 * n), regs, 4, err, err_len);
        if (status == 200) {
            s.presets_unconfirmed |= static_cast<uint16_t>(1u << n);
            s.sched.refresh_all(); // read the presets back soon
            if (has_name) {
                snprintf(s.preset_names[n], kPresetNameLen, "%s", name_buf);
            }
        }
    }
    if (status == 200 && has_name) {
        char key[12];
        preset_key(n, key, sizeof(key));
        store_set_str(kNsPsu, key, name_buf); // NVS write outside the lock (flash is slow)
    }
    return status;
}

int psu_service_preset_recall(psu_source_t src, int n, char *err, size_t err_len) {
    (void)src;
    if (n < 1 || n > 9) {
        snprintf(err, err_len, "Presets are numbered 1 to 9.");
        return 404;
    }
    if (g_svc == nullptr) {
        snprintf(err, err_len, "The supply service is not running.");
        return 409;
    }
    Lock lock;
    Service &s = *g_svc;
    if (s.model == nullptr) {
        no_model_text_locked(err, err_len);
        return 409;
    }
    if (!require_link_ok_locked(err, err_len)) {
        return 409;
    }
    const std::optional<rdc::PresetValue> &p = s.state.presets[n];
    if (!p || !s.state.settings) {
        snprintf(err, err_len, "The presets are not read yet. Try again in a moment.");
        return 409;
    }
    if ((s.presets_unconfirmed & (1u << n)) != 0) {
        // The check below must see the values the supply will recall, not the old cached ones.
        snprintf(err, err_len, "Preset M%d was just changed. It can be recalled once the supply has confirmed it, "
                               "usually within a few seconds.", n);
        return 409;
    }
    // A recall sets V and I (and OVP/OCP). With "Take Out" on, it also switches the output on:
    // the guard checks that too.
    Setpoints req;
    req.v_set = p->v;
    req.i_set = p->i;
    if (s.state.settings->take_out != 0) {
        req.on = true;
    }
    const rdc::Decision d = s.guard.check(rdc::Source::manual, req, current_locked());
    if (!d.ok()) {
        snprintf(err, err_len, "%s", d.text());
        add_event_locked(rdc::EventLevel::warning, "setpoint_refused", err);
        return d.http();
    }
    const uint16_t value = static_cast<uint16_t>(n);
    const int status = queue_locked(rdc::reg::kPreset, &value, 1, err, err_len);
    if (status == 200) {
        s.pending.accept(d.setpoints); // later checks see the recalled V and I
        s.sched.refresh_all();         // M0 (OVP/OCP in force) changes too
    }
    return status;
}

int psu_service_clock_sync(psu_source_t src, char *err, size_t err_len) {
    (void)src;
    if (g_svc == nullptr) {
        snprintf(err, err_len, "The supply service is not running.");
        return 409;
    }
    Lock lock;
    if (!time_is_valid()) {
        snprintf(err, err_len, "The controller's clock is not set yet (no internet time and no browser time).");
        return 409;
    }
    if (!g_svc->zone_known) {
        snprintf(err, err_len, "The controller does not know its time zone yet. Choose it under Settings, Supply.");
        return 409;
    }
    if (g_svc->model == nullptr) {
        no_model_text_locked(err, err_len);
        return 409;
    }
    // A supply that is not answering cannot take it: refused now (a remote client gets its
    // link error), not accepted and given up later.
    if (g_svc->sched.link(now_ms()) != LinkState::ok) {
        snprintf(err, err_len, "The supply is not answering right now; try again when the link is back.");
        return 409;
    }
    const std::array<uint16_t, 6> regs =
        rdc::clock_registers(rdc::tz_local_time(g_svc->zone, time_unix_ms() / 1000));
    const int status = queue_locked(rdc::reg::kYear, regs.data(), regs.size(), err, err_len);
    if (status == 200) {
        g_svc->sched.refresh(GroupId::clock);
    }
    return status;
}

// Reads "zone", "tz" and "auto" of PUT /api/supply/clock and of a backup. Nothing is changed.
struct ClockPatch {
    bool has_zone = false, has_auto = false, on = true;
    char name[kZoneNameLen] = "";
    char tz[rdc::kTzTextSize] = "";
    rdc::TzRule rule;
};
static bool read_clock_patch(const cJSON *o, ClockPatch &p, char *err, size_t err_len) {
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(o, "zone");
    const cJSON *tz = cJSON_GetObjectItemCaseSensitive(o, "tz");
    const cJSON *on = cJSON_GetObjectItemCaseSensitive(o, "auto");
    // null (a backup taken without a zone): as if missing
    if ((name != nullptr && !cJSON_IsNull(name)) || (tz != nullptr && !cJSON_IsNull(tz))) {
        bool plain = cJSON_IsString(name) && name->valuestring[0] != '\0' && strlen(name->valuestring) < kZoneNameLen;
        for (const char *c = plain ? name->valuestring : ""; *c != '\0'; c++) {
            plain = plain && ((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') ||
                              strchr("/_+-", *c) != nullptr);
        }
        if (!plain) {
            snprintf(err, err_len, "\"zone\" must be the name of a time zone, like Europe/Vienna.");
            return false;
        }
        if (!cJSON_IsString(tz) || !rdc::tz_parse(tz->valuestring, &p.rule)) {
            snprintf(err, err_len, "\"tz\" must be the zone's rule, like STD-1DST,M3.5.0,M10.5.0/3.");
            return false;
        }
        snprintf(p.name, sizeof(p.name), "%s", name->valuestring);
        snprintf(p.tz, sizeof(p.tz), "%s", tz->valuestring);
        p.has_zone = true;
    }
    if (on != nullptr) {
        if (!cJSON_IsBool(on)) {
            snprintf(err, err_len, "\"auto\" must be true or false.");
            return false;
        }
        p.has_auto = true;
        p.on = cJSON_IsTrue(on) != 0;
    }
    return true;
}
static bool apply_clock_patch(const ClockPatch &p) {
    bool changed = false;
    {
        Lock lock;
        Service &s = *g_svc;
        if (p.has_zone) {
            changed = !s.zone_known || strcmp(s.zone_name, p.name) != 0;
            s.zone = p.rule;
            s.zone_known = true;
            snprintf(s.zone_name, sizeof(s.zone_name), "%s", p.name);
            snprintf(s.zone_tz, sizeof(s.zone_tz), "%s", p.tz);
        }
        if (p.has_auto) {
            s.clock_auto = p.on;
        }
        s.clock_keeper.reset();
        if (changed) {
            char text[100];
            snprintf(text, sizeof(text), "The controller's time zone is now %s.", p.name);
            add_event_locked(rdc::EventLevel::info, "time_zone", text);
        }
    }
    // NVS outside the lock. The rule first: a name without its rule would show a zone that is not used.
    bool ok = true;
    if (p.has_zone) {
        ok = store_set_str(kNsPsu, "tz", p.tz) && store_set_str(kNsPsu, "tz_name", p.name);
    }
    if (p.has_auto) {
        ok = store_set_u8(kNsPsu, "clock_auto", p.on ? 1 : 0) && ok;
    }
    return ok;
}

int psu_service_clock_put(psu_source_t src, const char *body, char *err, size_t err_len) {
    (void)src;
    cJSON *o = parse_object(body, err, err_len);
    if (o == nullptr) {
        return 400;
    }
    ClockPatch p;
    const bool ok = read_clock_patch(o, p, err, err_len);
    cJSON_Delete(o);
    if (!ok) {
        return 422;
    }
    if (g_svc == nullptr) {
        snprintf(err, err_len, "The supply service is not running.");
        return 409;
    }
    if (!apply_clock_patch(p)) {
        snprintf(err, err_len, "The setting works now but could not be saved; it is lost at the next restart.");
        return 500;
    }
    return 200;
}

int psu_service_limits_put(psu_source_t src, const char *body, char *err, size_t err_len) {
    (void)src;
    cJSON *o = parse_object(body, err, err_len);
    if (o == nullptr) {
        return 400;
    }
    std::optional<float> v, i, p;
    const bool ok = opt_number(o, "v_max", v, err, err_len) && opt_number(o, "i_max", i, err, err_len) &&
                    opt_number(o, "p_max", p, err, err_len);
    // An explicit null removes the owner's own limit: the supply's rating applies again
    // (docs/spec/api.md). A missing key leaves the limit as it is.
    auto is_null = [o](const char *key) { return cJSON_IsNull(cJSON_GetObjectItemCaseSensitive(o, key)) != 0; };
    const bool clear_v = is_null("v_max"), clear_i = is_null("i_max"), clear_p = is_null("p_max");
    std::optional<rdc::InputConfig> input;
    const bool input_ok = ok && read_input(cJSON_GetObjectItemCaseSensitive(o, "input"), input, err, err_len);
    cJSON_Delete(o);
    if (!input_ok) {
        return 422;
    }
    const bool any_limit = v || i || p || clear_v || clear_i || clear_p;
    if (!any_limit && !input) {
        snprintf(err, err_len,
                 "Send at least one of v_max, i_max and p_max (a number, or null to remove that limit), or input.");
        return 422;
    }
    if (g_svc == nullptr) {
        snprintf(err, err_len, "The supply service is not running.");
        return 409;
    }
    if (!any_limit) {
        return apply_input_config(*input, err, err_len);
    }
    rdc::UserLimits saved;
    {
        Lock lock;
        Service &s = *g_svc;
        const rdc::Limits before = s.guard.limits();
        const rdc::Decision d = s.guard.set_limits(v, i, p, current_locked());
        if (!d.ok()) {
            snprintf(err, err_len, "%s", d.text()); // refused: the charge goes on
            return d.http();
        }
        // Lower limits would lower the setpoints behind the charge engine's back: the session ends
        // first (its "off" goes out as a STOP write), then the lowered setpoints are queued.
        abort_charge_for_limits_locked(rdc::limits_lowered(before, s.guard.limits()) || d.setpoints.v_set ||
                                       d.setpoints.i_set);
        if (clear_v || clear_i || clear_p) {
            // Removing a limit only raises the limit in force, so no setpoint has to be lowered.
            rdc::UserLimits u = s.guard.user_limits();
            if (clear_v) u.v_max.reset();
            if (clear_i) u.i_max.reset();
            if (clear_p) u.p_max.reset();
            s.guard.restore_user_limits(u);
        }
        saved = s.guard.user_limits();
        const rdc::Limits &l = s.guard.limits();
        char a[16], b[16], c[16], text[160];
        rdc::format_number(l.v_max, a, sizeof(a));
        rdc::format_number(l.i_max, b, sizeof(b));
        rdc::format_number(l.p_max, c, sizeof(c));
        snprintf(text, sizeof(text), "Limits changed: %s V, %s A, %s W.", a, b, c);
        add_event_locked(rdc::EventLevel::info, "limits_changed", text);
        if (d.setpoints.v_set || d.setpoints.i_set) {
            char qerr[160];
            if (queue_setpoints_locked(d.setpoints, qerr, sizeof(qerr)) == 200) {
                add_event_locked(rdc::EventLevel::warning, "setpoint_lowered",
                                 "Setpoints above the new limits were lowered.");
            }
        }
        s.check_limits = true; // and check again on the next read (retries a lowering that failed)
        s.state_seq++;
    }
    save_user_limits(saved); // NVS outside the lock
    return input ? apply_input_config(*input, err, err_len) : 200;
}

int psu_service_sim(psu_source_t src, const char *body, char *err, size_t err_len) {
    (void)src;
    cJSON *o = parse_object(body, err, err_len);
    if (o == nullptr) {
        return 400;
    }
    const cJSON *en = cJSON_GetObjectItemCaseSensitive(o, "enabled");
    const cJSON *model = cJSON_GetObjectItemCaseSensitive(o, "model");
    const cJSON *ohms = cJSON_GetObjectItemCaseSensitive(o, "load_ohms");
    const cJSON *load_kind = cJSON_GetObjectItemCaseSensitive(o, "load");
    const cJSON *batt = cJSON_GetObjectItemCaseSensitive(o, "battery");
    if (!cJSON_IsBool(en)) {
        cJSON_Delete(o);
        snprintf(err, err_len, "Say whether the simulator is to be on or off (true or false).");
        return 400;
    }
    const bool enabled = cJSON_IsTrue(en) != 0;
    char model_name[12];
    float load = kDefaultSimOhms;
    uint8_t load_type = kLoadResistor;
    SimBattery sb;
    if (g_svc != nullptr) {
        Lock lock;
        snprintf(model_name, sizeof(model_name), "%s", g_svc->want_model);
        load = g_svc->want_ohms;
        load_type = g_svc->want_load;
        sb = g_svc->want_batt;
    } else {
        snprintf(model_name, sizeof(model_name), "%s", kDefaultSimModel);
    }
    // "load": "resistor" (load_ohms) or "battery" (core/battery_model, api.md "The simulator with a
    // battery"). A missing "load" keeps the current choice.
    if (load_kind != nullptr && !cJSON_IsNull(load_kind)) {
        if (cJSON_IsString(load_kind) && strcmp(load_kind->valuestring, "resistor") == 0) {
            load_type = kLoadResistor;
        } else if (cJSON_IsString(load_kind) && strcmp(load_kind->valuestring, "battery") == 0) {
            load_type = kLoadBattery;
        } else {
            cJSON_Delete(o);
            snprintf(err, err_len, "The simulated load must be a resistor or a battery.");
            return 422;
        }
    }
    if (batt != nullptr && !cJSON_IsNull(batt)) {
        if (!cJSON_IsObject(batt)) {
            cJSON_Delete(o);
            snprintf(err, err_len, "The simulated battery needs its charge profile, number of cells, capacity, state of charge and whether the probe is on it.");
            return 422;
        }
        const cJSON *pid = cJSON_GetObjectItemCaseSensitive(batt, "profile_id");
        const cJSON *cells = cJSON_GetObjectItemCaseSensitive(batt, "cells");
        const cJSON *cap = cJSON_GetObjectItemCaseSensitive(batt, "capacity_ah");
        const cJSON *soc = cJSON_GetObjectItemCaseSensitive(batt, "soc");
        const cJSON *probe = cJSON_GetObjectItemCaseSensitive(batt, "temp_probe");
        rdc::Profile p;
        const char *bad = nullptr;
        if (!cJSON_IsString(pid) || !rdc::find_builtin_profile(pid->valuestring, p)) {
            bad = "The simulated battery's charge profile must be one of the built-in profiles.";
        } else if (!cJSON_IsNumber(cells) || cells->valuedouble != std::floor(cells->valuedouble) ||
                   cells->valuedouble < 1 || cells->valuedouble > 64) {
            bad = "The simulated battery's number of cells in series must be a whole number from 1 to 64.";
        } else if (!cJSON_IsNumber(cap) || !(cap->valuedouble > 0) || cap->valuedouble > 10000) {
            bad = "The simulated battery's capacity must be above 0 and at most 10000 Ah.";
        } else if (!cJSON_IsNumber(soc) || !(soc->valuedouble >= 0) || soc->valuedouble > 1) {
            bad = "The simulated battery's state of charge must be from 0 (empty) to 1 (full).";
        } else if (probe != nullptr && !cJSON_IsNull(probe) && !cJSON_IsBool(probe)) {
            bad = "Whether the temperature probe is on the simulated battery must be yes or no (true or false).";
        }
        if (bad != nullptr) {
            cJSON_Delete(o);
            snprintf(err, err_len, "%s", bad);
            return 422;
        }
        snprintf(sb.profile_id, sizeof(sb.profile_id), "%s", pid->valuestring);
        sb.cells = static_cast<uint16_t>(cells->valuedouble);
        sb.capacity_ah = static_cast<float>(cap->valuedouble);
        sb.soc = static_cast<float>(soc->valuedouble);
        sb.probe = cJSON_IsTrue(probe) != 0;
    }
    if (model != nullptr && !cJSON_IsNull(model)) {
        const rdc::Model *m = cJSON_IsString(model) ? rdc::model_by_name(model->valuestring) : nullptr;
        if (m == nullptr) {
            cJSON_Delete(o);
            snprintf(err, err_len, "The simulated model is not known. Known models: RD6006, RD6006P, RD6012, RD6012P, RD6018, RD6018P, RD6024, RD6030.");
            return 422;
        }
        snprintf(model_name, sizeof(model_name), "%s", m->name);
    }
    if (ohms != nullptr && !cJSON_IsNull(ohms)) {
        if (!cJSON_IsNumber(ohms) || !(ohms->valuedouble >= 0.01) || ohms->valuedouble > 1e6) {
            cJSON_Delete(o);
            snprintf(err, err_len, "The simulated resistor must be from 0.01 to 1000000 ohms.");
            return 422;
        }
        load = static_cast<float>(ohms->valuedouble);
    }
    cJSON_Delete(o);
    if (g_svc == nullptr) {
        snprintf(err, err_len, "The supply service is not running.");
        return 409;
    }
    {
        Lock lock;
        Service &s = *g_svc;
        // Leaving a real supply with its output on (or with writes still on their way, or with
        // its output state unknown while it answers) would leave it unsupervised.
        if (enabled && !sim_enable_allowed_locked(err, err_len)) {
            return 409;
        }
        if (s.guard.owner() != rdc::Source::manual || (s.chg != nullptr && s.chg->session.owns_output()) ||
            run_owns_locked()) {
            // A new transport would leave the session without its supply.
            snprintf(err, err_len, "%s owns the output. Stop it before switching the supply.",
                     run_owns_locked() || s.guard.owner() == rdc::Source::sequence ? "A program or constant power"
                                                                                   : "A charge");
            return 409;
        }
        s.want_sim = enabled;
        snprintf(s.want_model, sizeof(s.want_model), "%s", model_name);
        s.want_ohms = load;
        s.want_load = load_type;
        s.want_batt = sb;
        s.switch_pending = true;
        char text[200];
        if (enabled && load_type == kLoadBattery) {
            char c[16], q[16];
            rdc::format_number(sb.capacity_ah, c, sizeof(c));
            rdc::format_number(sb.soc * 100.0f, q, sizeof(q));
            snprintf(text, sizeof(text),
                     "Simulated %s with a battery on: %u cells, %s, %s Ah, %s %% charged. The real line gets only STOP.",
                     model_name, static_cast<unsigned>(sb.cells), sb.profile_id, c, q);
        } else if (enabled) {
            char r[16];
            rdc::format_number(load, r, sizeof(r));
            snprintf(text, sizeof(text), "Simulated %s with a %s ohm load on. The real line gets only STOP.",
                     model_name, r);
        } else {
            snprintf(text, sizeof(text), "Simulator off: talking to the real supply again.");
        }
        add_event_locked(rdc::EventLevel::info, enabled ? "sim_on" : "sim_off", text);
    }
    wake_task();
    store_set_u8(kNsPsu, "sim", enabled ? 1 : 0);
    store_set_str(kNsPsu, "sim_model", model_name);
    store_set_u32(kNsPsu, "sim_mohm", static_cast<uint32_t>(std::lround(static_cast<double>(load) * 1000.0)));
    store_set_u8(kNsPsu, "sim_load", load_type);
    SimBatteryBlob blob;
    snprintf(blob.profile_id, sizeof(blob.profile_id), "%s", sb.profile_id);
    blob.cells = sb.cells;
    blob.capacity_ah = sb.capacity_ah;
    blob.soc = sb.soc;
    blob.probe = sb.probe ? 1 : 0;
    store_set_blob(kNsPsu, "sim_batt", &blob, sizeof(blob));
    return 200;
}

int psu_service_config_json(char *buf, size_t len) {
    ext_ptr<Snap> sp = take_snap();
    const Snap &s = *sp;
    cJSON *o = cJSON_CreateObject();
    // The user's limits (null = the hardware's), at the precision they are stored with (µV, µA,
    // mW): display rounding could round a limit UP and loosen it when the backup is restored.
    cJSON *l = cJSON_AddObjectToObject(o, "limits");
    add_num(l, "v_max", s.user.v_max, 6);
    add_num(l, "i_max", s.user.i_max, 6);
    add_num(l, "p_max", s.user.p_max, 3);
    input_members(cJSON_AddObjectToObject(o, "input"), s.input_cfg);
    cJSON *sim = cJSON_AddObjectToObject(o, "sim");
    {
        bool want_sim = s.sim;
        char model[12];
        float ohms = s.sim_ohms;
        uint8_t load_type = kLoadResistor;
        SimBattery sb;
        snprintf(model, sizeof(model), "%s", s.sim_model);
        if (g_svc != nullptr) {
            Lock lock;
            want_sim = g_svc->want_sim;
            snprintf(model, sizeof(model), "%s", g_svc->want_model);
            ohms = g_svc->want_ohms;
            load_type = g_svc->want_load;
            sb = g_svc->want_batt;
        }
        cJSON_AddBoolToObject(sim, "enabled", want_sim);
        cJSON_AddStringToObject(sim, "model", model);
        cJSON_AddNumberToObject(sim, "load_ohms", round_to(ohms, 3));
        cJSON_AddStringToObject(sim, "load", load_type == kLoadBattery ? "battery" : "resistor");
        cJSON *b = cJSON_AddObjectToObject(sim, "battery");
        cJSON_AddStringToObject(b, "profile_id", sb.profile_id);
        cJSON_AddNumberToObject(b, "cells", sb.cells);
        cJSON_AddNumberToObject(b, "capacity_ah", round_to(sb.capacity_ah, 4));
        cJSON_AddNumberToObject(b, "soc", round_to(sb.soc, 3));
        cJSON_AddBoolToObject(b, "temp_probe", sb.probe);
    }
    cJSON_AddNumberToObject(o, "baud", g_svc != nullptr ? g_svc->baud : kDefaultBaud);
    cJSON *ck = cJSON_AddObjectToObject(o, "clock");
    cJSON_AddBoolToObject(ck, "auto", s.clock_auto);
    clock_zone_members(ck, s.zone_name, s.zone_tz);
    cJSON *names = cJSON_AddObjectToObject(o, "preset_names");
    for (int n = 1; n <= 9; n++) {
        if (s.names[n][0] != '\0') {
            char key[4];
            snprintf(key, sizeof(key), "%d", n);
            cJSON_AddStringToObject(names, key, s.names[n]);
        }
    }
    return print_into(o, buf, len);
}

int psu_service_config_apply(const char *json, char *err, size_t err_len) {
    cJSON *o = parse_object(json, err, err_len);
    if (o == nullptr) {
        return 400;
    }
    if (g_svc == nullptr) {
        cJSON_Delete(o);
        snprintf(err, err_len, "The supply service is not running.");
        return 409;
    }
    // The whole transition is checked first, before anything changes or any transport reset is
    // scheduled: a restore that turns the simulator on must pass the same check as /api/sim.
    {
        const cJSON *sim_in = cJSON_GetObjectItemCaseSensitive(o, "sim");
        const cJSON *en = sim_in != nullptr ? cJSON_GetObjectItemCaseSensitive(sim_in, "enabled") : nullptr;
        const cJSON *baud_in = cJSON_GetObjectItemCaseSensitive(o, "baud");
        if (cJSON_IsNumber(baud_in)) {
            // A new baud rate re-opens the UART: a running charge (or one waiting to resume) would
            // lose its supply. Refused like the simulator switch.
            Lock lock;
            const bool chg = g_svc->chg != nullptr && g_svc->chg->session.owns_output();
            if ((chg || run_owns_locked()) && static_cast<uint32_t>(baud_in->valuedouble) != g_svc->baud) {
                cJSON_Delete(o);
                snprintf(err, err_len, "%s owns the output. Stop it before changing the baud rate.",
                         chg ? "A charge" : "A program or constant power");
                return 409;
            }
        }
        if (cJSON_IsTrue(en)) {
            Lock lock;
            if (!sim_enable_allowed_locked(err, err_len)) {
                cJSON_Delete(o);
                return 409;
            }
        }
    }
    std::optional<rdc::InputConfig> input; // absent in a backup of a version before 0.1.6
    if (!read_input(cJSON_GetObjectItemCaseSensitive(o, "input"), input, err, err_len)) {
        cJSON_Delete(o);
        return 422;
    }
    ClockPatch clock; // absent in a backup of a version before 0.1.5: keeps the settings here
    const cJSON *clock_in = cJSON_GetObjectItemCaseSensitive(o, "clock");
    if (cJSON_IsObject(clock_in) && !read_clock_patch(clock_in, clock, err, err_len)) {
        cJSON_Delete(o);
        return 422;
    }
    int status = 200;
    // Limits: through the guard when the model is known, else stored as they are (the guard
    // takes min(user, hardware) once the model is known).
    const cJSON *l = cJSON_GetObjectItemCaseSensitive(o, "limits");
    if (cJSON_IsObject(l)) {
        rdc::UserLimits u;
        if (!opt_number(l, "v_max", u.v_max, err, err_len) || !opt_number(l, "i_max", u.i_max, err, err_len) ||
            !opt_number(l, "p_max", u.p_max, err, err_len)) {
            cJSON_Delete(o);
            return 422;
        }
        // As in PUT /api/limits: an explicit null removes that limit, a missing key keeps it.
        auto is_null = [l](const char *key) { return cJSON_IsNull(cJSON_GetObjectItemCaseSensitive(l, key)) != 0; };
        const bool clear_v = is_null("v_max"), clear_i = is_null("i_max"), clear_p = is_null("p_max");
        rdc::UserLimits saved;
        {
            Lock lock;
            Service &s = *g_svc;
            if (s.guard.hardware_known()) {
                const rdc::Limits before = s.guard.limits();
                const rdc::Decision d = s.guard.set_limits(u.v_max, u.i_max, u.p_max, current_locked());
                if (!d.ok()) {
                    snprintf(err, err_len, "%s", d.text());
                    cJSON_Delete(o);
                    return d.http();
                }
                // As PUT /api/limits: a charge ends only when a limit in force is lowered.
                abort_charge_for_limits_locked(rdc::limits_lowered(before, s.guard.limits()) || d.setpoints.v_set ||
                                               d.setpoints.i_set);
                if (d.setpoints.v_set || d.setpoints.i_set) {
                    char qerr[160];
                    queue_setpoints_locked(d.setpoints, qerr, sizeof(qerr));
                }
                if (clear_v || clear_i || clear_p) {
                    rdc::UserLimits cur = s.guard.user_limits(); // removing only raises the limits
                    if (clear_v) cur.v_max.reset();
                    if (clear_i) cur.i_max.reset();
                    if (clear_p) cur.p_max.reset();
                    s.guard.restore_user_limits(cur);
                }
                s.check_limits = true; // check again on the next read
            } else {
                rdc::UserLimits cur = s.guard.user_limits();
                // No model yet (a charge can only be waiting to resume): a lowered user limit ends it.
                auto lower = [](const std::optional<float> &before, const std::optional<float> &after) {
                    return after && (!before || *after < *before);
                };
                abort_charge_for_limits_locked(lower(cur.v_max, u.v_max) || lower(cur.i_max, u.i_max) ||
                                               lower(cur.p_max, u.p_max));
                if (u.v_max || clear_v) cur.v_max = u.v_max;
                if (u.i_max || clear_i) cur.i_max = u.i_max;
                if (u.p_max || clear_p) cur.p_max = u.p_max;
                s.guard.restore_user_limits(cur);
            }
            saved = s.guard.user_limits();
            add_event_locked(rdc::EventLevel::info, "limits_changed", "Limits restored from a configuration backup.");
            s.state_seq++;
        }
        save_user_limits(saved);
    }
    if (input) {
        const int st = apply_input_config(*input, err, err_len);
        if (st != 200) {
            status = st;
        }
    }
    if (clock.has_zone || clock.has_auto) {
        apply_clock_patch(clock);
    }
    const cJSON *names = cJSON_GetObjectItemCaseSensitive(o, "preset_names");
    if (cJSON_IsObject(names)) {
        for (int n = 1; n <= 9; n++) {
            char key[4];
            snprintf(key, sizeof(key), "%d", n);
            const cJSON *nm = cJSON_GetObjectItemCaseSensitive(names, key);
            char value[kPresetNameLen] = "";
            if (cJSON_IsString(nm) && strlen(nm->valuestring) < kPresetNameLen) {
                snprintf(value, sizeof(value), "%s", nm->valuestring);
            }
            {
                Lock lock;
                snprintf(g_svc->preset_names[n], kPresetNameLen, "%s", value);
            }
            char nkey[12];
            preset_key(n, nkey, sizeof(nkey));
            if (value[0] != '\0') {
                store_set_str(kNsPsu, nkey, value);
            } else {
                store_erase(kNsPsu, nkey);
            }
        }
    }
    const cJSON *baud = cJSON_GetObjectItemCaseSensitive(o, "baud");
    if (cJSON_IsNumber(baud)) {
        const uint32_t b = static_cast<uint32_t>(baud->valuedouble);
        if (b >= 1200 && b <= 921600) {
            bool changed = false;
            {
                Lock lock;
                if (g_svc->baud != b) { // reset the transport only for a real change
                    // Checked again where it applies: a charge may have started since the check above.
                    const bool chg = g_svc->chg != nullptr && g_svc->chg->session.owns_output();
                    if (chg || run_owns_locked()) {
                        cJSON_Delete(o);
                        snprintf(err, err_len, "%s owns the output. Stop it before changing the baud rate.",
                                 chg ? "A charge" : "A program or constant power");
                        return 409;
                    }
                    g_svc->baud = b;
                    g_svc->switch_pending = true; // re-open the UART at the new rate
                    changed = true;
                    wake_task();
                }
            }
            if (changed) {
                store_set_u32(kNsPsu, "baud", b); // NVS outside the lock
            }
        }
    }
    const cJSON *sim = cJSON_GetObjectItemCaseSensitive(o, "sim");
    if (cJSON_IsObject(sim)) {
        char *text = cJSON_PrintUnformatted(sim);
        if (text != nullptr) {
            const int st = psu_service_sim(PSU_SRC_WEB, text, err, err_len);
            if (st != 200) {
                status = st; // an earlier failure is kept
            }
            cJSON_free(text);
        }
    }
    cJSON_Delete(o);
    return status;
}

bool psu_service_owns_output_engine(char *why, size_t why_len) {
    if (why != nullptr && why_len > 0) {
        why[0] = '\0';
    }
    if (g_svc == nullptr) {
        return false;
    }
    Lock lock;
    const rdc::Source owner = g_svc->guard.owner();
    if (owner == rdc::Source::charger || owner == rdc::Source::sequence || run_owns_locked()) {
        if (why != nullptr) {
            snprintf(why, why_len, "%s is running. Stop it first.",
                     owner == rdc::Source::charger ? "A charge" : "A program or constant power");
        }
        return true;
    }
    return false;
}

// For the blocking OTA upload (network STOP cannot be served while it runs): could the output be
// on, or come on soon? Cautious: also an unconfirmed "on" (pending, queued or on the wire), an
// unknown output state, and Local mode (the cache may be stale). Not refused where network STOP
// could not help anyway: no supply found, a lost link, or the simulator (STOP also goes out on
// the UART there).
bool psu_service_output_on(void) {
    if (g_svc == nullptr) {
        return false;
    }
    Lock lock;
    const Service &s = *g_svc;
    if (s.sim_on) {
        return false;
    }
    const LinkState link = s.sched.link(now_ms());
    if (link == LinkState::none || link == LinkState::lost) {
        return false;
    }
    if (link == LinkState::local) {
        return true;
    }
    const Setpoints eff = current_locked();
    return !eff.on || *eff.on || !s.pending.empty() || s.sched.pending_writes() > 0 || s.sched.write_in_flight();
}

int psu_service_clock_set(psu_source_t src, int year, int month, int day, int hour, int minute, int second,
                          char *err, size_t err_len) {
    (void)src;
    static const int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    if (year < 2000 || year > 2099 || month < 1 || month > 12 || day < 1 ||
        day > kDays[month - 1] + ((month == 2 && leap) ? 1 : 0) || hour < 0 || hour > 23 || minute < 0 ||
        minute > 59 || second < 0 || second > 59) {
        snprintf(err, err_len, "That date or time does not exist (years 2000 to 2099).");
        return 422;
    }
    if (g_svc == nullptr) {
        snprintf(err, err_len, "The supply service is not running.");
        return 409;
    }
    rdc::ClockValue c;
    c.year = static_cast<uint16_t>(year);
    c.month = static_cast<uint16_t>(month);
    c.day = static_cast<uint16_t>(day);
    c.hour = static_cast<uint16_t>(hour);
    c.minute = static_cast<uint16_t>(minute);
    c.second = static_cast<uint16_t>(second);
    const std::array<uint16_t, 6> regs = rdc::clock_registers(c);
    Lock lock;
    if (g_svc->model == nullptr) {
        no_model_text_locked(err, err_len);
        return 409;
    }
    // A supply that is not answering cannot take it: refused now (a remote client gets its
    // link error), not accepted and given up later.
    if (g_svc->sched.link(now_ms()) != LinkState::ok) {
        snprintf(err, err_len, "The supply is not answering right now; try again when the link is back.");
        return 409;
    }
    const int status = queue_locked(rdc::reg::kYear, regs.data(), regs.size(), err, err_len);
    if (status == 200) {
        g_svc->sched.refresh_all();
    }
    return status;
}

void psu_service_remote_name(const char *name, uint32_t tag) {
    Lock lock; // source_phrase() and queue_locked() read them under the same mutex
    snprintf(g_remote_name, sizeof(g_remote_name), "%s", name != nullptr ? name : "an instrument interface");
    g_writer_tag = tag;
    g_writer_task = xTaskGetCurrentTaskHandle();
}

void psu_service_bench_name(const char *name) {
    Lock lock; // source_phrase() reads them under the same mutex
    const TaskHandle_t me = xTaskGetCurrentTaskHandle();
    BenchName *slot = nullptr;
    for (BenchName &b : g_bench_names) {
        if (b.task == me || (slot == nullptr && b.task == nullptr)) {
            slot = &b;
        }
    }
    if (slot == nullptr) {
        return; // more tasks than expected: the events say "Benchlink"
    }
    slot->task = name != nullptr ? me : nullptr;
    snprintf(slot->name, sizeof(slot->name), "%s", name != nullptr ? name : "");
}

void psu_service_stop_named(psu_source_t src, const char *name) {
    // Lock-free, like psu_service_stop(): the name goes into the next slot before the flag is set.
    static std::atomic<uint8_t> next{0}; // a slot of its own for each of two STOPs at the same moment
    const uint8_t slot = static_cast<uint8_t>(next.fetch_add(1) & 3);
    snprintf(g_stop_names[slot], sizeof(g_stop_names[slot]), "%s", name != nullptr ? name : "an instrument interface");
    g_stop_name_slot.store(slot);
    psu_service_stop(src);
}

uint32_t psu_service_write_failures_for(uint32_t tag) {
    if (tag == 0) {
        return 0;
    }
    Lock lock;
    for (const TagFailures &f : g_tag_failures) {
        if (f.tag == tag) {
            return f.count;
        }
    }
    return 0;
}

void psu_service_register_copy(psu_reg_copy_t *out) {
    memset(out->regs, 0, sizeof(out->regs));
    for (int64_t &t : out->read_ms) {
        t = -1;
    }
    out->link_ok = false;
    out->presets_unconfirmed = 0;
    if (g_svc == nullptr) {
        return;
    }
    static_assert(PSU_COPY_GROUPS == rdc::kGroupCount, "one time per register group");
    Lock lock;
    const Service &s = *g_svc;
    memcpy(out->regs, s.raw, sizeof(out->regs));
    for (size_t g = 0; g < PSU_COPY_GROUPS; g++) {
        out->read_ms[g] = s.group_read_ms[g];
    }
    out->link_ok = s.sched.link(now_ms()) == LinkState::ok;
    out->presets_unconfirmed = s.presets_unconfirmed;
}

void psu_service_limits_now(psu_limits_t *out) {
    memset(out, 0, sizeof(*out));
    if (g_svc == nullptr) {
        out->stop_latched = g_stop_req.load();
        return;
    }
    Lock lock;
    const Service &s = *g_svc;
    out->stop_latched = s.guard.stop_latched();
    if (s.model == nullptr || !s.guard.hardware_known()) {
        return;
    }
    out->known = true;
    out->v_max = s.guard.limits().v_max;
    out->i_max = s.guard.limits().i_max;
    out->p_max = s.guard.power_cap();
    out->ovp_max = s.model->v_max * kOvpCeilingFactor;
    out->ocp_max = s.model->i_max * kOcpCeilingFactor;
}

bool psu_service_writes_settled(void) {
    if (g_svc == nullptr) {
        return true;
    }
    Lock lock;
    return writes_settled_locked();
}

uint32_t psu_service_settled_mark(void) {
    if (g_svc == nullptr) {
        return 0;
    }
    Lock lock;
    return g_svc->settled_moments;
}

bool psu_service_settled_since(uint32_t mark) {
    if (g_svc == nullptr) {
        return true;
    }
    Lock lock;
    return g_svc->settled_moments != mark || writes_settled_locked();
}

// The presets (and the OVP and OCP in force, M0) were read after the last write that changed them.
// Other writes, such as a ramp's, do not matter here.
static bool presets_settled_locked() {
    const Service &s = *g_svc;
    return s.presets_unconfirmed == 0 && !preset_write_waiting_locked() &&
           (s.presets_write_end_ms < 0 ||
            s.group_read_ms[static_cast<size_t>(GroupId::presets)] >= s.presets_write_end_ms);
}

bool psu_service_presets_settled(void) {
    if (g_svc == nullptr) {
        return true;
    }
    Lock lock;
    return presets_settled_locked();
}

uint32_t psu_service_write_failures(void) {
    if (g_svc == nullptr) {
        return g_write_failures.load();
    }
    Lock lock;
    return g_write_failures.load() + g_svc->sched.dropped_writes();
}

psu_xread_t psu_service_ext_read_start(uint16_t start, uint16_t count, uint32_t *token) {
    if (g_svc == nullptr || count == 0 || count > rdc::modbus::kMaxReadCount) {
        return PSU_XREAD_LINK;
    }
    Lock lock;
    Service &s = *g_svc;
    const int64_t now = now_ms();
    const bool unclaimed = (s.xr_state == kXrDone || s.xr_state == kXrFailed) && now - s.xr_ended_ms < 1000;
    // The gap counts from the end of the previous forwarded transaction, so the psu task's own poll
    // and a STOP always get the bus in between; after a timeout (the supply did not answer) 5 s.
    const int64_t gap = s.xr_timed_out ? PSU_XREAD_TIMEOUT_GAP_MS : PSU_XREAD_MIN_GAP_MS;
    if (s.xr_state == kXrQueued || s.xr_state == kXrRunning || unclaimed ||
        (s.xr_ended_ms >= 0 && now - s.xr_ended_ms < gap)) {
        return PSU_XREAD_WAIT;
    }
    const psu_xread_t why = xread_refusal_locked(now);
    if (why != PSU_XREAD_QUEUED) {
        return why;
    }
    s.xr_state = kXrQueued;
    s.xr_start = start;
    s.xr_count = count;
    s.xr_exception = 0;
    s.xr_started_ms = now;
    s.xr_token++;
    if (s.xr_token == 0) {
        s.xr_token = 1;
    }
    *token = s.xr_token;
    wake_task();
    return PSU_XREAD_QUEUED;
}

int psu_service_ext_read_poll(uint32_t token, uint16_t *regs, size_t max, uint8_t *exception) {
    if (g_svc == nullptr) {
        *exception = 0x0B;
        return -1;
    }
    Lock lock;
    Service &s = *g_svc;
    if (token == 0 || token != s.xr_token) {
        *exception = 0x0B; // not this caller's read (never someone else's registers)
        return -1;
    }
    switch (s.xr_state) {
        case kXrDone:
            for (size_t k = 0; k < s.xr_count && k < max; k++) {
                regs[k] = s.xr_regs[k];
            }
            s.xr_state = kXrIdle;
            return 1;
        case kXrFailed:
            *exception = s.xr_exception;
            s.xr_state = kXrIdle;
            return -1;
        case kXrQueued:
        case kXrRunning:
            return 0;
        default:
            *exception = 0x0B; // nothing asked (or a mode switch dropped it)
            return -1;
    }
}

void psu_service_set_remote_clients(int n) {
    if (g_remote_clients.exchange(n) == n || g_svc == nullptr) {
        return;
    }
    Lock lock;
    g_svc->state_seq++; // the ws push sends the new state
}

static void set_connection_bits(std::atomic<uint8_t> &to, bool enabled, bool connected) {
    const uint8_t bits = static_cast<uint8_t>((enabled ? 1 : 0) | (connected ? 2 : 0));
    if (to.exchange(bits) == bits || g_svc == nullptr) {
        return;
    }
    Lock lock;
    g_svc->state_seq++; // the ws push sends the new state
}

void psu_service_set_mqtt(bool enabled, bool connected) {
    set_connection_bits(g_mqtt_bits, enabled, connected);
}

void psu_service_set_benchlink(bool enabled, bool connected) {
    set_connection_bits(g_bench_bits, enabled, connected);
}

void psu_service_event(psu_event_level_t level, const char *name, const char *text) {
    xSemaphoreTake(main_mtx(), portMAX_DELAY);
    add_event_locked(to_level(level), name, text);
    xSemaphoreGive(main_mtx());
    flush_event_log();
}

int psu_service_ws_snapshot(char *buf, size_t len) {
    ext_ptr<Snap> s = take_snap();
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "type", "snapshot");
    cJSON_AddItemToObject(o, "state", state_object(*s));
    cJSON *ch = cJSON_AddArrayToObject(o, "channels");
    for (const ChannelInfo &c : kChannels) {
        cJSON *x = cJSON_CreateObject();
        cJSON_AddStringToObject(x, "name", c.name);
        cJSON_AddStringToObject(x, "unit", c.unit);
        cJSON_AddStringToObject(x, "label", c.label);
        cJSON_AddItemToArray(ch, x);
    }
    rdc::Event *ev = static_cast<rdc::Event *>(mem_calloc_ext(kSnapshotEvents, sizeof(rdc::Event)));
    cJSON *events = cJSON_AddArrayToObject(o, "events");
    if (ev != nullptr) {
        xSemaphoreTake(main_mtx(), portMAX_DELAY);
        const size_t n = g_events.newest(ev, kSnapshotEvents);
        xSemaphoreGive(main_mtx());
        for (size_t k = 0; k < n; k++) {
            cJSON *e = cJSON_CreateObject();
            event_object(e, ev[k]);
            cJSON_AddItemToArray(events, e);
        }
        free(ev);
    }
    return print_into(o, buf, len);
}

int psu_service_ws_next(psu_ws_cursor_t *cursor, char *buf, size_t len) {
    if (!cursor->primed) {
        // Start at "now": what happened before is in the snapshot a client gets on connect.
        cursor->primed = true;
        xSemaphoreTake(main_mtx(), portMAX_DELAY);
        cursor->event_id = g_events.last_id();
        xSemaphoreGive(main_mtx());
        cursor->state_seq = 0;
        HistLock h;
        cursor->samples_t_ms = g_history != nullptr && !g_history->empty()
                                   ? g_history->time_of(g_history->end_index())
                                   : 0;
    }

    // 1. Events, oldest unsent first, one per message.
    {
        rdc::Event e;
        size_t n;
        xSemaphoreTake(main_mtx(), portMAX_DELAY);
        if (cursor->event_id < g_events.oldest_id() && g_events.oldest_id() > 0) {
            cursor->event_id = g_events.oldest_id() - 1; // missed some: skip to what is held
        }
        n = g_events.since(cursor->event_id, &e, 1);
        xSemaphoreGive(main_mtx());
        if (n == 1) {
            cursor->event_id = e.id;
            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "type", "event");
            cJSON *x = cJSON_AddObjectToObject(o, "event");
            event_object(x, e);
            return print_into(o, buf, len);
        }
    }

    // 2. State, when it changed (at most once per call, i.e. at most 5 per second).
    uint32_t seq = 0;
    if (g_svc != nullptr) {
        Lock lock;
        seq = g_svc->state_seq;
    }
    if (seq != cursor->state_seq) {
        ext_ptr<Snap> s = take_snap();
        cursor->state_seq = s->seq;
        cursor->state_t_ms = now_ms();
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "type", "state");
        cJSON_AddItemToObject(o, "state", state_object(*s));
        return print_into(o, buf, len);
    }

    // 3. Samples since the last message (normally one per 200 ms).
    HistLock h;
    if (g_history == nullptr || g_history->empty()) {
        return 0;
    }
    const rdc::History::Span span = g_history->since(cursor->samples_t_ms);
    if (span.count == 0) {
        return 0;
    }
    const size_t count = span.count > 50 ? 50 : span.count; // after a long pause: the newest only
    const uint64_t first = span.first + (span.count - count);
    Out out{buf, len};
    out.put("{\"type\":\"samples\",\"t0_ms\":%lld,\"dt_ms\":%lld,\"ch\":{",
            static_cast<long long>(g_history->time_of(first)), static_cast<long long>(span.dt_ms));
    char num[32];
    for (size_t c = 0; c < kChannelCount; c++) {
        out.put("%s\"%s\":[", c == 0 ? "" : ",", kChannels[c].name);
        for (size_t j = 0; j < count; j++) {
            out.put("%s%s", j == 0 ? "" : ",",
                    fmt_float(g_history->at(c, first + j), kChannels[c].decimals, num, sizeof(num)));
        }
        out.put("]");
    }
    out.put("}}");
    cursor->samples_t_ms = g_history->time_of(g_history->end_index());
    return out.result();
}

}  // extern "C"

// ================================================================================================
// The input source (psu_input.h)

bool psu_service_input_uses_pd() {
    if (g_svc == nullptr) {
        return false;
    }
    Lock lock;
    return g_svc->input.config().kind == rdc::InputKind::usb_pd;
}

void psu_service_input_report(const rdc::PdDevice &dev, const std::optional<rdc::PdContract> &contract) {
    if (g_svc == nullptr) {
        return;
    }
    Lock lock;
    const int64_t now = now_ms();
    // Only stored here: a lower budget may end a charge, which needs the psu task's stack.
    g_svc->input.on_chip(now, dev, contract);
    if (!(g_svc->input.state(now) == g_svc->input_state)) {
        wake_task();
    }
}

// ================================================================================================
// The charge session (psu_charge.h)

int psu_charge_check(const ChargeRequest &req, bool start, cJSON **out, char *err, size_t err_len) {
    *out = nullptr;
    if (g_svc == nullptr) {
        snprintf(err, err_len, "The supply service is not running.");
        return 409;
    }
    // A fresh reading of the battery: the battery group (and the status) read after this request,
    // and M0 (OVP/OCP before the session, put back at its end).
    int64_t t_req;
    {
        Lock lock;
        if (!charge_ready_locked(err, err_len, false)) {
            return 409;
        }
        g_svc->sched.refresh(GroupId::battery);
        g_svc->sched.refresh(GroupId::presets);
        t_req = now_ms();
    }
    wake_task();
    // Runs on the charge request worker (api_charge.cpp), not on the httpd task: STOP over REST
    // and the WebSocket stays served while this waits.
    const bool need_battery = req.options.terminal == rdc::Terminal::battery;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(50));
        Lock lock;
        const int64_t st = g_svc->group_read_ms[static_cast<size_t>(GroupId::status)];
        const int64_t bt = g_svc->group_read_ms[static_cast<size_t>(GroupId::battery)];
        const int64_t pt = g_svc->group_read_ms[static_cast<size_t>(GroupId::presets)];
        if ((st > t_req && (!need_battery || bt > t_req) && (!start || pt > t_req)) ||
            now_ms() - t_req >= kChargeFreshWaitMs) {
            break; // after 2 s the check decides on what there is (rest_problem says what is missing)
        }
    }

    Lock lock;
    Service &s = *g_svc;
    if (!charge_ready_locked(err, err_len, true)) {
        return 409;
    }
    // As for a run: STOP, the charge's stop or "output off" during the wait above cancels the start,
    // also when the STOP has been released again.
    if (start && g_run_gen.load() != req.generation) {
        snprintf(err, err_len, "Stopped before it started.");
        return 409;
    }
    rdc::ChargeSession &x = s.chg->session;
    const int64_t now = now_ms();
    const rdc::LinkSnapshot snap = snapshot_locked(now);
    ext_ptr<rdc::CheckResult> r = ext_new<rdc::CheckResult>();
    if (!r) {
        snprintf(err, err_len, "Out of memory.");
        return 503;
    }
    rdc::Measurement rest;
    if (const char *problem = rdc::rest_problem(snap, req.options.terminal)) {
        rdc::copy_text(r->message, sizeof(r->message), problem);
    } else {
        rest = rdc::make_measurement(snap, req.options.terminal);
        rest.front_panel_change = false;
        rdc::ChargeOptions o;
        o.terminal = req.options.terminal;
        o.supply = rdc::supply_caps(*s.model, s.guard.limits(), s.guard.power_cap());
        o.current_a = req.options.current_a;
        o.storage = req.options.storage;
        o.equalize = req.options.equalize;
        o.maintain = req.options.maintain;
        if (req.options.finish_by_unix_ms > 0) {
            const int64_t unix_now = time_unix_ms();
            if (unix_now <= 0) {
                snprintf(err, err_len, "The controller's clock is not set, so an end time cannot be used.");
                return 422;
            }
            o.finish_by_ms = now + (req.options.finish_by_unix_ms - unix_now);
        }
        if (!start) {
            *r = x.precheck(now, req.battery, req.profile, o, rest);
        } else {
            const rdc::Decision own = s.guard.take_ownership(rdc::Source::charger);
            if (!own.ok()) {
                snprintf(err, err_len, "%s", own.text());
                return own.http();
            }
            rdc::SessionIdentity id;
            snprintf(id.battery_id, sizeof(id.battery_id), "%s", req.battery_id);
            snprintf(id.battery_name, sizeof(id.battery_name), "%s", req.battery_name);
            id.echo = req.options;
            if (s.state.presets[0]) {
                id.prev_ovp = s.state.presets[0]->ovp;
                id.prev_ocp = s.state.presets[0]->ocp;
            }
            s.front_panel_flag = false;
            *r = x.start(g_port, now, req.battery, req.profile, o, rest, id);
            if (!r->ok) {
                s.guard.release_ownership(rdc::Source::charger);
            }
            s.state_seq++;
        }
    }
    if (!start || !r->ok) {
        cJSON *o = cJSON_CreateObject();
        if (start) {
            cJSON_AddStringToObject(o, "error", r->message);
        }
        cJSON_AddItemToObject(o, "check", check_object(*r, rest.v));
        *out = o;
        return start ? 422 : 200;
    }
    wake_task();
    ext_ptr<ChargeView> v = ext_new<ChargeView>();
    cJSON *o = cJSON_CreateObject();
    if (v) {
        charge_view_locked(*v);
        cJSON_AddItemToObject(o, "charge", charge_object(*v));
    } else {
        cJSON_AddNullToObject(o, "charge");
    }
    *out = o;
    return 200;
}

cJSON *psu_charge_get(void) {
    cJSON *o = cJSON_CreateObject();
    ext_ptr<ChargeView> v = ext_new<ChargeView>();
    if (g_svc != nullptr && v) {
        Lock lock;
        // The running session, or the last one since boot (kept until the next start).
        if (g_svc->chg != nullptr && g_svc->chg->session.any() &&
            g_svc->chg->session.mode() != rdc::ChargeSession::Mode::resume_pending) {
            charge_view_locked(*v);
        }
    }
    if (v && v->present) {
        cJSON_AddItemToObject(o, "charge", charge_object(*v));
    } else {
        cJSON_AddNullToObject(o, "charge");
    }
    return o;
}

cJSON *psu_charge_stop(psu_source_t src) {
    g_run_gen.fetch_add(1); // also a start that is still waiting for its reading
    if (g_svc != nullptr) {
        Lock lock;
        Service &s = *g_svc;
        if (s.chg != nullptr && s.chg->session.owns_output()) {
            char text[120];
            snprintf(text, sizeof(text), "Charge stopped from %s. The output is off.", source_phrase(src));
            s.chg->session.abort(g_port, now_ms(), rdc::AbortReason::stop, text);
            s.state_seq++;
        }
    }
    wake_task();
    return psu_charge_get();
}

bool psu_charge_battery_busy(const char *id) {
    if (g_svc == nullptr || id == nullptr) {
        return false;
    }
    Lock lock;
    return g_svc->chg != nullptr && g_svc->chg->session.busy_battery(id);
}

// ================================================================================================
// Programs, constant power and auto-off (psu_run.h)

namespace {

// <run check> (api.md).
cJSON *run_check_object(const rdc::AutoCheck &c, const ProgramProblems &problems, const RunRequest &req,
                        bool parsed) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", c.ok);
    cJSON_AddStringToObject(o, "message", c.message);
    cJSON_AddItemToObject(o, "problems", program_problems_json(problems));
    if (req.have_revision) {
        char rev[9];
        rdc::crc32_hex(req.revision, rev, sizeof(rev));
        cJSON_AddStringToObject(o, "revision", rev); // always the current one
    } else {
        cJSON_AddNullToObject(o, "revision");
    }
    cJSON *env = nullptr;
    if (req.power) {
        cJSON_AddNullToObject(o, "program");
        const rdc::RegulatorConfig &r = req.regulator;
        if (r.duration_ms > 0) {
            cJSON_AddNumberToObject(o, "max_duration_s", static_cast<double>(r.duration_ms) / 1000.0);
        } else {
            cJSON_AddNullToObject(o, "max_duration_s"); // until stopped
        }
        cJSON_AddNumberToObject(o, "rows_max", 0);
        if (parsed) {
            // What the supply may deliver if the controller stops: the fixed setpoint at its limit.
            env = cJSON_CreateObject();
            cJSON_AddNumberToObject(env, "v_max", round_to(r.v_max, 3));
            cJSON_AddNumberToObject(env, "i_max", round_to(r.i_max, 4));
            cJSON_AddNumberToObject(env, "p_max", round_to(r.v_max * r.i_max, 2));
        }
    } else if (parsed) {
        cJSON *prog = program_json(req.program, nullptr);
        if (prog != nullptr) {
            cJSON_AddItemToObject(o, "program", prog);
        } else {
            cJSON_AddNullToObject(o, "program");
        }
        cJSON_AddNumberToObject(o, "max_duration_s", static_cast<double>(req.program.max_duration_ms) / 1000.0);
        const rdc::ProgramFacts f = rdc::program_facts(req.program);
        cJSON_AddNumberToObject(o, "rows_max", f.rows);
        env = cJSON_CreateObject();
        cJSON_AddNumberToObject(env, "v_max", round_to(f.v_max, 3));
        cJSON_AddNumberToObject(env, "i_max", round_to(f.i_max, 4));
        cJSON_AddNumberToObject(env, "p_max", round_to(f.p_max, 2));
    } else {
        cJSON_AddNullToObject(o, "program");
        cJSON_AddNullToObject(o, "max_duration_s");
        cJSON_AddNumberToObject(o, "rows_max", 0);
    }
    if (env != nullptr) {
        cJSON_AddItemToObject(o, "envelope", env);
    } else {
        cJSON_AddNullToObject(o, "envelope");
    }
    return o;
}

void temps_needed(const RunRequest &req, bool &temp, bool &temp_int) {
    temp = temp_int = false;
    if (req.problems.count > 0) {
        return;
    }
    if (req.power) {
        for (size_t k = 0; k < req.regulator.abort_if.count && k < rdc::kMaxConditions; k++) {
            temp = temp || req.regulator.abort_if.list[k].what == rdc::Quantity::temp;
            temp_int = temp_int || req.regulator.abort_if.list[k].what == rdc::Quantity::temp_int;
        }
        return;
    }
    const rdc::ProgramFacts f = rdc::program_facts(req.program);
    temp = f.uses_temp;
    temp_int = f.uses_temp_int;
}

cJSON *run_answer_locked() {
    cJSON *o = cJSON_CreateObject();
    ext_ptr<RunView> v = ext_new<RunView>();
    // The running one, or the last one since boot (a stored one still waiting to be refused is not
    // shown yet).
    if (v && g_svc != nullptr && g_svc->run != nullptr && g_svc->run->session.any() &&
        g_svc->run->session.mode() != rdc::AutomationSession::Mode::refuse_pending) {
        run_view_locked(*v);
    }
    if (v && v->present) {
        cJSON_AddItemToObject(o, "run", run_object(*v));
    } else {
        cJSON_AddNullToObject(o, "run");
    }
    return o;
}

cJSON *auto_off_answer_locked() {
    cJSON *o = cJSON_CreateObject();
    AutoOffView v;
    if (g_svc != nullptr && g_svc->run != nullptr) {
        auto_off_view_locked(v);
        cJSON_AddItemToObject(o, "auto_off", auto_off_object(v));
    } else {
        cJSON_AddNullToObject(o, "auto_off");
    }
    return o;
}

// A number field of the auto-off config: null and missing are "not used". False with the sentence.
bool auto_off_number(const cJSON *body, const char *key, const char *what, std::optional<float> &out, char *err,
                     size_t len) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(body, key);
    if (v == nullptr || cJSON_IsNull(v)) {
        return true;
    }
    if (!cJSON_IsNumber(v) || !std::isfinite(v->valuedouble)) {
        snprintf(err, len, "%s must be a number, or empty when it is not used.", what);
        return false;
    }
    out = static_cast<float>(v->valuedouble);
    return true;
}

bool auto_off_seconds(const cJSON *body, const char *key, const char *what, std::optional<int64_t> &out, char *err,
                      size_t len) {
    std::optional<float> s;
    if (!auto_off_number(body, key, what, s, err, len)) {
        return false;
    }
    if (s) {
        if (!(*s >= 1.0f)) {
            snprintf(err, len, "%s must be at least 1 s.", what);
            return false;
        }
        // Above 1e9 s every range check refuses it anyway (with the range in its sentence).
        out = static_cast<int64_t>(std::llround(static_cast<double>(*s > 1e9f ? 1e9f : *s) * 1000.0));
    }
    return true;
}

}  // namespace

namespace {

// Every problem of the request as a sentence (the core's check says only the first): the
// program's own rules, and the supply's limits when the model is known. *parsed: a program that
// could run, the supply's limits aside (its program and envelope are shown). Caller holds g_mtx.
void request_problems_locked(const RunRequest &req, ProgramProblems &problems, bool &parsed) {
    const Service &s = *g_svc;
    problems = req.problems;
    parsed = req.problems.count == 0;
    if (!parsed) {
        return;
    }
    std::optional<rdc::SupplyCaps> caps;
    if (s.model != nullptr) {
        caps = rdc::supply_caps(*s.model, s.guard.limits(), s.guard.power_cap());
    }
    if (!req.power) {
        const size_t invalid = rdc::validate_program(req.program, problems.list, ProgramProblems::kMax);
        problems.count = invalid;
        if (invalid == 0 && caps) {
            problems.count = rdc::check_program_supply(req.program, *caps, problems.list, ProgramProblems::kMax);
        }
        parsed = invalid == 0;
    } else if (caps) {
        char why[160];
        if (!rdc::validate_regulator(req.regulator, *caps, why, sizeof(why))) {
            problems.count = 1;
            rdc::copy_text(problems.list[0].text, sizeof(problems.list[0].text), why);
        }
    }
}

// A 409 (nothing can start now) still shows the request's own problems, so an editor can show
// them while, say, the output is on: {"error", "check": {ok: false, message: the sentence, ...}}.
int refuse_with_check_locked(const RunRequest &req, const char *sentence, cJSON **out) {
    ext_ptr<ProgramProblems> problems = ext_new<ProgramProblems>();
    ext_ptr<rdc::AutoCheck> c = ext_new<rdc::AutoCheck>();
    if (problems && c) {
        bool parsed = false;
        request_problems_locked(req, *problems, parsed);
        c->ok = false;
        rdc::copy_text(c->message, sizeof(c->message), sentence);
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "error", sentence);
        cJSON_AddItemToObject(o, "check", run_check_object(*c, *problems, req, parsed));
        *out = o;
    }
    return 409;
}

}  // namespace

uint32_t psu_run_generation(void) {
    return g_run_gen.load();
}

uint32_t psu_run_begin_pending(const char *id) {
    xSemaphoreTake(main_mtx(), portMAX_DELAY); // also before psu_service_start
    uint32_t token = 0;
    if (g_run_pending_token == 0 && id != nullptr) {
        token = ++g_run_pending_seq;
        if (token == 0) {
            token = ++g_run_pending_seq; // 0 means "none"
        }
        g_run_pending_token = token;
        snprintf(g_run_pending_id, sizeof(g_run_pending_id), "%s", id);
    }
    xSemaphoreGive(main_mtx());
    return token;
}

void psu_run_end_pending(uint32_t token) {
    if (token == 0) {
        return;
    }
    xSemaphoreTake(main_mtx(), portMAX_DELAY);
    end_pending_locked(token);
    xSemaphoreGive(main_mtx());
}

int psu_run_check(const RunRequest &req, bool start, cJSON **out, char *err, size_t err_len) {
    *out = nullptr;
    if (g_svc == nullptr) {
        snprintf(err, err_len, "The supply service is not running.");
        return 409;
    }
    bool temp = false, temp_int = false;
    temps_needed(req, temp, temp_int);
    int64_t t_req;
    {
        Lock lock;
        if (start && req.revision_changed) {
            // Checked with another version of the program: the person must see this one first.
            snprintf(err, err_len, "The program was changed since the check: check it again.");
            return refuse_with_check_locked(req, err, out);
        }
        if (!run_ready_locked(err, err_len, false)) {
            return refuse_with_check_locked(req, err, out);
        }
        if (temp) {
            g_svc->sched.refresh(GroupId::battery); // the probe
        }
        if (temp_int) {
            g_svc->sched.refresh(GroupId::temperature);
        }
        t_req = now_ms();
    }
    wake_task();
    // Runs on the run request worker (api_run.cpp), not on the httpd task: STOP over REST and the
    // WebSocket stays served while this waits for a status read sent after the request (so an
    // "output off" sent just before has landed) and the temperatures a condition needs.
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(50));
        Lock lock;
        const int64_t st = g_svc->group_read_ms[static_cast<size_t>(GroupId::status)];
        const int64_t bt = g_svc->group_read_ms[static_cast<size_t>(GroupId::battery)];
        const int64_t tt = g_svc->group_read_ms[static_cast<size_t>(GroupId::temperature)];
        if ((st > t_req && (!temp || bt > t_req) && (!temp_int || tt > t_req)) || now_ms() - t_req >= kRunFreshWaitMs) {
            break; // after 2 s the check decides on what there is (it says what is missing)
        }
    }

    ext_ptr<ProgramProblems> problems = ext_new<ProgramProblems>();
    ext_ptr<rdc::AutoCheck> c = ext_new<rdc::AutoCheck>();
    ext_ptr<RunView> view = ext_new<RunView>();
    if (!problems || !c || !view) {
        snprintf(err, err_len, "Out of memory.");
        return 503;
    }
    bool parsed = false;
    {
        Lock lock;
        Service &s = *g_svc;
        if (!run_ready_locked(err, err_len, true)) {
            return refuse_with_check_locked(req, err, out);
        }
        // A stop (the run's stop, STOP, "output off") or a changed saved program since the request
        // came in: it does not start. Without this, Stop pressed during the wait above would be
        // overtaken by the start.
        if (start && g_run_gen.load() != req.generation) {
            snprintf(err, err_len, "Stopped before it started.");
            return refuse_with_check_locked(req, err, out);
        }
        const int64_t now = now_ms();
        const rdc::SupplyCaps caps = rdc::supply_caps(*s.model, s.guard.limits(), s.guard.power_cap());
        request_problems_locked(req, *problems, parsed);
        if (req.problems.count > 0) {
            c->ok = false;
            if (req.power) {
                rdc::TextBuf t(c->message, sizeof(c->message));
                t.s("Constant power cannot start: ").s(req.problems.list[0].text);
            } else {
                program_problems_sentence(req.problems, c->message, sizeof(c->message));
            }
        } else if (!start) {
            const rdc::LinkSnapshot snap = snapshot_locked(now);
            *c = req.power ? s.run->session.check_regulator(req.regulator, caps, snap)
                           : s.run->session.check_program(req.program, caps, snap);
        } else {
            // The caller pattern of automation_session.h: refused above while a run owns the output or
            // the owner is not manual; take the output; give it back on a refusal unless busy.
            const rdc::Decision own = s.guard.take_ownership(rdc::Source::sequence);
            if (!own.ok()) {
                snprintf(err, err_len, "%s", own.text());
                refuse_with_check_locked(req, err, out);
                return own.http();
            }
            s.front_panel_flag = false;
            const rdc::LinkSnapshot snap = snapshot_locked(now);
            *c = req.power ? s.run->session.start_regulator(g_run_port, req.regulator, caps, snap)
                           : s.run->session.start_program(g_run_port, req.program, caps, snap);
            if (!c->ok && !c->busy) {
                s.guard.release_ownership(rdc::Source::sequence);
            }
            // Decided: from here the program is busy because it runs (or not at all), not pending.
            end_pending_locked(req.pending);
            if (c->ok) {
                s.run->run_id = g_run_next_id++;
                snprintf(s.run->program_id, sizeof(s.run->program_id), "%s", req.power ? "" : req.program_id);
                s.run->started_t_ms = now;
                s.run->started_unix_ms = s.run->session.marker().started_unix_ms;
                run_view_locked(*view);
            }
            s.state_seq++;
        }
    }
    wake_task();
    if (start && c->ok) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddItemToObject(o, "run", run_object(*view));
        *out = o;
        return 200;
    }
    cJSON *o = cJSON_CreateObject();
    if (start) {
        cJSON_AddStringToObject(o, "error", c->message);
    }
    cJSON_AddItemToObject(o, "check", run_check_object(*c, *problems, req, parsed));
    *out = o;
    return start ? 422 : 200;
}

cJSON *psu_run_get(void) {
    if (g_svc == nullptr) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNullToObject(o, "run");
        return o;
    }
    Lock lock;
    return run_answer_locked();
}

cJSON *psu_run_stop(psu_source_t src) {
    if (g_svc == nullptr) {
        return psu_run_get();
    }
    g_run_gen.fetch_add(1); // also a start that is still waiting for its reading
    {
        Lock lock;
        Service &s = *g_svc;
        if (run_owns_locked()) {
            char text[120];
            snprintf(text, sizeof(text), "Stopped from %s; the output is off.", source_phrase(src));
            s.run->session.abort(g_run_port, now_ms(), rdc::AutoEnd::stop, text);
            s.state_seq++;
        }
    }
    wake_task();
    return psu_run_get();
}

bool psu_run_program_busy(const char *id) {
    if (id == nullptr || id[0] == '\0') {
        return false;
    }
    Lock lock;
    if (g_run_pending_token != 0 && strcmp(g_run_pending_id, id) == 0) {
        return true; // a start of it is on its way
    }
    return g_svc != nullptr && run_owns_locked() && strcmp(g_svc->run->program_id, id) == 0;
}

int psu_run_program(cJSON **out, char *err, size_t err_len) {
    *out = nullptr;
    // A copy (19 KB, PSRAM) under the lock; the JSON is built outside it, on the heap.
    ext_ptr<rdc::Program> p = ext_new<rdc::Program>();
    if (!p) {
        snprintf(err, err_len, "Out of memory.");
        return 500;
    }
    uint32_t run_id = 0;
    {
        if (g_svc == nullptr) {
            snprintf(err, err_len, "No program has run since the controller started.");
            return 404;
        }
        Lock lock;
        const Service &s = *g_svc;
        if (s.run == nullptr || !s.run->session.any() ||
            s.run->session.mode() == rdc::AutomationSession::Mode::refuse_pending ||
            s.run->session.status().end == rdc::AutoEnd::reboot) {
            snprintf(err, err_len, "No program has run since the controller started.");
            return 404;
        }
        if (s.run->session.kind() == rdc::AutoKind::power) {
            snprintf(err, err_len, "The last run is constant power, which has no program.");
            return 404;
        }
        *p = s.run->session.program();
        run_id = s.run->run_id;
    }
    cJSON *prog = program_json(*p, nullptr);
    if (prog == nullptr) {
        snprintf(err, err_len, "Out of memory.");
        return 500;
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "run_id", static_cast<double>(run_id));
    cJSON_AddItemToObject(o, "program", prog);
    *out = o;
    return 200;
}

int psu_run_results(RunResults *out, char *err, size_t err_len) {
    if (g_svc == nullptr) {
        snprintf(err, err_len, "No program has run since the controller started.");
        return 404;
    }
    Lock lock;
    const Service &s = *g_svc;
    if (s.run == nullptr || !s.run->session.any() ||
        s.run->session.mode() == rdc::AutomationSession::Mode::refuse_pending ||
        s.run->session.status().end == rdc::AutoEnd::reboot) {
        snprintf(err, err_len, "No program has run since the controller started.");
        return 404;
    }
    const rdc::AutomationSession &x = s.run->session;
    out->power = x.kind() == rdc::AutoKind::power;
    snprintf(out->name, sizeof(out->name), "%s", out->power ? x.regulator().name : x.program().name);
    out->started_unix_ms = s.run->started_unix_ms;
    out->started_t_ms = s.run->started_t_ms;
    out->id = s.run->run_id;
    if (out->power) {
        out->table.clear();
    } else {
        out->table = x.results();
    }
    return 200;
}

cJSON *psu_auto_off_get(void) {
    if (g_svc == nullptr) {
        return auto_off_answer_locked();
    }
    Lock lock;
    return auto_off_answer_locked();
}

int psu_auto_off_put(const cJSON *body, cJSON **out, char *err, size_t err_len) {
    *out = nullptr;
    if (!cJSON_IsObject(body)) {
        snprintf(err, err_len, "The auto-off settings must be sent as a JSON object.");
        return 422;
    }
    static const char *const kKeys[] = {"i_below_a", "i_below_for_s", "ah_above", "wh_above",
                                        "v_above",   "temp_above_c",  "at_utc",   "on_for_s"};
    for (const cJSON *it = body->child; it != nullptr; it = it->next) {
        bool known = false;
        for (const char *k : kKeys) {
            known = known || strcmp(it->string, k) == 0;
        }
        if (!known) {
            snprintf(err, err_len, "The auto-off does not know the setting \"%.40s\".", it->string);
            return 422;
        }
    }
    rdc::AutoOffConfig c;
    std::optional<int64_t> i_for;
    if (!auto_off_number(body, "i_below_a", "The current", c.i_below_a, err, err_len) ||
        !auto_off_seconds(body, "i_below_for_s", "The time the current must stay below", i_for, err, err_len) ||
        !auto_off_number(body, "ah_above", "The charge (Ah)", c.ah_above, err, err_len) ||
        !auto_off_number(body, "wh_above", "The energy (Wh)", c.wh_above, err, err_len) ||
        !auto_off_number(body, "v_above", "The voltage", c.v_above, err, err_len) ||
        !auto_off_number(body, "temp_above_c", "The temperature", c.temp_above_c, err, err_len) ||
        !auto_off_seconds(body, "on_for_s", "The time on", c.on_for_ms, err, err_len)) {
        return 422;
    }
    c.i_below_for_ms = i_for.value_or(0);
    const cJSON *at = cJSON_GetObjectItemCaseSensitive(body, "at_utc");
    if (at != nullptr && !cJSON_IsNull(at)) {
        const std::optional<int64_t> t = cJSON_IsString(at) ? rdc::parse_utc_iso8601(at->valuestring) : std::nullopt;
        if (!t || *t <= 0) {
            snprintf(err, err_len, "The switch-off time must be a date and time such as 2026-12-18T18:00:00Z.");
            return 422;
        }
        c.at_unix_ms = *t;
    }
    if (g_svc == nullptr) {
        snprintf(err, err_len, "The supply service is not running.");
        return 409;
    }
    Lock lock;
    Service &s = *g_svc;
    if (s.run == nullptr) {
        snprintf(err, err_len, "Auto-off is not available: the controller has no memory for it.");
        return 409;
    }
    if (s.run->watcher.state() == rdc::AutoOffWatcher::State::off_sent) {
        snprintf(err, err_len, "The output is still being switched off by the last auto-off; try again once it reads off.");
        return 409;
    }
    if (s.model == nullptr) {
        no_model_text_locked(err, err_len); // the ranges depend on the supply
        return 409;
    }
    const rdc::SupplyCaps caps = rdc::supply_caps(*s.model, s.guard.limits(), s.guard.power_cap());
    if (!s.run->watcher.arm(c, time_unix_ms(), caps, err, err_len)) {
        return 422;
    }
    s.state_seq++;
    wake_task();
    *out = auto_off_answer_locked();
    return 200;
}

cJSON *psu_auto_off_delete(void) {
    if (g_svc == nullptr) {
        return auto_off_answer_locked();
    }
    Lock lock;
    Service &s = *g_svc;
    if (s.run != nullptr) {
        // Also ends a decision still waiting after a reboot; the "off" of one that fired finishes.
        s.run->watcher.disarm();
        s.state_seq++;
    }
    wake_task();
    return auto_off_answer_locked();
}

// ================================================================================================
// The event ring for the recorder (psu_events.h)

size_t psu_service_events_since(uint32_t after_id, rdc::Event *out, size_t max, uint32_t *last) {
    xSemaphoreTake(main_mtx(), portMAX_DELAY);
    if (after_id + 1 < g_events.oldest_id() && g_events.oldest_id() > 0) {
        after_id = g_events.oldest_id() - 1; // missed some: what the ring still holds
    }
    const size_t n = g_events.since(after_id, out, max);
    if (last != nullptr) {
        *last = g_events.last_id();
    }
    xSemaphoreGive(main_mtx());
    return n;
}

// ================================================================================================
// The typed view for MQTT (psu_mqtt.h)

void psu_service_mqtt_view(PsuMqttView &out) {
    out.state = rdc::mqtt::State{};
    out.charge = rdc::mqtt::Charge{};
    out.run = rdc::mqtt::Run{};
    out.recording = rdc::mqtt::Recording{};
    out.model[0] = '\0';
    out.supply_fw[0] = '\0';
    out.v_step = 0.01f;
    out.i_step = 0.001f;
    out.v_bat.reset();
    out.ovp.reset();
    out.ocp.reset();
    out.trip = rdc::Protection::none;
    out.simulated = false;
    out.charge_waiting = false;
    out.run_max_ms = 0;
    out.ratings_known = false;
    if (g_svc == nullptr) {
        out.state.stop_latched = g_stop_req.load();
        return;
    }
    // The views are a few KB each: PSRAM, as for GET /api/charge and /api/run.
    ext_ptr<ChargeView> cv = ext_new<ChargeView>();
    ext_ptr<RunView> rv = ext_new<RunView>();
    bool chg_owns = false;
    {
        Lock lock;
        const Service &s = *g_svc;
        const rdc::Limits limits = s.guard.limits();
        out.simulated = s.sim_on;
        out.state = rdc::mqtt::state_from(s.state, s.sched.link(now_ms()), s.guard.owner(),
                                          s.guard.stop_latched() || g_stop_req.load(), s.guard.local(),
                                          s.guard.hardware_known() ? &limits : nullptr);
        if (s.model != nullptr) {
            snprintf(out.model, sizeof(out.model), "%s", s.model->name);
            out.v_step = v_step_locked();
            out.i_step = i_step_locked();
            out.ratings_known = true;
            out.v_max = s.model->v_max;
            out.i_max = s.model->i_max;
            // 24 A * 1.05 is 25.199999 as a float: the nearest 25.2, or the highest value is refused.
            out.ovp_max = std::round(s.model->v_max * kOvpCeilingFactor * 1000.0f) / 1000.0f;
            out.ocp_max = std::round(s.model->i_max * kOcpCeilingFactor * 1000.0f) / 1000.0f;
        }
        out.v_bat = s.state.v_battery;
        out.trip = s.trip.latched();
        const std::optional<rdc::PresetValue> &m0 = s.state.presets[0];
        if (m0 && presets_settled_locked()) {
            out.ovp = m0->ovp;
            out.ocp = m0->ocp;
        }
        if (s.state.firmware_raw) {
            rdc::format_firmware(*s.state.firmware_raw, out.supply_fw, sizeof(out.supply_fw));
        }
        out.charge_waiting = s.chg != nullptr && s.chg->session.mode() == rdc::ChargeSession::Mode::resume_pending;
        // The running charge, or the last one since boot (as GET /api/charge).
        if (cv && s.chg != nullptr && s.chg->session.any() &&
            s.chg->session.mode() != rdc::ChargeSession::Mode::resume_pending) {
            charge_view_locked(*cv);
            chg_owns = s.chg->session.owns_output();
        }
        // The running run, or the last one since boot (as GET /api/run).
        if (rv && s.run != nullptr && s.run->session.any() &&
            s.run->session.mode() != rdc::AutomationSession::Mode::refuse_pending) {
            run_view_locked(*rv);
        }
    }
    if (cv && cv->present) {
        const rdc::ChargeStatus &st = cv->st;
        const bool running = st.outcome == rdc::ChargeOutcome::running;
        rdc::mqtt::Charge &c = out.charge;
        snprintf(out.chg_battery, sizeof(out.chg_battery), "%s", cv->meta.battery_name);
        snprintf(out.chg_profile, sizeof(out.chg_profile), "%s", cv->profile_name);
        snprintf(out.chg_text, sizeof(out.chg_text), "%s", st.text);
        c.present = true;
        c.active = chg_owns;
        c.outcome = rdc::outcome_key(st.outcome);
        c.phase = rdc::phase_key(st.phase); // as GET /api/charge
        c.phase_name = rdc::phase_name(st.phase, cv->method);
        c.battery = out.chg_battery;
        c.profile = out.chg_profile;
        if (!running && st.done != rdc::DoneReason::none) {
            c.reason = rdc::done_reason_name(st.done);
        } else if (!running && st.abort != rdc::AbortReason::none) {
            c.reason = rdc::abort_reason_name(st.abort);
        }
        c.text = out.chg_text;
        if (st.soc && std::isfinite(*st.soc)) {
            c.soc = st.soc;
        }
        // An ended session: v, i, temp and the time left are null (the output is off), as in the API.
        auto finite = [](const std::optional<float> &v) { return v && std::isfinite(*v) ? v : std::nullopt; };
        if (running) {
            c.v = finite(cv->v);
            c.i = finite(cv->i);
            c.temp = finite(st.temp_c);
            if (st.remaining_ms) {
                c.remaining_ms = *st.remaining_ms;
            }
        }
        c.ah = st.ah;
        c.wh = st.wh;
        c.elapsed_ms = st.elapsed_ms;
    }
    if (rv && rv->present) {
        const rdc::AutoStatus &st = rv->st;
        const bool power = rv->kind == rdc::AutoKind::power;
        const bool ended = rv->mode == rdc::AutomationSession::Mode::idle;
        rdc::mqtt::Run &r = out.run;
        snprintf(out.run_name, sizeof(out.run_name), "%s", rv->name);
        snprintf(out.run_text, sizeof(out.run_text), "%s", st.text);
        r.present = true;
        r.active = !ended;
        r.id = rv->id;
        out.run_max_ms = rv->max_duration_ms;
        r.kind = power ? "power" : "program";
        r.name = out.run_name;
        r.outcome = run_outcome_key(*rv);
        if (st.outcome != rdc::AutoOutcome::running && st.end != rdc::AutoEnd::none) {
            r.end = rdc::auto_end_key(st.end);
        }
        r.text = out.run_text;
        if (!power && rv->have_step) {
            r.step = static_cast<int>(st.step) + 1; // counted from 1, as messages are
            r.steps = static_cast<int>(st.step_count);
            r.step_kind = rdc::step_kind_key(rv->step_kind);
        }
        if (power) {
            r.target_w = rv->target_w;
        }
        auto finite = [](const std::optional<float> &v) { return v && std::isfinite(*v) ? v : std::nullopt; };
        r.v_set = finite(st.v_cmd);
        r.i_set = finite(st.i_cmd);
        if (!ended) {
            r.v = finite(rv->v);
            r.i = finite(rv->i);
            r.p = finite(rv->p);
        }
        r.ah = st.ah;
        r.wh = st.wh;
        r.elapsed_ms = st.elapsed_ms;
    }
    recorder_status_t rec{};
    recorder_status(&rec); // a lock-free copy
    if (rec.active) {
        snprintf(out.rec_id, sizeof(out.rec_id), "%s", rec.id);
        snprintf(out.rec_name, sizeof(out.rec_name), "%s", rec.name);
        rdc::mqtt::Recording &r = out.recording;
        r.active = true;
        r.id = out.rec_id;
        r.name = out.rec_name;
        r.source = rec.source == 1 ? "charge" : rec.source == 2 ? "run" : "manual";
        r.elapsed_s = rec.elapsed_s;
        r.bytes = rec.bytes;
        if (rec.left_s >= 0) {
            r.left_s = rec.left_s;
        }
        r.step_s = static_cast<float>(rec.step_s);
    }
}
