// The instrument interfaces (instruments.h, docs/spec/instruments.md): one task, every listener and
// client on lwIP netconns, woken by their event callback.
//
// Thread model:
//   - The "instr" task owns every netconn, every client and the protocol objects. It calls the psu
//     service as PSU_SRC_REMOTE (naming the client right before each call) and never writes flash,
//     so its stack is in PSRAM.
//   - The httpd task (GET/PUT /api/interfaces) reads the published snapshot and hands a new
//     configuration over, both under g_mtx (a few µs); the PUT saves NVS itself (internal stack).

#include "instruments.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <new>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/api.h"
#include "lwip/def.h"
#include "lwip/ip_addr.h"
#include "lwip/pbuf.h"
#include "lwip/tcp.h"
#include "lwip/tcpip.h"
#include "mdns.h"
#include "mem.h"
#include "modbus_stream.h"
#include "modbus_view.h"
#include "netmask.h"
#include "oncrpc.h"
#include "psu_service.h"
#include "remote.h"
#include "rx_spill.h"
#include "scpi.h"
#include "store.h"
#include "timeutil.h"
#include "version.h"

namespace {

using rdc::RemoteMode;
using rdc::RemoteOutcome;
using rdc::RemoteResult;

const char *TAG = "instr";

// --- fixed numbers (instruments.md) -------------------------------------------------------------

constexpr uint16_t kPortScpi = 5025;
constexpr uint16_t kPortPmap = rdc::rpc::kPmapPort; // 111, TCP and UDP
constexpr uint16_t kPortVxi = 9009;
constexpr uint16_t kPortModbus = 502;
constexpr uint16_t kPortRtu = 8899;

constexpr int kMaxScpiClients = 2;   // raw socket and VXI-11 core connections together
constexpr int kMaxModbusClients = 2;
constexpr int kMaxRtuClients = 1;
constexpr int kMaxPmapClients = 2;   // portmapper TCP: short lookups, not listed as clients
constexpr size_t kMaxConns = kMaxScpiClients + kMaxModbusClients + kMaxRtuClients + kMaxPmapClients;

constexpr int64_t kIdleMs = 10 * 60 * 1000;      // a silent client is disconnected
constexpr int64_t kPmapIdleMs = 10 * 1000;       // a portmapper connection that never asks
constexpr int64_t kPmapAfterReplyMs = 2000;      // ... and 2 s after its last answer
constexpr int64_t kEvictIdleMs = 30 * 1000;      // a full interface makes room by closing a client
                                                 // silent this long
constexpr int64_t kRefusedEventGapMs = 60 * 1000; // remote_refused (and its log line) once a minute
constexpr int64_t kClientEventGapMs = 60 * 1000; // connect/disconnect events per address and interface
constexpr int64_t kForwardSubmitMs = 2000;       // a forwarded read waits this long for its turn
constexpr int64_t kForwardRunMs = 3000;          // ... and this long for the supply's answer
constexpr int64_t kHalfCloseMs = 10000;          // answers still owed after the client closed its side
constexpr int64_t kBindRetryMs = 30 * 1000;      // a port that could not be opened is tried again
constexpr int64_t kSlowTickMs = 100;             // waits, timeouts, the status snapshot
constexpr int64_t kFastTickMs = 5;               // while a forward, a wait or an RTU gap is pending

// TCP keepalive on every client: a client that vanished (Wi-Fi gone) frees its slot in ~90 s.
constexpr uint32_t kKeepIdleMs = 60000;
constexpr uint32_t kKeepIntvlMs = 10000;
constexpr uint8_t kKeepCnt = 3;

// Task: never writes flash (NVS is written by the PUT handler), so the stack is in PSRAM. 12 KB,
// as httpd's: a write runs the same psu service calls (set_output builds the state as JSON), on
// top of a SCPI line (about 1.5 KB of locals) or a Modbus write of 123 registers. The high-water
// mark is logged once, when the first client leaves.
constexpr uint32_t kTaskStack = 12288;
constexpr UBaseType_t kTaskPriority = 5; // as httpd: below the psu task (10)

// Received bytes the protocol cannot take yet (a *OPC? waits) are kept up to RxSpill::kCapacity
// (1 KB) per client on the raw SCPI socket; more closes the client. Modbus TCP and the bridge keep
// none here: their requests wait in the request stream itself (kRequestKeep, 1 KB and a frame),
// where every byte is scanned for output off (modbus_stream.h). VXI-11 and the portmapper keep
// none here either: their calls wait in the record reader (rpc::kRecordKeep, 1 KB and a call),
// where the device_writes are scanned for SYST:STOP, OUTP OFF and *RST (Vxi11Core::step). More
// closes the client.
// A received segment is copied out at once into the task's rx buffer, which holds the largest one
// lwIP can hand over: a client cannot send more than the receive window before it is read.
constexpr size_t kRxBuf = TCP_WND;
constexpr size_t kOutBuf = 1400; // bytes waiting to be sent per client (a VXI-11 read of 1 KB fits)
// The largest Modbus reply (TCP: 7-byte MBAP + 253-byte PDU; RTU replies are at most 256 bytes),
// and the room an output-off reply needs (12 bytes, kept free below the largest reply).
constexpr size_t kMaxReply = 260;
constexpr size_t kUrgentReply = 16;
static_assert(kOutBuf >= kMaxReply + kUrgentReply, "a Modbus reply must always fit");
// VXI-11 and the portmapper take a call only with room for the longest reply it can get and its
// record mark (1,064 bytes: a device_read of 1 KB; the portmapper 36): Vxi11Core::step.
constexpr size_t kVxiNeed = rdc::rpc::kVxiMaxReplyLen + rdc::rpc::kRecordMarkLen;
constexpr size_t kPmapNeed = rdc::rpc::kPmapMaxReply + rdc::rpc::kRecordMarkLen;
static_assert(kOutBuf >= kVxiNeed && kOutBuf >= kPmapNeed, "an RPC reply must always fit");

// --- configuration (NVS remote/cfg) -------------------------------------------------------------

struct Config {
    RemoteMode scpi = RemoteMode::off;
    bool vxi11 = true;
    RemoteMode modbus = RemoteMode::off;
    RemoteMode rtu = RemoteMode::off;
    rdc::AllowList allow;
};

// NVS blob "remote/cfg", format 1 (store.h key table). Never change this layout: a new format gets
// a new version and the old one is read for migration.
struct CfgV1 {
    uint8_t scpi_mode;   // RemoteMode
    uint8_t vxi11;       // 0/1
    uint8_t modbus_mode;
    uint8_t rtu_mode;
    uint8_t allow_count; // 0..8
    uint8_t allow_prefix[rdc::kAllowMax];
    uint8_t reserved[3];
    uint32_t allow_addr[rdc::kAllowMax]; // host order
};
struct CfgBlob {
    static constexpr uint16_t kVersion = 1;
    uint16_t version = kVersion;
    uint16_t size = sizeof(CfgBlob);
    uint32_t crc = 0; // CRC-32 of `data`
    CfgV1 data;
};
static_assert(sizeof(CfgBlob) == 56, "remote/cfg v1 is 56 bytes: never change it");
constexpr const char *kNs = "remote";
constexpr const char *kKey = "cfg";

bool mode_from_byte(uint8_t b, RemoteMode &out) {
    if (b > static_cast<uint8_t>(RemoteMode::control)) {
        return false;
    }
    out = static_cast<RemoteMode>(b);
    return true;
}

Config load_config() {
    Config c;
    size_t stored = 0;
    if (!store_blob_size(kNs, kKey, &stored)) {
        return c; // never saved: all off
    }
    CfgBlob b;
    size_t n = sizeof(b);
    if (stored != sizeof(b) || !store_get_blob(kNs, kKey, &b, &n) || n != sizeof(b) || b.version != CfgBlob::kVersion ||
        b.size != sizeof(b) || b.crc != esp_rom_crc32_le(0, reinterpret_cast<const uint8_t *>(&b.data), sizeof(b.data))) {
        ESP_LOGW(TAG, "remote/cfg not usable: every interface stays off");
        return c;
    }
    Config r;
    if (!mode_from_byte(b.data.scpi_mode, r.scpi) || !mode_from_byte(b.data.modbus_mode, r.modbus) ||
        !mode_from_byte(b.data.rtu_mode, r.rtu) || b.data.allow_count > rdc::kAllowMax) {
        ESP_LOGW(TAG, "remote/cfg has values out of range: every interface stays off");
        return c;
    }
    r.vxi11 = b.data.vxi11 != 0;
    for (size_t k = 0; k < b.data.allow_count; k++) {
        rdc::NetEntry e;
        e.addr = b.data.allow_addr[k];
        e.prefix = b.data.allow_prefix[k];
        if (e.prefix > 32) {
            return c;
        }
        r.allow.add(e);
    }
    return r;
}

bool save_config(const Config &c) {
    CfgBlob b;
    memset(&b.data, 0, sizeof(b.data));
    b.data.scpi_mode = static_cast<uint8_t>(c.scpi);
    b.data.vxi11 = c.vxi11 ? 1 : 0;
    b.data.modbus_mode = static_cast<uint8_t>(c.modbus);
    b.data.rtu_mode = static_cast<uint8_t>(c.rtu);
    b.data.allow_count = static_cast<uint8_t>(c.allow.size());
    for (size_t k = 0; k < c.allow.size(); k++) {
        b.data.allow_addr[k] = c.allow.at(k).addr;
        b.data.allow_prefix[k] = c.allow.at(k).prefix;
    }
    b.crc = esp_rom_crc32_le(0, reinterpret_cast<const uint8_t *>(&b.data), sizeof(b.data));
    return store_set_blob(kNs, kKey, &b, sizeof(b));
}

bool same_allow(const rdc::AllowList &a, const rdc::AllowList &b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t k = 0; k < a.size(); k++) {
        if (!b.contains(a.at(k))) {
            return false;
        }
    }
    return true;
}

// --- clients -------------------------------------------------------------------------------------

enum class Kind : uint8_t { scpi_raw, vxi_core, pmap_tcp, modbus, rtu };

const char *iface_name(Kind k) {
    switch (k) {
        case Kind::scpi_raw:
        case Kind::vxi_core:
        case Kind::pmap_tcp: return "SCPI";
        case Kind::modbus: return "Modbus TCP";
        case Kind::rtu: return "RTU bridge";
    }
    return "SCPI";
}

// The interface group a kind counts in (limits, events): SCPI's raw socket and VXI-11 together.
uint8_t group_of(Kind k) {
    switch (k) {
        case Kind::scpi_raw:
        case Kind::vxi_core: return 0;
        case Kind::pmap_tcp: return 1;
        case Kind::modbus: return 2;
        case Kind::rtu: return 3;
    }
    return 0;
}

// The supply for one client: the psu service as PSU_SRC_REMOTE, named "SCPI 192.168.1.20", with a
// tag of its own so a write that fails later is reported to this client alone.
class Adapter : public rdc::RemoteSupply {
 public:
    void set_name(const char *name, uint32_t tag) {
        snprintf(name_, sizeof(name_), "%s", name);
        tag_ = tag;
    }

    void readings(rdc::RemoteReadings &out, int64_t now_ms) override {
        psu_reg_copy_t raw;
        psu_service_register_copy(&raw);
        rdc::RegisterCopy copy;
        memcpy(copy.regs.data(), raw.regs, sizeof(raw.regs));
        for (size_t g = 0; g < PSU_COPY_GROUPS; g++) {
            copy.read_ms[g] = raw.read_ms[g];
        }
        copy.link_ok = raw.link_ok;
        rdc::decode_fresh(copy, now_ms, out.st, &out.model);
        const int64_t clock_at = raw.read_ms[static_cast<size_t>(rdc::GroupId::clock)];
        out.clock_age_ms = out.st.clock && clock_at >= 0 ? now_ms - clock_at : -1;
        psu_limits_t l;
        psu_service_limits_now(&l);
        out.stop_latched = l.stop_latched;
        if (l.known) {
            out.v_max = l.v_max;
            out.i_max = l.i_max;
            out.ovp_max = l.ovp_max;
            out.ocp_max = l.ocp_max;
        } else {
            out.v_max.reset();
            out.i_max.reset();
            out.ovp_max.reset();
            out.ocp_max.reset();
        }
        out.engine_owns = psu_service_owns_output_engine(nullptr, 0);
        out.controller_version = FIRMWARE_VERSION;
    }

    RemoteResult set_output(const rdc::Setpoints &sp) override {
        char body[96];
        size_t n = 0;
        n += snprintf(body + n, sizeof(body) - n, "{");
        if (sp.v_set) {
            n += snprintf(body + n, sizeof(body) - n, "\"v_set\":%.6g,", static_cast<double>(*sp.v_set));
        }
        if (sp.i_set) {
            n += snprintf(body + n, sizeof(body) - n, "\"i_set\":%.6g,", static_cast<double>(*sp.i_set));
        }
        if (sp.on) {
            n += snprintf(body + n, sizeof(body) - n, "\"on\":%s,", *sp.on ? "true" : "false");
        }
        if (n > 1 && n < sizeof(body)) {
            body[n - 1] = '}'; // the last comma
        } else {
            snprintf(body, sizeof(body), "{}");
        }
        char resp[24]; // the state does not fit: the service then answers {"ok":true}, enough here
        char err[160] = "";
        name();
        return result(psu_service_set_output(PSU_SRC_REMOTE, body, resp, sizeof(resp), err, sizeof(err)), err);
    }
    void stop() override {
        psu_service_stop_named(PSU_SRC_REMOTE, name_); // lock-free: STOP never waits for a mutex
    }
    RemoteResult stop_release() override {
        char err[160] = "";
        name();
        return result(psu_service_stop_release(PSU_SRC_REMOTE, err, sizeof(err)), err);
    }
    RemoteResult protection_set(std::optional<float> ovp, std::optional<float> ocp) override {
        char body[64];
        if (ovp && ocp) {
            snprintf(body, sizeof(body), "{\"ovp\":%.6g,\"ocp\":%.6g}", static_cast<double>(*ovp),
                     static_cast<double>(*ocp));
        } else if (ovp) {
            snprintf(body, sizeof(body), "{\"ovp\":%.6g}", static_cast<double>(*ovp));
        } else if (ocp) {
            snprintf(body, sizeof(body), "{\"ocp\":%.6g}", static_cast<double>(*ocp));
        } else {
            snprintf(body, sizeof(body), "{}");
        }
        char err[160] = "";
        name();
        return result(psu_service_protection_set(PSU_SRC_REMOTE, body, err, sizeof(err)), err);
    }
    RemoteResult protection_clear() override {
        char err[160] = "";
        name();
        return result(psu_service_protection_reset(PSU_SRC_REMOTE, err, sizeof(err)), err);
    }
    RemoteResult preset_recall(int n) override {
        char err[160] = "";
        name();
        return result(psu_service_preset_recall(PSU_SRC_REMOTE, n, err, sizeof(err)), err);
    }
    RemoteResult preset_put(int n, const rdc::PresetValue &p) override {
        char body[128];
        snprintf(body, sizeof(body), "{\"v\":%.6g,\"i\":%.6g,\"ovp\":%.6g,\"ocp\":%.6g}", static_cast<double>(p.v),
                 static_cast<double>(p.i), static_cast<double>(p.ovp), static_cast<double>(p.ocp));
        char err[160] = "";
        name();
        return result(psu_service_preset_put(PSU_SRC_REMOTE, n, body, err, sizeof(err)), err);
    }
    RemoteResult settings_set(const rdc::SettingsRequest &s) override {
        static const char *const kKeys[7] = {"take_ok", "take_out", "boot_power", "buzzer",
                                             "logo",    "language", "backlight"};
        char body[160];
        size_t n = snprintf(body, sizeof(body), "{");
        for (size_t k = 0; k < s.value.size(); k++) {
            if (s.value[k] && n < sizeof(body)) {
                n += snprintf(body + n, sizeof(body) - n, "%s\"%s\":%u", n > 1 ? "," : "", kKeys[k],
                              static_cast<unsigned>(*s.value[k]));
            }
        }
        if (n < sizeof(body)) {
            snprintf(body + n, sizeof(body) - n, "}");
        }
        char err[160] = "";
        name();
        return result(psu_service_supply_settings(PSU_SRC_REMOTE, body, err, sizeof(err)), err);
    }
    RemoteResult clock_set(const rdc::ClockValue &c) override {
        char err[160] = "";
        name();
        return result(psu_service_clock_set(PSU_SRC_REMOTE, c.year, c.month, c.day, c.hour, c.minute, c.second, err,
                                            sizeof(err)),
                      err);
    }
    uint32_t settled_mark() override { return psu_service_settled_mark(); }
    bool settled_since(uint32_t mark) override { return psu_service_settled_since(mark); }
    uint32_t write_failures() override { return psu_service_write_failures_for(tag_); }

 private:
    void name() { psu_service_remote_name(name_, tag_); }

    static RemoteResult result(int status, const char *err) {
        if (status == 200) {
            return RemoteResult();
        }
        RemoteOutcome o = RemoteOutcome::refused; // 400, 404, 422
        if (status == 503) {
            o = RemoteOutcome::busy;
        } else if (status == 409) {
            psu_brief_t b;
            psu_service_brief(&b);
            o = (b.link != PSU_LINK_OK && b.link != PSU_LINK_LOCAL) ? RemoteOutcome::link : RemoteOutcome::conflict;
        } else if (status >= 500) {
            o = RemoteOutcome::link;
        }
        return RemoteResult::make(o, err);
    }

    char name_[48] = "an instrument interface";
    uint32_t tag_ = 0;
};

rdc::rpc::VxiLinks g_links; // instr task only

struct Conn {
    explicit Conn(Kind k)
        : kind(k), spill(k == Kind::scpi_raw ? rdc::RxSpill::kCapacity : 0), session(adapter), vxi(session, g_links),
          mb(k == Kind::rtu ? rdc::modbus::RequestStream::Framing::rtu : rdc::modbus::RequestStream::Framing::tcp) {}
    ~Conn() = default;

    Kind kind;
    struct netconn *nc = nullptr;
    uint32_t addr = 0;
    int64_t since_ms = 0;
    int64_t since_unix_ms = 0;
    int64_t last_rx_ms = 0;
    int64_t last_reply_ms = -1;   // portmapper: when it last answered
    bool closing = false;
    bool rx_closed = false;       // the client closed its side: answer what is owed, then close
    int64_t rx_closed_ms = 0;
    char why[48] = "";
    // Received bytes the protocol could not take yet: every pbuf is copied out at once, so no
    // Wi-Fi receive buffer is held while a client waits (*OPC?, a forwarded read).
    rdc::RxSpill spill;
    uint8_t out[kOutBuf];
    size_t out_len = 0;

    Adapter adapter;
    rdc::scpi::Session session;
    rdc::rpc::Vxi11Core vxi;
    rdc::rpc::RecordReader rec;
    rdc::modbus::RequestStream mb; // Modbus TCP or the bridge, by kind
    rdc::modbus::RegisterView view;

    // A forwarded read on its way (Modbus TCP, the RTU bridge). Later requests wait in `mb`, except
    // an output off, which runs at once.
    enum class Fwd : uint8_t { none, submit, running } fwd = Fwd::none;
    int64_t fwd_deadline_ms = 0;
    uint16_t fwd_tid = 0;
    uint8_t fwd_unit = 0;
    uint32_t fwd_token = 0;
};

struct Listener {
    struct netconn *nc = nullptr;
    Kind kind = Kind::scpi_raw;
    uint16_t port = 0;
    bool want = false;
};

// --- shared with the httpd task (under g_mtx) ---------------------------------------------------

struct ClientInfo {
    Kind kind;
    uint32_t addr;
    int64_t since_ms;
    int64_t since_unix_ms;
};

StaticSemaphore_t g_mtx_buf;
SemaphoreHandle_t g_mtx = nullptr;
Config g_cfg;              // in force (published by the task) and the base of a PUT
Config g_cfg_new;          // handed over by a PUT
bool g_cfg_pending = false;
ClientInfo g_clients[kMaxConns];
size_t g_client_count = 0;
uint32_t g_errors = 0;
TaskHandle_t g_task = nullptr;
bool g_started = false;

void lock() {
    xSemaphoreTake(g_mtx, portMAX_DELAY);
}
void unlock() {
    xSemaphoreGive(g_mtx);
}

// --- the task's own state (PSRAM) ------------------------------------------------------------------

// Connect and disconnect events per address and interface: the first one at once, then at most one
// summary a minute ("3 connections from 192.168.1.20 in the last minute"), so a client that
// reconnects in a loop cannot flood the event ring.
struct ClientEvents {
    uint32_t addr;
    uint8_t group;
    bool used;
    int64_t window_end_ms; // the next event may come at this time
    uint16_t connects;     // counted since the last event
    uint16_t disconnects;
};
constexpr size_t kClientEventSlots = 8;

struct Ctx {
    Config cfg;
    Listener scpi, pmap_tcp, vxi, modbus, rtu;
    struct netconn *pmap_udp = nullptr;
    bool want_pmap_udp = false;
    int64_t last_bind_try_ms = 0;
    Conn *conns[kMaxConns] = {};
    uint32_t errors_closed = 0; // errors of clients that are gone
    int64_t last_refused_event_ms = -kRefusedEventGapMs;
    uint32_t refused_quiet = 0;  // refusals not logged since the last refused event
    bool mdns_scpi = false, mdns_lxi = false, mdns_vxi = false;
    ClientEvents client_events[kClientEventSlots] = {};
    uint32_t next_tag = 1;
    bool stack_logged = false;
    uint8_t scratch[rdc::rpc::kVxiMaxReply + 8];
    rdc::rpc::VxiAheadWork ahead; // Vxi11Core::step's scan of the calls that wait
    uint8_t rx[kRxBuf]; // one received segment, copied out of lwIP (service)
};
Ctx *g_ctx = nullptr;

// lwIP calls this from its own thread on every event of our netconns: just wake the task.
void nc_event(struct netconn *conn, enum netconn_evt evt, u16_t len) {
    (void)conn;
    (void)evt;
    (void)len;
    TaskHandle_t t = g_task;
    if (t != nullptr) {
        xTaskNotifyGive(t);
    }
}

void event(psu_event_level_t level, const char *name, const char *text) {
    psu_service_event(level, name, text);
}

const char *mode_words(RemoteMode m) {
    switch (m) {
        case RemoteMode::off: return "off";
        case RemoteMode::read: return "read only";
        case RemoteMode::control: return "control";
    }
    return "off";
}

// --- events ---------------------------------------------------------------------------------------

const char *group_name(uint8_t g) {
    return g == 2 ? "Modbus TCP" : g == 3 ? "RTU bridge" : "SCPI";
}

void client_summary(ClientEvents &e, int connected_now) {
    char a[16], text[160];
    rdc::format_ipv4(e.addr, a, sizeof(a));
    snprintf(text, sizeof(text), "%s: %u connection%s and %u disconnection%s from %s in the last minute (%d connected now).",
             group_name(e.group), static_cast<unsigned>(e.connects), e.connects == 1 ? "" : "s",
             static_cast<unsigned>(e.disconnects), e.disconnects == 1 ? "" : "s", a, connected_now);
    event(PSU_EV_INFO, "remote_connected", text);
}

int connected_from(const Ctx &x, uint32_t addr, uint8_t group) {
    int n = 0;
    for (const Conn *c : x.conns) {
        if (c != nullptr && !c->closing && c->addr == addr && group_of(c->kind) == group) {
            n++;
        }
    }
    return n;
}

void client_event(Ctx &x, const Conn &c, bool connected, int64_t now) {
    if (c.kind == Kind::pmap_tcp) {
        return; // a lookup, not a client
    }
    const uint8_t g = group_of(c.kind);
    ClientEvents *slot = nullptr;
    for (ClientEvents &e : x.client_events) {
        if (e.used && e.addr == c.addr && e.group == g) {
            slot = &e;
            break;
        }
    }
    if (slot != nullptr && now < slot->window_end_ms) {
        (connected ? slot->connects : slot->disconnects)++; // in the next summary
        return;
    }
    if (slot == nullptr) {
        slot = &x.client_events[0];
        for (ClientEvents &e : x.client_events) {
            if (!e.used || e.window_end_ms < slot->window_end_ms) {
                slot = &e; // a free slot, else the one quiet longest
                if (!e.used) {
                    break;
                }
            }
        }
        *slot = ClientEvents{c.addr, g, true, 0, 0, 0};
    }
    slot->window_end_ms = now + kClientEventGapMs;
    slot->connects = 0;
    slot->disconnects = 0;
    char a[16], text[160];
    rdc::format_ipv4(c.addr, a, sizeof(a));
    const char *via = c.kind == Kind::vxi_core ? " (VXI-11)" : c.kind == Kind::scpi_raw ? " (raw socket)" : "";
    if (connected) {
        snprintf(text, sizeof(text), "%s client %s connected%s.", iface_name(c.kind), a, via);
    } else {
        snprintf(text, sizeof(text), "%s client %s disconnected%s%s%s.", iface_name(c.kind), a, via,
                 c.why[0] != '\0' ? ": " : "", c.why);
    }
    event(PSU_EV_INFO, connected ? "remote_connected" : "remote_disconnected", text);
}

// Summaries of windows that ended with something counted (once a tick).
void client_event_windows(Ctx &x, int64_t now) {
    for (ClientEvents &e : x.client_events) {
        if (!e.used || now < e.window_end_ms) {
            continue;
        }
        if (e.connects == 0 && e.disconnects == 0) {
            e.used = false; // quiet: the next activity gets its own event at once
            continue;
        }
        client_summary(e, connected_from(x, e.addr, e.group));
        e.connects = 0;
        e.disconnects = 0;
        e.window_end_ms = now + kClientEventGapMs;
    }
}

void refused(Ctx &x, const char *iface, uint32_t addr, const char *why, int64_t now) {
    if (now - x.last_refused_event_ms < kRefusedEventGapMs) {
        x.refused_quiet++; // neither logged nor an event: at most one a minute
        return;
    }
    char a[16];
    rdc::format_ipv4(addr, a, sizeof(a));
    char text[200];
    if (x.refused_quiet > 0) {
        snprintf(text, sizeof(text), "%s: a connection from %s was refused: %s (%u more refused in the last minute).",
                 iface, a, why, static_cast<unsigned>(x.refused_quiet));
    } else {
        snprintf(text, sizeof(text), "%s: a connection from %s was refused: %s.", iface, a, why);
    }
    x.last_refused_event_ms = now;
    x.refused_quiet = 0;
    ESP_LOGW(TAG, "%s", text);
    event(PSU_EV_WARNING, "remote_refused", text);
}

// --- listeners -------------------------------------------------------------------------------------

struct netconn *open_listener(enum netconn_type type, uint16_t port) {
    struct netconn *nc = netconn_new_with_callback(type, nc_event);
    if (nc == nullptr) {
        ESP_LOGW(TAG, "port %u: no memory for a netconn", port);
        return nullptr;
    }
    err_t e = netconn_bind(nc, IP4_ADDR_ANY, port);
    if (e == ERR_OK && type == NETCONN_TCP) {
        e = netconn_listen_with_backlog(nc, 2);
    }
    if (e != ERR_OK) {
        ESP_LOGW(TAG, "port %u could not be opened (%d); trying again every 30 s", port, static_cast<int>(e));
        netconn_delete(nc);
        return nullptr;
    }
    netconn_set_nonblocking(nc, 1);
    ESP_LOGI(TAG, "%s port %u open", type == NETCONN_TCP ? "TCP" : "UDP", port);
    return nc;
}

void close_listener(struct netconn *&nc) {
    if (nc != nullptr) {
        netconn_delete(nc);
        nc = nullptr;
    }
}

void free_conn(Ctx &x, size_t k, int64_t now) {
    Conn *c = x.conns[k];
    if (c == nullptr) {
        return;
    }
    c->closing = true;
    client_event(x, *c, false, now);
    x.errors_closed += c->session.errors_total() + c->view.exceptions();
    if (c->nc != nullptr) {
        netconn_close(c->nc);
        netconn_delete(c->nc);
    }
    c->vxi.release();
    c->~Conn();
    heap_caps_free(c);
    x.conns[k] = nullptr;
    if (!x.stack_logged) {
        // Once, after the first client: how much of the stack the deepest path used so far.
        x.stack_logged = true;
        ESP_LOGI(TAG, "stack: %u of %u bytes never used", static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)),
                 static_cast<unsigned>(kTaskStack));
    }
}

void close_kind(Ctx &x, Kind k, const char *why, int64_t now) {
    for (size_t i = 0; i < kMaxConns; i++) {
        if (x.conns[i] != nullptr && x.conns[i]->kind == k) {
            snprintf(x.conns[i]->why, sizeof(x.conns[i]->why), "%s", why);
            free_conn(x, i, now);
        }
    }
}

int max_group(Kind k) {
    switch (k) {
        case Kind::scpi_raw:
        case Kind::vxi_core: return kMaxScpiClients;
        case Kind::pmap_tcp: return kMaxPmapClients;
        case Kind::modbus: return kMaxModbusClients;
        case Kind::rtu: return kMaxRtuClients;
    }
    return 0;
}

// Clients one address may have on an interface: SCPI 2 (a raw socket and a VXI-11 session from one
// PC), the portmapper 2, Modbus TCP and the bridge 1.
int max_per_address(Kind k) {
    return (k == Kind::scpi_raw || k == Kind::vxi_core || k == Kind::pmap_tcp) ? 2 : 1;
}

RemoteMode mode_of(const Config &c, Kind k) {
    switch (k) {
        case Kind::scpi_raw:
        case Kind::vxi_core:
        case Kind::pmap_tcp: return c.scpi;
        case Kind::modbus: return c.modbus;
        case Kind::rtu: return c.rtu;
    }
    return RemoteMode::off;
}

bool peer_v4(struct netconn *nc, uint32_t &addr) {
    ip_addr_t ip;
    u16_t port;
    if (netconn_peer(nc, &ip, &port) != ERR_OK || !IP_IS_V4(&ip)) {
        return false;
    }
    addr = lwip_ntohl(ip_2_ip4(&ip)->addr);
    return true;
}

// Runs in lwIP's thread (the pcb belongs to it): TCP keepalive for a new client.
void keepalive_on(void *arg) {
    struct netconn *nc = static_cast<struct netconn *>(arg);
    struct tcp_pcb *pcb = nc->pcb.tcp;
    if (pcb != nullptr) {
        ip_set_option(pcb, SOF_KEEPALIVE);
        pcb->keep_idle = kKeepIdleMs;
        pcb->keep_intvl = kKeepIntvlMs;
        pcb->keep_cnt = kKeepCnt;
    }
}

// A client that blocks a slot: idle longer than kEvictIdleMs and not waiting for anything.
bool evictable(const Conn &c, int64_t now) {
    return now - c.last_rx_ms > kEvictIdleMs && c.fwd == Conn::Fwd::none && c.mb.buffered() == 0 && !c.session.busy() &&
           !c.vxi.waiting() && c.out_len == 0;
}

// Makes room for a new client: closes the client of the group (and, with same_addr, of that
// address) idle longest, if any is evictable. True when one was closed.
bool evict_one(Ctx &x, Kind k, uint32_t addr, bool same_addr, int64_t now) {
    size_t best = kMaxConns;
    for (size_t i = 0; i < kMaxConns; i++) {
        const Conn *c = x.conns[i];
        if (c == nullptr || group_of(c->kind) != group_of(k) || (same_addr && c->addr != addr) || !evictable(*c, now)) {
            continue;
        }
        if (best == kMaxConns || c->last_rx_ms < x.conns[best]->last_rx_ms) {
            best = i;
        }
    }
    if (best == kMaxConns) {
        return false;
    }
    snprintf(x.conns[best]->why, sizeof(x.conns[best]->why), "idle, closed to make room for a new client");
    free_conn(x, best, now);
    return true;
}

void accept_all(Ctx &x, Listener &l, int64_t now) {
    if (l.nc == nullptr) {
        return;
    }
    for (;;) {
        struct netconn *nc = nullptr;
        const err_t e = netconn_accept(l.nc, &nc);
        if (e != ERR_OK || nc == nullptr) {
            return;
        }
        uint32_t addr = 0;
        const bool v4 = peer_v4(nc, addr);
        const char *why = nullptr;
        int in_group = 0, from_addr = 0;
        for (const Conn *c : x.conns) {
            if (c != nullptr && group_of(c->kind) == group_of(l.kind)) {
                in_group++;
                from_addr += c->addr == addr ? 1 : 0;
            }
        }
        if (!v4) {
            why = "not an IPv4 client";
        } else if (!x.cfg.allow.allows(addr)) {
            why = "it is not in the allowed list";
        } else if (from_addr >= max_per_address(l.kind)) {
            if (!evict_one(x, l.kind, addr, true, now)) {
                why = "this address already has a client on this interface";
            } else {
                in_group--; // that client was in the group too: its slot is free now
            }
        }
        // The interface's own limit, counted after any eviction above (so one eviction is enough
        // when it made room, and an active client is never refused for a slot already freed).
        if (why == nullptr && in_group >= max_group(l.kind) && !evict_one(x, l.kind, addr, false, now)) {
            why = l.kind == Kind::rtu ? "the bridge already has its client" : "there are already 2 clients";
        }
        size_t slot = kMaxConns;
        for (size_t k = 0; k < kMaxConns && why == nullptr; k++) {
            if (x.conns[k] == nullptr) {
                slot = k;
                break;
            }
        }
        if (why == nullptr && slot == kMaxConns) {
            why = "all client slots are in use";
        }
        Conn *c = nullptr;
        if (why == nullptr) {
            // PSRAM only: a client never takes internal RAM (refused instead).
            void *mem = heap_caps_malloc(sizeof(Conn), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (mem == nullptr) {
                why = "no memory for another client";
            } else {
                c = new (mem) Conn(l.kind);
            }
        }
        if (why != nullptr) {
            refused(x, iface_name(l.kind), addr, why, now); // closed at once, no answer
            netconn_close(nc);
            netconn_delete(nc);
            continue;
        }
        netconn_set_nonblocking(nc, 1);
        tcpip_callback(keepalive_on, nc);
        c->nc = nc;
        c->addr = addr;
        c->since_ms = now;
        c->since_unix_ms = time_unix_ms();
        c->last_rx_ms = now;
        char a[16], n[48];
        rdc::format_ipv4(addr, a, sizeof(a));
        snprintf(n, sizeof(n), "%s %s", iface_name(l.kind), a);
        c->adapter.set_name(n, x.next_tag++);
        if (x.next_tag == 0) {
            x.next_tag = 1;
        }
        c->session.set_mode(mode_of(x.cfg, l.kind));
        x.conns[slot] = c;
        client_event(x, *c, true, now);
    }
}

// --- sending -------------------------------------------------------------------------------------

bool queue_out(Conn &c, const uint8_t *data, size_t len) {
    if (len > sizeof(c.out) - c.out_len) {
        // The client does not read its answers: give up on it rather than block anyone else.
        snprintf(c.why, sizeof(c.why), "it did not read its answers");
        c.closing = true;
        return false;
    }
    memcpy(c.out + c.out_len, data, len);
    c.out_len += len;
    return true;
}

void flush(Conn &c) {
    while (c.out_len > 0 && !c.closing) {
        size_t written = 0;
        const err_t e = netconn_write_partly(c.nc, c.out, c.out_len, NETCONN_COPY | NETCONN_DONTBLOCK, &written);
        if (e == ERR_WOULDBLOCK || (e == ERR_OK && written == 0)) {
            return; // the send buffer is full: SENDPLUS wakes us
        }
        if (e != ERR_OK) {
            snprintf(c.why, sizeof(c.why), "the connection broke");
            c.closing = true;
            return;
        }
        memmove(c.out, c.out + written, c.out_len - written);
        c.out_len -= written;
    }
}

void rpc_reply(Conn &c, const uint8_t *msg, size_t len, int64_t now) {
    uint8_t mark[4];
    rdc::rpc::record_mark(static_cast<uint32_t>(len), mark);
    if (queue_out(c, mark, 4)) {
        queue_out(c, msg, len);
    }
    c.last_reply_ms = now;
}

// --- one client's protocol ------------------------------------------------------------------------

// Feeds received bytes into the client's protocol; returns how many it took (fewer: it is full).
size_t feed(Conn &c, const uint8_t *data, size_t len, int64_t now) {
    switch (c.kind) {
        // Refused where they arrived (receive below): the kept bytes may carry STOP marks since.
        case Kind::scpi_raw: return c.session.feed_checked(reinterpret_cast<const char *>(data), len);
        case Kind::vxi_core:
        case Kind::pmap_tcp: return c.rec.feed(data, len);
        case Kind::modbus:
        case Kind::rtu: return c.mb.feed(data, len, now);
    }
    return len;
}

rdc::RegisterCopy copy_now() {
    psu_reg_copy_t raw;
    psu_service_register_copy(&raw);
    rdc::RegisterCopy copy;
    memcpy(copy.regs.data(), raw.regs, sizeof(raw.regs));
    for (size_t g = 0; g < PSU_COPY_GROUPS; g++) {
        copy.read_ms[g] = raw.read_ms[g];
    }
    copy.link_ok = raw.link_ok;
    copy.presets_unconfirmed = raw.presets_unconfirmed;
    return copy;
}

void send_pdu(Conn &c, uint16_t tid, uint8_t unit, const rdc::modbus::Pdu &pdu) {
    if (c.kind == Kind::modbus) {
        uint8_t frame[rdc::modbus::kMaxTcpFrame];
        const size_t n = rdc::modbus::build_tcp_frame(tid, unit, pdu, frame, sizeof(frame));
        if (n > 0) {
            queue_out(c, frame, n);
        }
    } else {
        const rdc::modbus::Frame f = rdc::modbus::build_rtu_answer(unit, pdu);
        queue_out(c, f.data(), f.size());
    }
}

// One Modbus request: answered now, or a forwarded read starts (c.fwd).
void modbus_request(Ctx &x, Conn &c, uint16_t tid, uint8_t unit, const uint8_t *pdu, size_t len, int64_t now) {
    const rdc::RegisterCopy copy = copy_now();
    rdc::modbus::Pdu out;
    const auto step = c.view.handle(pdu, len, copy, mode_of(x.cfg, c.kind), c.adapter, now, out);
    if (step == rdc::modbus::RegisterView::Step::forward) {
        c.fwd = Conn::Fwd::submit;
        c.fwd_deadline_ms = now + kForwardSubmitMs;
        c.fwd_tid = tid;
        c.fwd_unit = unit;
        return;
    }
    send_pdu(c, tid, unit, out);
}

void forward_step(Conn &c, int64_t now) {
    rdc::modbus::Pdu out;
    if (c.fwd == Conn::Fwd::submit) {
        switch (psu_service_ext_read_start(c.view.forward_start(), c.view.forward_count(), &c.fwd_token)) {
            case PSU_XREAD_QUEUED:
                c.fwd = Conn::Fwd::running;
                c.fwd_deadline_ms = now + kForwardRunMs;
                return;
            case PSU_XREAD_WAIT:
                if (now < c.fwd_deadline_ms) {
                    return;
                }
                c.view.forward_failed(rdc::modbus::kExBusy, out);
                break;
            case PSU_XREAD_ENGINE:
            case PSU_XREAD_LOCAL:
                c.view.forward_failed(rdc::modbus::kExBusy, out);
                break;
            case PSU_XREAD_LINK:
            default:
                c.view.forward_failed(rdc::modbus::kExTargetFailed, out);
                break;
        }
    } else {
        uint16_t regs[rdc::modbus::kMaxReadCount];
        uint8_t ex = 0;
        const int r = psu_service_ext_read_poll(c.fwd_token, regs, rdc::modbus::kMaxReadCount, &ex);
        if (r == 0) {
            if (now < c.fwd_deadline_ms) {
                return;
            }
            c.view.forward_failed(rdc::modbus::kExTargetFailed, out);
        } else if (r > 0) {
            c.view.forwarded(regs, c.view.forward_count(), out);
        } else {
            c.view.forward_failed(ex != 0 ? ex : rdc::modbus::kExTargetFailed, out);
        }
    }
    c.fwd = Conn::Fwd::none;
    send_pdu(c, c.fwd_tid, c.fwd_unit, out);
}

// The requests of a Modbus TCP or RTU client, as far as they can run now. While a forwarded read
// is on its way, only output-off requests run (at once, from anywhere in what was received: the
// request stream scans all of it); the others wait in order for the forward's answer.
bool run_modbus(Ctx &x, Conn &c, int64_t now) {
    using Next = rdc::modbus::RequestStream::Next;
    for (;;) {
        if (c.fwd != Conn::Fwd::none) {
            forward_step(c, now);
        }
        const bool forwarding = c.fwd != Conn::Fwd::none;
        // Send what is queued before taking another request. While there is no room for the
        // largest reply, ordinary requests wait (the client reads, SENDPLUS wakes the task, and
        // they go on); only output off is still taken, as while forwarding, so it never waits.
        // Without this, a batch of pipelined reads would overflow the output buffer and be
        // mistaken for a client that does not read.
        flush(c);
        if (c.closing) {
            return false;
        }
        const bool room = sizeof(c.out) - c.out_len >= kMaxReply + kUrgentReply;
        rdc::modbus::Request r;
        const Next n = c.mb.next(forwarding || !room, now, r);
        if (n == Next::bad) {
            snprintf(c.why, sizeof(c.why), "it sent something that is not Modbus TCP");
            c.closing = true;
            return false;
        }
        if (n == Next::none) {
            return forwarding || c.mb.gap_due_ms() >= 0;
        }
        modbus_request(x, c, r.transaction, r.unit, r.pdu.bytes.data(), r.pdu.len, now);
        if (c.closing) {
            return false;
        }
    }
}

// Runs whatever the client's buffered input allows. Returns true when something waits for time
// (a forward, a SCPI wait, a VXI-11 read, the RTU gap).
bool run_protocol(Ctx &x, Conn &c, int64_t now) {
    switch (c.kind) {
        case Kind::scpi_raw: {
            c.session.set_mode(x.cfg.scpi);
            c.session.set_empty_answers(false); // a failed query answers nothing here
            // A line with queries waits while its answers might not fit behind those not sent yet
            // (Session::output_held): what is answered goes out, and the lines go on as the client
            // reads (SENDPLUS wakes the task). Pipelined queries are all answered.
            while (!c.closing) {
                c.session.process(now);
                const size_t room = sizeof(c.out) - c.out_len;
                const size_t n = c.session.output_len() < room ? c.session.output_len() : room;
                if (n > 0) {
                    queue_out(c, reinterpret_cast<const uint8_t *>(c.session.output()), n);
                    c.session.consume(n);
                }
                if (!c.session.output_held()) {
                    break;
                }
                flush(c);
                if (n == 0 && sizeof(c.out) - c.out_len == room) {
                    break; // the client does not read now: nothing moved
                }
            }
            return c.session.busy();
        }
        case Kind::vxi_core: {
            c.session.set_mode(x.cfg.scpi);
            c.session.set_empty_answers(true); // each device_read gets its own reply, empty or not
            c.session.process(now);
            // Calls in order, each only with room for the longest reply (Vxi11Core::step): what is
            // queued is sent first when the room is short, and when it still is, the calls wait
            // until the client reads (SENDPLUS wakes the task). Without this, a batch of pipelined
            // calls would overflow the output buffer and be taken for a client that does not read.
            // While they wait, SYST:STOP, OUTP OFF and *RST in the waiting device_writes run at
            // once. Calls also keep being handled while a read waits (a device_write with
            // SYST:STOP must not wait behind it); the core answers a second read at once.
            while (!c.closing) {
                if (sizeof(c.out) - c.out_len < kVxiNeed) {
                    flush(c);
                    if (c.closing) {
                        return false;
                    }
                }
                size_t n = 0;
                const auto r = c.vxi.step(c.rec, sizeof(c.out) - c.out_len, now, x.scratch, sizeof(x.scratch), x.ahead, n);
                if (r == rdc::rpc::Vxi11Core::Next::bad) {
                    snprintf(c.why, sizeof(c.why), "it sent a message that is too long");
                    c.closing = true;
                    return false;
                }
                if (r != rdc::rpc::Vxi11Core::Next::reply) {
                    break;
                }
                if (n > 0) {
                    rpc_reply(c, x.scratch, n, now);
                }
            }
            return c.vxi.waiting() || c.session.busy();
        }
        case Kind::pmap_tcp: {
            // As VXI-11: a call only with room for its reply (36 bytes with the mark).
            while (!c.closing) {
                if (sizeof(c.out) - c.out_len < kPmapNeed) {
                    flush(c);
                    if (c.closing || sizeof(c.out) - c.out_len < kPmapNeed) {
                        return false;
                    }
                }
                const auto r = c.rec.next();
                if (r == rdc::rpc::RecordReader::Result::bad) {
                    c.closing = true;
                    return false;
                }
                if (r == rdc::rpc::RecordReader::Result::none) {
                    return false;
                }
                const size_t n = rdc::rpc::portmap_handle(c.rec.message(), c.rec.message_len(), kPortVxi, x.scratch,
                                                          sizeof(x.scratch));
                if (n > 0) {
                    rpc_reply(c, x.scratch, n, now);
                }
            }
            return false;
        }
        case Kind::modbus:
        case Kind::rtu: return run_modbus(x, c, now);
    }
    return false;
}

// While a *OPC? or *WAI waits, or unread answers hold the next line, SYST:STOP, OUTP OFF and *RST
// in the lines kept in the spill run at once too, not only those in the session's 512-byte input: however much was sent before them,
// they never wait. Called where the spill is as it stands (not from inside a drain, while its
// front is being fed into the session).
void urgent_in_spill(Conn &c, int64_t now) {
    if (c.kind == Kind::scpi_raw && c.session.held() && c.spill.size() > 0) {
        c.session.run_urgent_in(reinterpret_cast<char *>(c.spill.data()), c.spill.size(), now);
    }
}

// The client's protocol as the spill feeds it: take what fits, run to make room (and send what the
// run answered, so a long segment does not fill the send buffer first).
class Sink : public rdc::ByteSink {
 public:
    Sink(Ctx &x, Conn &c, int64_t now) : x_(x), c_(c), now_(now) {}
    size_t take(const uint8_t *data, size_t len) override {
        return c_.closing ? 0 : feed(c_, data, len, now_);
    }
    bool run() override {
        run_protocol(x_, c_, now_);
        flush(c_);
        return !c_.closing;
    }

 private:
    Ctx &x_;
    Conn &c_;
    int64_t now_;
};

// Work received before a half-close that is not answered yet, kept while the replies wait for room
// (the client reads, SENDPLUS wakes the task): it is still answered, within kHalfCloseMs.
bool work_owed(const Conn &c) {
    switch (c.kind) {
        case Kind::scpi_raw: return c.session.output_len() > 0 || c.session.output_held();
        case Kind::vxi_core:
        case Kind::pmap_tcp: return c.rec.waiting() > 0;
        case Kind::modbus:
        case Kind::rtu: return c.mb.buffered() > 0 || c.fwd != Conn::Fwd::none;
    }
    return false;
}

// Reads everything that has arrived (copying each pbuf out at once) and runs the protocol. Returns
// true when it waits for time.
bool service(Ctx &x, Conn &c, int64_t now) {
    bool waiting = false;
    Sink sink(x, c, now);
    while (!c.closing) {
        c.spill.drain(sink);
        waiting = run_protocol(x, c, now);
        c.spill.drain(sink); // running may have made room
        urgent_in_spill(c, now);
        flush(c);
        if (c.closing || c.rx_closed) {
            break;
        }
        struct pbuf *p = nullptr;
        const err_t e = netconn_recv_tcp_pbuf_flags(c.nc, &p, NETCONN_DONTBLOCK);
        if (e == ERR_WOULDBLOCK) {
            break;
        }
        if (e != ERR_OK || p == nullptr) {
            if (p != nullptr) {
                pbuf_free(p);
            }
            if (e == ERR_CLSD || e == ERR_OK) {
                // The client closed its side: what it is owed is still answered, then it is closed.
                c.rx_closed = true;
                c.rx_closed_ms = now;
                continue;
            }
            c.closing = true; // reset or broken
            break;
        }
        c.last_rx_ms = now;
        // Copied out and freed at once: no receive buffer is held while the protocol runs or waits.
        const size_t n = p->tot_len;
        const bool fits = n <= sizeof(x.rx); // always: at most the receive window arrives unread
        if (fits) {
            pbuf_copy_partial(p, x.rx, static_cast<u16_t>(n), 0);
        }
        pbuf_free(p);
        if (fits && c.kind == Kind::scpi_raw) {
            // Before anything scans them: no client byte can be the mark of a STOP that ran
            // (scpi.h, kStopRan); control bytes fail their command with -102.
            rdc::scpi::refuse_control_bytes(reinterpret_cast<char *>(x.rx), n);
        }
        // Into the protocol in chunks, as far as it takes them (running it in between); only what
        // it cannot take now is kept, and only more than that closes the client.
        if (!fits || !c.spill.receive(x.rx, n, sink)) {
            // A SCPI session leaves bytes over only while it waits: what it took of this segment
            // is scanned too, so a STOP in it runs before the client is closed.
            if (c.kind == Kind::scpi_raw) {
                c.session.run_urgent_in(reinterpret_cast<char *>(c.spill.data()), c.spill.size(), now);
            }
            snprintf(c.why, sizeof(c.why), "it sent more than it could be answered");
            c.closing = true;
            break;
        }
        urgent_in_spill(c, now); // the bytes just kept
    }
    if (c.rx_closed && !c.closing) {
        const bool owed = waiting || c.out_len > 0 || c.spill.size() > 0 || work_owed(c);
        if (!owed || now - c.rx_closed_ms > kHalfCloseMs) {
            c.closing = true;
        }
    }
    return waiting;
}

void portmap_udp(Ctx &x, int64_t now) {
    if (x.pmap_udp == nullptr) {
        return;
    }
    for (int n = 0; n < 8; n++) {
        struct netbuf *in = nullptr;
        if (netconn_recv(x.pmap_udp, &in) != ERR_OK || in == nullptr) {
            return;
        }
        const ip_addr_t *from = netbuf_fromaddr(in);
        const u16_t port = netbuf_fromport(in);
        uint32_t addr = 0;
        const bool v4 = from != nullptr && IP_IS_V4(from);
        if (v4) {
            addr = lwip_ntohl(ip_2_ip4(from)->addr);
        }
        if (!v4 || !x.cfg.allow.allows(addr)) {
            refused(x, "SCPI (VXI-11 portmapper)", addr, "it is not in the allowed list", now);
            netbuf_delete(in);
            continue;
        }
        uint8_t req[256];
        const u16_t len = netbuf_copy(in, req, sizeof(req));
        ip_addr_t to;
        ip_addr_copy(to, *from);
        netbuf_delete(in);
        // An answer is at most 28 bytes for a request of at least 40: no amplification. A forged
        // source address can still direct one small answer per datagram at someone else (the
        // "small reflection" of every UDP portmapper; instruments.md).
        const size_t r = rdc::rpc::portmap_handle(req, len, kPortVxi, x.scratch, sizeof(x.scratch));
        if (r == 0) {
            continue;
        }
        struct netbuf *outb = netbuf_new();
        if (outb == nullptr) {
            continue;
        }
        void *payload = netbuf_alloc(outb, static_cast<u16_t>(r));
        if (payload != nullptr) {
            memcpy(payload, x.scratch, r);
            netconn_sendto(x.pmap_udp, outb, &to, port);
        }
        netbuf_delete(outb);
    }
}

// --- configuration and mDNS -------------------------------------------------------------------------

void mdns_set(bool &on, bool want, const char *type, uint16_t port, mdns_txt_item_t *txt, size_t ntxt) {
    if (on == want) {
        return;
    }
    const esp_err_t e = want ? mdns_service_add(nullptr, type, "_tcp", port, txt, ntxt)
                             : mdns_service_remove(type, "_tcp");
    if (e != ESP_OK && want) {
        ESP_LOGW(TAG, "mDNS %s._tcp not advertised: %s", type, esp_err_to_name(e));
        return;
    }
    on = want;
}

// Opens the wanted listeners that are not open (also the retry of a port that failed to open).
void open_wanted(Ctx &x) {
    Listener *all[] = {&x.scpi, &x.pmap_tcp, &x.vxi, &x.modbus, &x.rtu};
    for (Listener *l : all) {
        if (l->want && l->nc == nullptr) {
            l->nc = open_listener(NETCONN_TCP, l->port);
        }
    }
    if (x.want_pmap_udp && x.pmap_udp == nullptr) {
        x.pmap_udp = open_listener(NETCONN_UDP, kPortPmap);
    }
}

void apply_config(Ctx &x, const Config &next, int64_t now) {
    const Config prev = x.cfg;
    x.cfg = next;
    const bool scpi = next.scpi != RemoteMode::off;
    const bool vxi = scpi && next.vxi11;
    struct Want {
        Listener &l;
        bool on;
        uint16_t port;
        Kind kind;
    } wants[] = {
        {x.scpi, scpi, kPortScpi, Kind::scpi_raw},
        {x.pmap_tcp, vxi, kPortPmap, Kind::pmap_tcp},
        {x.vxi, vxi, kPortVxi, Kind::vxi_core},
        {x.modbus, next.modbus != RemoteMode::off, kPortModbus, Kind::modbus},
        {x.rtu, next.rtu != RemoteMode::off, kPortRtu, Kind::rtu},
    };
    for (Want &w : wants) {
        w.l.want = w.on;
        w.l.kind = w.kind;
        w.l.port = w.port;
        if (!w.on) {
            close_listener(w.l.nc);
            close_kind(x, w.kind, "the interface was switched off", now);
        }
    }
    x.want_pmap_udp = vxi;
    if (!vxi) {
        close_listener(x.pmap_udp);
    }
    open_wanted(x);
    x.last_bind_try_ms = now;
    // A changed allow list disconnects at once the clients it no longer allows.
    if (!same_allow(prev.allow, next.allow)) {
        for (size_t k = 0; k < kMaxConns; k++) {
            if (x.conns[k] != nullptr && !next.allow.allows(x.conns[k]->addr)) {
                snprintf(x.conns[k]->why, sizeof(x.conns[k]->why), "no longer in the allowed list");
                free_conn(x, k, now);
            }
        }
    }
    // mDNS: lxi-tools and PyVISA find SCPI instruments by these services.
    static mdns_txt_item_t lxi_txt[] = {{"Manufacturer", "Riden"}, {"Model", "RD60xx"},
                                        {"FirmwareVersion", FIRMWARE_VERSION}};
    mdns_set(x.mdns_scpi, scpi, "_scpi-raw", kPortScpi, nullptr, 0);
    mdns_set(x.mdns_lxi, scpi, "_lxi", 80, lxi_txt, sizeof(lxi_txt) / sizeof(lxi_txt[0]));
    mdns_set(x.mdns_vxi, vxi, "_vxi-11", kPortPmap, nullptr, 0);
}

void publish(Ctx &x) {
    uint32_t errors = x.errors_closed;
    size_t n = 0;
    ClientInfo list[kMaxConns];
    int clients = 0;
    for (const Conn *c : x.conns) {
        if (c == nullptr) {
            continue;
        }
        errors += c->session.errors_total() + c->view.exceptions();
        if (c->kind == Kind::pmap_tcp) {
            continue;
        }
        list[n++] = ClientInfo{c->kind, c->addr, c->since_ms, c->since_unix_ms};
        clients++;
    }
    lock();
    memcpy(g_clients, list, sizeof(ClientInfo) * n);
    g_client_count = n;
    g_errors = errors;
    unlock();
    psu_service_set_remote_clients(clients);
}

void task(void *arg) {
    (void)arg;
    Ctx &x = *g_ctx;
    int64_t wait_ms = kSlowTickMs;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms > 0 ? wait_ms : 1));
        const int64_t now = time_ms_since_boot();
        bool have_cfg = false;
        Config next;
        lock();
        if (g_cfg_pending) {
            next = g_cfg_new;
            g_cfg_pending = false;
            have_cfg = true;
        }
        unlock();
        if (have_cfg) {
            apply_config(x, next, now);
        } else if (now - x.last_bind_try_ms >= kBindRetryMs) {
            x.last_bind_try_ms = now;
            open_wanted(x);
        }
        accept_all(x, x.scpi, now);
        accept_all(x, x.pmap_tcp, now);
        accept_all(x, x.vxi, now);
        accept_all(x, x.modbus, now);
        accept_all(x, x.rtu, now);
        portmap_udp(x, now);
        bool waiting = false;
        for (size_t k = 0; k < kMaxConns; k++) {
            Conn *c = x.conns[k];
            if (c == nullptr) {
                continue;
            }
            if (!c->closing) {
                waiting = service(x, *c, now) || waiting;
            }
            if (!c->closing && c->fwd == Conn::Fwd::none) {
                if (c->kind == Kind::pmap_tcp) {
                    const bool answered = c->last_reply_ms >= 0;
                    if ((answered && now - c->last_reply_ms > kPmapAfterReplyMs && c->out_len == 0) ||
                        now - c->last_rx_ms > kPmapIdleMs) {
                        c->closing = true; // a lookup is done
                    }
                } else if (now - c->last_rx_ms > kIdleMs) {
                    snprintf(c->why, sizeof(c->why), "silent for 10 minutes");
                    c->closing = true;
                }
            }
            if (c->closing) {
                free_conn(x, k, now);
            }
        }
        client_event_windows(x, now);
        publish(x);
        wait_ms = waiting ? kFastTickMs : kSlowTickMs;
    }
}

// --- JSON -----------------------------------------------------------------------------------------

void add_clients(cJSON *o, const ClientInfo *list, size_t n, bool scpi, Kind only) {
    cJSON *arr = cJSON_AddArrayToObject(o, "clients");
    for (size_t k = 0; k < n; k++) {
        const ClientInfo &c = list[k];
        const bool is_scpi = c.kind == Kind::scpi_raw || c.kind == Kind::vxi_core;
        if (scpi ? !is_scpi : c.kind != only) {
            continue;
        }
        cJSON *e = cJSON_CreateObject();
        char a[16];
        cJSON_AddStringToObject(e, "address", rdc::format_ipv4(c.addr, a, sizeof(a)));
        cJSON_AddNumberToObject(e, "since_ms", static_cast<double>(c.since_ms));
        char iso[32];
        if (c.since_unix_ms > 0 && time_format_iso(c.since_unix_ms, iso, sizeof(iso))) {
            cJSON_AddStringToObject(e, "since_utc", iso);
        } else {
            cJSON_AddNullToObject(e, "since_utc");
        }
        if (scpi) {
            cJSON_AddStringToObject(e, "via", c.kind == Kind::vxi_core ? "vxi11" : "socket");
        }
        cJSON_AddItemToArray(arr, e);
    }
}

// The interfaces_changed sentence: "SCPI: read only → control; allow list: 2 entries".
void describe_change(const Config &a, const Config &b, char *out, size_t len) {
    size_t n = 0;
    out[0] = '\0';
    auto part = [&](const char *fmt, const char *x1, const char *x2) {
        if (n < len) {
            n += snprintf(out + n, len - n, "%s", n > 0 ? "; " : "");
        }
        if (n < len) {
            n += snprintf(out + n, len - n, fmt, x1, x2);
        }
    };
    if (a.scpi != b.scpi) {
        part("SCPI: %s \xE2\x86\x92 %s", mode_words(a.scpi), mode_words(b.scpi));
    }
    if (a.vxi11 != b.vxi11) {
        part("VXI-11: %s \xE2\x86\x92 %s", a.vxi11 ? "on" : "off", b.vxi11 ? "on" : "off");
    }
    if (a.modbus != b.modbus) {
        part("Modbus TCP: %s \xE2\x86\x92 %s", mode_words(a.modbus), mode_words(b.modbus));
    }
    if (a.rtu != b.rtu) {
        part("RTU bridge: %s \xE2\x86\x92 %s", mode_words(a.rtu), mode_words(b.rtu));
    }
    if (!same_allow(a.allow, b.allow)) {
        char count[40];
        if (b.allow.size() == 0) {
            snprintf(count, sizeof(count), "any client");
        } else {
            snprintf(count, sizeof(count), "%u %s", static_cast<unsigned>(b.allow.size()),
                     b.allow.size() == 1 ? "entry" : "entries");
        }
        part("allow list: %s%s", count, "");
    }
}

bool parse_mode(const cJSON *obj, RemoteMode &out, const char *iface, char *err, size_t err_len) {
    const cJSON *m = cJSON_GetObjectItemCaseSensitive(obj, "mode");
    if (m == nullptr) {
        return true;
    }
    if (!cJSON_IsString(m) || !rdc::parse_remote_mode(m->valuestring, out)) {
        snprintf(err, err_len, "%s: \"mode\" must be \"off\", \"read\" or \"control\".", iface);
        return false;
    }
    return true;
}

bool only_keys(const cJSON *obj, const char *const *keys, size_t nkeys, const char *where, char *err, size_t err_len) {
    for (const cJSON *it = obj->child; it != nullptr; it = it->next) {
        bool known = false;
        for (size_t k = 0; k < nkeys; k++) {
            if (it->string != nullptr && strcmp(it->string, keys[k]) == 0) {
                known = true;
            }
        }
        if (!known) {
            snprintf(err, err_len, "Unknown field \"%.40s\"%s%s.", it->string != nullptr ? it->string : "",
                     where[0] != '\0' ? " in " : "", where);
            return false;
        }
    }
    return true;
}

} // namespace

// ------------------------------------------------------------------------------------------------

bool instruments_start(void) {
    if (g_started) {
        return true;
    }
    g_mtx = xSemaphoreCreateMutexStatic(&g_mtx_buf);
    g_cfg = load_config();
    void *mem = mem_calloc_ext(1, sizeof(Ctx));
    if (mem == nullptr) {
        ESP_LOGW(TAG, "no memory for the instrument interfaces: they stay off");
        return false;
    }
    g_ctx = new (mem) Ctx();
    g_cfg_new = g_cfg;
    g_cfg_pending = true; // the task opens what the saved settings ask for
    g_started = true;
    if (xTaskCreateWithCaps(task, "instr", kTaskStack, nullptr, kTaskPriority, &g_task, MALLOC_CAP_SPIRAM) != pdPASS &&
        xTaskCreate(task, "instr", kTaskStack, nullptr, kTaskPriority, &g_task) != pdPASS) {
        ESP_LOGW(TAG, "instrument task could not start: the interfaces stay off");
        g_task = nullptr;
        g_started = false;
        return false;
    }
    ESP_LOGI(TAG, "instrument interfaces: SCPI %s%s, Modbus TCP %s, RTU bridge %s, %u allowed entries",
             rdc::remote_mode_name(g_cfg.scpi), g_cfg.vxi11 ? " (with VXI-11)" : "", rdc::remote_mode_name(g_cfg.modbus),
             rdc::remote_mode_name(g_cfg.rtu), static_cast<unsigned>(g_cfg.allow.size()));
    return true;
}

cJSON *instruments_json(void) {
    Config c;
    ClientInfo list[kMaxConns];
    size_t n = 0;
    uint32_t errors = 0;
    if (g_mtx != nullptr) {
        lock();
        c = g_cfg_pending ? g_cfg_new : g_cfg;
        n = g_client_count;
        memcpy(list, g_clients, sizeof(ClientInfo) * n);
        errors = g_errors;
        unlock();
    }
    cJSON *o = cJSON_CreateObject();
    if (o == nullptr) {
        return nullptr;
    }
    cJSON *scpi = cJSON_AddObjectToObject(o, "scpi");
    cJSON_AddStringToObject(scpi, "mode", rdc::remote_mode_name(c.scpi));
    cJSON_AddBoolToObject(scpi, "vxi11", c.vxi11);
    cJSON_AddNumberToObject(scpi, "port", kPortScpi);
    cJSON_AddNumberToObject(scpi, "vxi11_port", kPortVxi);
    add_clients(scpi, list, n, true, Kind::scpi_raw);
    cJSON *mb = cJSON_AddObjectToObject(o, "modbus_tcp");
    cJSON_AddStringToObject(mb, "mode", rdc::remote_mode_name(c.modbus));
    cJSON_AddNumberToObject(mb, "port", kPortModbus);
    add_clients(mb, list, n, false, Kind::modbus);
    cJSON *rtu = cJSON_AddObjectToObject(o, "rtu_bridge");
    cJSON_AddStringToObject(rtu, "mode", rdc::remote_mode_name(c.rtu));
    cJSON_AddNumberToObject(rtu, "port", kPortRtu);
    add_clients(rtu, list, n, false, Kind::rtu);
    cJSON *allow = cJSON_AddArrayToObject(o, "allow");
    for (size_t k = 0; k < c.allow.size(); k++) {
        char e[24];
        cJSON_AddItemToArray(allow, cJSON_CreateString(rdc::format_net_entry(c.allow.at(k), e, sizeof(e))));
    }
    cJSON_AddNumberToObject(o, "errors", static_cast<double>(errors));
    return o;
}

cJSON *instruments_backup_json(void) {
    Config c;
    if (g_mtx != nullptr) {
        lock();
        c = g_cfg_pending ? g_cfg_new : g_cfg;
        unlock();
    }
    cJSON *o = cJSON_CreateObject();
    if (o == nullptr) {
        return nullptr;
    }
    cJSON *scpi = cJSON_AddObjectToObject(o, "scpi");
    cJSON_AddStringToObject(scpi, "mode", rdc::remote_mode_name(c.scpi));
    cJSON_AddBoolToObject(scpi, "vxi11", c.vxi11);
    cJSON_AddStringToObject(cJSON_AddObjectToObject(o, "modbus_tcp"), "mode", rdc::remote_mode_name(c.modbus));
    cJSON_AddStringToObject(cJSON_AddObjectToObject(o, "rtu_bridge"), "mode", rdc::remote_mode_name(c.rtu));
    cJSON *allow = cJSON_AddArrayToObject(o, "allow");
    for (size_t k = 0; k < c.allow.size(); k++) {
        char e[24];
        cJSON_AddItemToArray(allow, cJSON_CreateString(rdc::format_net_entry(c.allow.at(k), e, sizeof(e))));
    }
    return o;
}

int instruments_put(const cJSON *body, char *err, size_t err_len) {
    if (!g_started || g_mtx == nullptr) {
        snprintf(err, err_len, "The instrument interfaces are not running (see the boot log).");
        return 409;
    }
    if (!cJSON_IsObject(body)) {
        snprintf(err, err_len, "Send a JSON object.");
        return 422;
    }
    static const char *const kTop[] = {"scpi", "modbus_tcp", "rtu_bridge", "allow"};
    if (!only_keys(body, kTop, 4, "", err, err_len)) {
        return 422;
    }
    lock();
    const Config before = g_cfg_pending ? g_cfg_new : g_cfg;
    unlock();
    Config c = before;
    const cJSON *scpi = cJSON_GetObjectItemCaseSensitive(body, "scpi");
    if (scpi != nullptr) {
        static const char *const kKeys[] = {"mode", "vxi11"};
        if (!cJSON_IsObject(scpi)) {
            snprintf(err, err_len, "\"scpi\" must be an object.");
            return 422;
        }
        if (!only_keys(scpi, kKeys, 2, "scpi", err, err_len) || !parse_mode(scpi, c.scpi, "SCPI", err, err_len)) {
            return 422;
        }
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(scpi, "vxi11");
        if (v != nullptr) {
            if (!cJSON_IsBool(v)) {
                snprintf(err, err_len, "SCPI: \"vxi11\" must be true or false.");
                return 422;
            }
            c.vxi11 = cJSON_IsTrue(v);
        }
    }
    struct {
        const char *key;
        const char *name;
        RemoteMode *mode;
    } others[] = {{"modbus_tcp", "Modbus TCP", &c.modbus}, {"rtu_bridge", "RTU bridge", &c.rtu}};
    for (auto &o : others) {
        const cJSON *obj = cJSON_GetObjectItemCaseSensitive(body, o.key);
        if (obj == nullptr) {
            continue;
        }
        static const char *const kKeys[] = {"mode"};
        if (!cJSON_IsObject(obj)) {
            snprintf(err, err_len, "\"%s\" must be an object.", o.key);
            return 422;
        }
        if (!only_keys(obj, kKeys, 1, o.key, err, err_len) || !parse_mode(obj, *o.mode, o.name, err, err_len)) {
            return 422;
        }
    }
    const cJSON *allow = cJSON_GetObjectItemCaseSensitive(body, "allow");
    if (allow != nullptr) {
        if (!cJSON_IsArray(allow)) {
            snprintf(err, err_len, "\"allow\" must be a list of addresses or networks.");
            return 422;
        }
        if (cJSON_GetArraySize(allow) > static_cast<int>(rdc::kAllowMax)) {
            snprintf(err, err_len, "At most %u addresses or networks can be allowed.", static_cast<unsigned>(rdc::kAllowMax));
            return 422;
        }
        rdc::AllowList list;
        for (const cJSON *it = allow->child; it != nullptr; it = it->next) {
            if (!cJSON_IsString(it)) {
                snprintf(err, err_len, "Every entry of \"allow\" must be text, such as \"192.168.1.0/24\".");
                return 422;
            }
            rdc::NetEntry e;
            const rdc::NetParse r = rdc::parse_net_entry(it->valuestring, e);
            if (r != rdc::NetParse::ok) {
                rdc::net_entry_sentence(it->valuestring, r, e, err, err_len);
                return 422;
            }
            if (!list.add(e)) {
                char t[24];
                snprintf(err, err_len, "%s is in the list twice.", rdc::format_net_entry(e, t, sizeof(t)));
                return 422;
            }
        }
        c.allow = list;
    }
    if (!save_config(c)) {
        snprintf(err, err_len, "The settings could not be saved (NVS); nothing was changed.");
        return 500;
    }
    lock();
    g_cfg = c;
    g_cfg_new = c;
    g_cfg_pending = true;
    unlock();
    if (g_task != nullptr) {
        xTaskNotifyGive(g_task);
    }
    char text[200];
    describe_change(before, c, text, sizeof(text));
    if (text[0] != '\0') {
        event(PSU_EV_INFO, "interfaces_changed", text);
    }
    return 200;
}
