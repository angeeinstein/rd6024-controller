// The recorder: named recordings and the long history (recorder.h, docs/spec/recording.md).

#include "recorder.h"

#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <new>
#include <optional>
#include <sys/stat.h>
#include <unistd.h>

#include "charge_link.h"  // parse_utc_iso8601
#include "device_id.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "fs.h"
#include "long_history.h"
#include "mem.h"
#include "psu_events.h"
#include "query.h"
#include "rec_csv.h"
#include "rec_reader.h"
#include "text_buf.h"
#include "timeutil.h"
#include "version.h"

using namespace rdc::rec;

namespace {

const char *TAG = "recorder";

constexpr const char *kRecDir = FS_BASE "/rec";
constexpr const char *kHistDir = FS_BASE "/hist";
constexpr const char *kLongOldPath = FS_BASE "/hist/long.bin"; // the one-file layout before the split
constexpr int64_t kLongRetryMs = 60000;    // after a failed long-history write
constexpr int64_t kLfsBlock = 4096;        // a LittleFS block: each long-history file takes one
constexpr size_t kMaxRecordings = 64;
constexpr size_t kRingSize = 128;          // 14 s at 9 readings a second (recording.md "Writing")
constexpr int64_t kReserveBytes = 256 * 1024;
constexpr size_t kWriterBuffer = 8192;     // RecWriter: >= kMinWriterBuffer (4 KB + a record)
constexpr int64_t kMinStartS = 60;         // POST start: 507 below 1 minute at this rate
constexpr int64_t kSessionMinS = 600;      // a session's recording: a note below 10 minutes
constexpr size_t kCoverPoints = 64;
constexpr uint32_t kStepsMs[] = {0, 1000, 2000, 5000, 10000, 30000, 60000};
// The recorder task writes the flash, so its stack is in internal RAM (the cache is off during a
// flash write). Its deepest path: RecSession::stop (two 160 B texts, a 512 B header on resume),
// LittleFS's append and fsync, cJSON for info.json. Of 6 KB, only 1.1 KB were left on the board
// after one short recording (0.1.9), so 8 KB; the high-water mark is logged.
constexpr uint32_t kTaskStack = 8192;
constexpr UBaseType_t kTaskPriority = 3;  // below httpd (5) and the psu task (10)
constexpr int64_t kLoopMs = 200;
constexpr int64_t kCoverRefreshMs = 60000;  // the running recording's cover curve

// The labels of the WS channels (psu_service.cpp kChannels), in reading order.
const char *const kLabels[kChannelCount] = {"Voltage",          "Current",      "Power",
                                            "Voltage setpoint", "Current setpoint", "Output on",
                                            "Input voltage",    "Internal temperature", "Probe temperature"};

// ---- the reading ring (psu task -> recorder task) ---------------------------------------------------

struct Reading {
    int64_t t_ms;
    float v[kChannelCount];
    uint16_t fresh; // bit c
};

portMUX_TYPE g_ring_mux = portMUX_INITIALIZER_UNLOCKED;
Reading *g_ring = nullptr; // PSRAM
size_t g_ring_head = 0, g_ring_len = 0;
std::atomic<uint32_t> g_ring_dropped{0}; // lost while the ring was full
TaskHandle_t g_task = nullptr;

// ---- sessions -----------------------------------------------------------------------------------------

std::atomic<uint32_t> g_session_seq[3];
std::atomic<bool> g_boot_charge_pending{false};

// ---- the published status (state.recording), under a spinlock -----------------------------------------

portMUX_TYPE g_status_mux = portMUX_INITIALIZER_UNLOCKED;
recorder_status_t g_status = {};

// ---- the recordings -------------------------------------------------------------------------------------

struct Meta {
    RecInfo info;
    int64_t part_len_ms[kMaxParts] = {};
    uint64_t part_bytes[kMaxParts] = {};
    uint64_t bytes = 0;
    int64_t duration_ms = 0;
    uint64_t gaps = 0;
    int64_t gap_ms = 0;
    uint64_t bad = 0;
    uint32_t markers = 0;
    float cover[kCoverPoints] = {};
    bool scanned = false; // the stats above are from the files
    int readers = 0;      // downloads in progress (a delete waits for them)
};

// The running recording's live statistics, published by the task after each loop (the API never
// touches the session: the task owns it and does its flash writes without the lock).
struct Live {
    uint64_t bytes = 0;
    int64_t duration_ms = 0;
    uint64_t gaps = 0;
    int64_t gap_ms = 0;
    uint32_t markers = 0;
    uint32_t dropped = 0;
    int64_t left_s = -1; // -1: not known (the flash's use is not known)
};

// RecLock guards the list, the published live statistics and the long history's RAM part. It is
// held only for copies, never across flash I/O, so the httpd task and the workers never wait on a
// flash write. The list is changed only by the recorder task (every change is one of its
// commands), so a scan the task runs without the lock cannot race a rename or a marker.
struct State {
    Meta list[kMaxRecordings];
    size_t count = 0;
    int running = -1; // index into list, or -1
    Live live;
    uint32_t running_seq = 0;
    bool tail_noted = false;
    LongHistory lh;
    bool lh_file = false; // the long history's files are all there (long_history_setup)
    const char *lh_why = "The long history is being set up. Try again in a moment.";
    int64_t lh_retry_at = 0; // a write failed: the next round not before this (ms since boot)
    LongFileWrite lh_plan[kLongQueue]; // one flush: the files to write (recorder task only)
    uint8_t lh_span[kLongFileBytes];   // one file's bytes being written (recorder task only)
    bool lh_seeded = false;
    int64_t lh_offset_ms = 0;
    uint32_t last_event_id = 0;
    uint32_t skip_until_event = 0;
};

StaticSemaphore_t g_mtx_buf;
SemaphoreHandle_t g_mtx = nullptr;
State *g_st = nullptr;            // PSRAM
RecSession *g_session = nullptr;  // PSRAM, with its writer buffer
bool g_ready = false;             // /data mounted and the state allocated
const char *g_unavailable = "Recording is not available: the controller's flash file system is not mounted.";

class RecLock {
 public:
    RecLock() { xSemaphoreTake(g_mtx, portMAX_DELAY); }
    ~RecLock() { xSemaphoreGive(g_mtx); }
    RecLock(const RecLock &) = delete;
    RecLock &operator=(const RecLock &) = delete;
};

int64_t now_ms() {
    return time_ms_since_boot();
}

int64_t unix_now() {
    return time_is_valid() ? time_unix_ms() : 0;
}

void dir_path(const char *id, char *out, size_t len) {
    snprintf(out, len, "%s/%s", kRecDir, id);
}

void part_path(const char *id, int k, char *out, size_t len) {
    snprintf(out, len, "%s/%s/p%d.rec", kRecDir, id, k);
}

void marks_path(const char *id, char *out, size_t len) {
    snprintf(out, len, "%s/%s/marks.bin", kRecDir, id);
}

uint32_t id_number(const char *id) {
    if (id == nullptr || id[0] != 'r' || id[1] < '1' || id[1] > '9') {
        return 0;
    }
    char *end = nullptr;
    const unsigned long n = strtoul(id + 1, &end, 10);
    return *end == '\0' && n < 1000000UL ? static_cast<uint32_t>(n) : 0;
}

Meta *find_locked(const char *id) {
    for (size_t k = 0; k < g_st->count; k++) {
        if (strcmp(g_st->list[k].info.id, id) == 0) {
            return &g_st->list[k];
        }
    }
    return nullptr;
}

// The flash's use: LittleFS finds it by walking its blocks (flash reads, some ms), so it is
// measured by the recorder task (an internal stack) every kSpaceRefreshMs and after each of its
// writes, and everyone else reads this copy. A task with a PSRAM stack must not read the flash.
constexpr int64_t kSpaceRefreshMs = 5000;
std::atomic<int64_t> g_fs_total{0}, g_fs_used{0};
std::atomic<bool> g_fs_known{false};

void measure_space() {
    size_t used = 0, total = 0;
    if (fs_usage(&used, &total)) {
        g_fs_total.store(static_cast<int64_t>(total));
        g_fs_used.store(static_cast<int64_t>(used));
        g_fs_known.store(true);
    }
}

bool space_known() {
    return g_fs_known.load();
}

// Only meaningful when space_known(): missing data is never 0, the callers say "not known".
int64_t free_for_recordings() {
    return g_fs_total.load() - g_fs_used.load() - kReserveBytes;
}

size_t utf8_chars(const char *s) {
    size_t n = 0;
    for (; *s != '\0'; s++) {
        if ((static_cast<unsigned char>(*s) & 0xC0) != 0x80) {
            n++;
        }
    }
    return n;
}

// ---- files ------------------------------------------------------------------------------------------------

// A byte source over a file (rec_reader.h).
class FileSource final : public ByteSource {
 public:
    explicit FileSource(const char *path) : f_(fopen(path, "rb")) {
        if (f_ != nullptr) {
            struct stat st;
            size_ = stat(path, &st) == 0 ? static_cast<uint64_t>(st.st_size) : 0;
        }
    }
    ~FileSource() {
        if (f_ != nullptr) {
            fclose(f_);
        }
    }
    FileSource(const FileSource &) = delete;
    FileSource &operator=(const FileSource &) = delete;
    bool ok() const { return f_ != nullptr; }
    size_t read_at(uint64_t offset, uint8_t *buf, size_t len) override {
        if (f_ == nullptr || offset >= size_) {
            return 0;
        }
        if (fseek(f_, static_cast<long>(offset), SEEK_SET) != 0) {
            return 0;
        }
        return fread(buf, 1, len, f_);
    }
    uint64_t size() override { return size_; }

 private:
    FILE *f_ = nullptr;
    uint64_t size_ = 0;
};

uint64_t file_size(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 ? static_cast<uint64_t>(st.st_size) : 0;
}

// Writes and syncs: one LittleFS commit per call.
bool write_file(const char *path, const char *mode, const void *data, size_t n, int *err) {
    FILE *f = fopen(path, mode);
    if (f == nullptr) {
        *err = errno;
        return false;
    }
    bool ok = n == 0 || fwrite(data, 1, n, f) == n;
    ok = ok && fflush(f) == 0 && fsync(fileno(f)) == 0;
    if (!ok) {
        *err = errno;
    }
    if (fclose(f) != 0 && ok) {
        *err = errno;
        ok = false;
    }
    return ok;
}

// Writes n bytes at offset and syncs; the file is exactly offset + n bytes afterwards (RecFiles::
// write_part): what lies after offset, the rest of a write that failed, is cut off first. An offset
// past the end is refused (EIO): LittleFS would fill the hole with zeros. At the end of the file,
// the normal case, this is an append: the same blocks as "ab", no rewrite in the middle. n = 0 only
// cuts. *grown: the change of the file's size when it worked. One LittleFS commit (the fsync).
bool write_at(const char *path, uint64_t offset, const void *data, size_t n, int *err, int64_t *grown) {
    const int fd = open(path, O_RDWR);
    if (fd < 0) {
        *err = errno;
        return false;
    }
    struct stat st = {};
    bool ok = fstat(fd, &st) == 0;
    if (ok && static_cast<uint64_t>(st.st_size) < offset) {
        errno = EIO;
        ok = false;
    }
    if (ok && static_cast<uint64_t>(st.st_size) > offset) {
        ok = ftruncate(fd, static_cast<off_t>(offset)) == 0;
    }
    ok = ok && lseek(fd, static_cast<off_t>(offset), SEEK_SET) == static_cast<off_t>(offset);
    const uint8_t *p = static_cast<const uint8_t *>(data);
    for (size_t done = 0; ok && done < n;) {
        const ssize_t w = write(fd, p + done, n - done);
        if (w <= 0) {
            if (w == 0) {
                errno = EIO;
            }
            ok = false;
        } else {
            done += static_cast<size_t>(w);
        }
    }
    ok = ok && fsync(fd) == 0;
    if (!ok) {
        *err = errno;
    }
    if (close(fd) != 0 && ok) {
        *err = errno;
        ok = false;
    }
    if (ok) {
        *grown = static_cast<int64_t>(offset + n) - static_cast<int64_t>(st.st_size);
    }
    return ok;
}

cJSON *info_json(const RecInfo &i) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "format", 1);
    cJSON_AddStringToObject(o, "id", i.id);
    cJSON_AddStringToObject(o, "name", i.name);
    cJSON_AddNumberToObject(o, "created_unix_ms", static_cast<double>(i.created_unix_ms));
    cJSON *ch = cJSON_AddArrayToObject(o, "channels");
    for (size_t k = 0; k < i.channel_count; k++) {
        cJSON_AddItemToArray(ch, cJSON_CreateString(channel_def(i.channels[k]).name));
    }
    cJSON_AddNumberToObject(o, "step_ms", i.step_ms);
    cJSON_AddStringToObject(o, "source", rec_source_key(i.source));
    if (i.source_name[0] != '\0') {
        cJSON_AddStringToObject(o, "source_name", i.source_name);
    } else {
        cJSON_AddNullToObject(o, "source_name");
    }
    if (i.max_duration_ms > 0) {
        cJSON_AddNumberToObject(o, "max_duration_s", static_cast<double>(i.max_duration_ms) / 1000.0);
    } else {
        cJSON_AddNullToObject(o, "max_duration_s");
    }
    cJSON_AddStringToObject(o, "state", i.recording ? "recording" : "done");
    if (const char *e = rec_end_key(i.end)) {
        cJSON_AddStringToObject(o, "end", e);
        cJSON_AddStringToObject(o, "end_text", i.end_text);
        cJSON_AddNumberToObject(o, "ended_unix_ms", static_cast<double>(i.ended_unix_ms));
    } else {
        cJSON_AddNullToObject(o, "end");
        cJSON_AddNullToObject(o, "end_text");
        cJSON_AddNullToObject(o, "ended_unix_ms");
    }
    cJSON *parts = cJSON_AddArrayToObject(o, "parts");
    for (size_t k = 0; k < i.part_count; k++) {
        cJSON *p = cJSON_CreateObject();
        cJSON_AddNumberToObject(p, "k", i.parts[k].k);
        cJSON_AddNumberToObject(p, "start_unix_ms", static_cast<double>(i.parts[k].start_unix_ms));
        cJSON_AddNumberToObject(p, "start_boot_ms", static_cast<double>(i.parts[k].start_boot_ms));
        if (i.parts[k].length_ms > 0) {
            cJSON_AddNumberToObject(p, "length_ms", static_cast<double>(i.parts[k].length_ms));
        }
        cJSON_AddItemToArray(parts, p);
    }
    cJSON_AddNumberToObject(o, "dropped_readings", i.dropped_readings);
    cJSON_AddNumberToObject(o, "markers_dropped", i.markers_dropped);
    return o;
}

int64_t num_i64(const cJSON *o, const char *key) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    return cJSON_IsNumber(v) ? static_cast<int64_t>(v->valuedouble) : 0;
}

// Lenient: a field that is missing or wrong gets its default; false only when the recording
// cannot be used at all (no channel, no part, a newer format).
bool info_from_json(const cJSON *o, RecInfo &i) {
    const cJSON *format = cJSON_GetObjectItemCaseSensitive(o, "format");
    if (!cJSON_IsObject(o) || (cJSON_IsNumber(format) && format->valuedouble > 1)) {
        return false;
    }
    i = RecInfo();
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, "id");
    if (!cJSON_IsString(v) || id_number(v->valuestring) == 0) {
        return false;
    }
    snprintf(i.id, sizeof(i.id), "%s", v->valuestring);
    v = cJSON_GetObjectItemCaseSensitive(o, "name");
    snprintf(i.name, sizeof(i.name), "%s", cJSON_IsString(v) ? v->valuestring : i.id);
    i.created_unix_ms = num_i64(o, "created_unix_ms");
    const cJSON *ch = cJSON_GetObjectItemCaseSensitive(o, "channels");
    const cJSON *c;
    cJSON_ArrayForEach(c, ch) {
        const int idx = cJSON_IsString(c) ? channel_index(c->valuestring) : -1;
        if (idx >= 0 && i.channel_count < kMaxChannels) {
            i.channels[i.channel_count++] = static_cast<uint8_t>(idx);
        }
    }
    i.step_ms = static_cast<uint32_t>(num_i64(o, "step_ms"));
    v = cJSON_GetObjectItemCaseSensitive(o, "source");
    if (!cJSON_IsString(v) || !parse_rec_source(v->valuestring, i.source)) {
        i.source = Source::manual;
    }
    v = cJSON_GetObjectItemCaseSensitive(o, "source_name");
    if (cJSON_IsString(v)) {
        snprintf(i.source_name, sizeof(i.source_name), "%s", v->valuestring);
    }
    v = cJSON_GetObjectItemCaseSensitive(o, "max_duration_s");
    i.max_duration_ms = cJSON_IsNumber(v) ? static_cast<int64_t>(v->valuedouble * 1000.0) : 0;
    v = cJSON_GetObjectItemCaseSensitive(o, "state");
    i.recording = cJSON_IsString(v) && strcmp(v->valuestring, "recording") == 0;
    v = cJSON_GetObjectItemCaseSensitive(o, "end");
    if (!cJSON_IsString(v) || !parse_rec_end(v->valuestring, i.end)) {
        i.end = RecEnd::none;
    }
    v = cJSON_GetObjectItemCaseSensitive(o, "end_text");
    if (cJSON_IsString(v)) {
        snprintf(i.end_text, sizeof(i.end_text), "%s", v->valuestring);
    }
    i.ended_unix_ms = num_i64(o, "ended_unix_ms");
    const cJSON *parts = cJSON_GetObjectItemCaseSensitive(o, "parts");
    cJSON_ArrayForEach(c, parts) {
        if (i.part_count >= kMaxParts) {
            break;
        }
        RecPart &p = i.parts[i.part_count++];
        p.k = static_cast<uint16_t>(num_i64(c, "k"));
        p.start_unix_ms = num_i64(c, "start_unix_ms");
        p.start_boot_ms = num_i64(c, "start_boot_ms");
        p.length_ms = num_i64(c, "length_ms");
        if (p.length_ms < 0) {
            p.length_ms = 0;
        }
    }
    i.dropped_readings = static_cast<uint32_t>(num_i64(o, "dropped_readings"));
    i.markers_dropped = static_cast<uint32_t>(num_i64(o, "markers_dropped"));
    return i.channel_count > 0 && i.part_count > 0;
}

// errno says why when it fails (ENOMEM without the text; else fs_write_atomic's).
bool write_info_file(const RecInfo &i) {
    cJSON *o = info_json(i);
    char *text = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (text == nullptr) {
        errno = ENOMEM;
        return false;
    }
    char path[64];
    snprintf(path, sizeof(path), "%s/%s/info.json", kRecDir, i.id);
    const bool ok = fs_write_atomic(path, text, strlen(text));
    cJSON_free(text);
    return ok;
}

// RecFiles on LittleFS. Used by the recorder task only (it writes the flash).
class FsFiles final : public RecFiles {
 public:
    bool write_info(const RecInfo &info) override {
        errno = 0;
        if (!write_info_file(info)) {
            err_ = errno != 0 ? errno : EIO; // the real reason (fs_write_atomic keeps errno)
            return false;
        }
        return true;
    }
    bool create_part(const RecInfo &info, uint16_t k, const uint8_t *header) override {
        char path[64];
        part_path(info.id, k, path, sizeof(path));
        return write_file(path, "wb", header, kHeaderSize, &err_);
    }
    bool write_part(const RecInfo &info, uint16_t k, uint64_t offset, const uint8_t *data, size_t n) override {
        char path[64];
        part_path(info.id, k, path, sizeof(path));
        int64_t grown = 0;
        const bool ok = write_at(path, offset, data, n, &err_, &grown);
        if (ok) {
            g_fs_used.fetch_add(grown); // until the next measurement
        }
        return ok;
    }
    uint64_t part_bytes(const RecInfo &info, uint16_t k) override {
        char path[64];
        part_path(info.id, k, path, sizeof(path));
        return file_size(path);
    }
    bool write_marker(const RecInfo &info, uint32_t index, const uint8_t *rec) override {
        char path[64];
        marks_path(info.id, path, sizeof(path));
        if (index == 0 && file_size(path) == 0) {
            // The first marker: marks.bin may not exist yet (open() without O_CREAT needs it).
            const bool ok = write_file(path, "wb", rec, kMarkerSize, &err_);
            if (ok) {
                g_fs_used.fetch_add(static_cast<int64_t>(kMarkerSize));
            }
            return ok;
        }
        int64_t grown = 0;
        const bool ok = write_at(path, static_cast<uint64_t>(index) * kMarkerSize, rec, kMarkerSize, &err_, &grown);
        if (ok) {
            g_fs_used.fetch_add(grown);
        }
        return ok;
    }
    // Unknown (not measured yet): no limit, so a recording never ends "full" for lack of a number.
    int64_t free_for_recordings() override { return space_known() ? ::free_for_recordings() : INT64_MAX / 4; }
    void event(uint8_t level, const char *name, const char *text) override {
        psu_service_event(level == 2 ? PSU_EV_ALARM : level == 1 ? PSU_EV_WARNING : PSU_EV_INFO, name, text);
    }
    const char *last_error() override {
        switch (err_) {
            case ENOSPC: return "no space left";
            case EIO: return "an input/output error";
            case ENOENT: return "a file is missing";
            case ENOMEM: return "out of memory";
            default: return strerror(err_);
        }
    }

 private:
    int err_ = 0;
};

FsFiles g_files;

// ---- statistics of a recording's files ------------------------------------------------------------------

// Reads every part (and marks.bin's size) into m: lengths, bytes, gaps, the cover curve. Reads
// the flash: the recorder task or a download worker (internal stacks).
void scan_meta(Meta &m) {
    ext_ptr<RecReader> r = ext_new<RecReader>();
    if (!r) {
        return;
    }
    m.bytes = 0;
    m.duration_ms = 0;
    m.gaps = 0;
    m.gap_ms = 0;
    m.bad = 0;
    for (size_t k = 0; k < kCoverPoints; k++) {
        m.cover[k] = NAN;
    }
    // The cover: the first part's curve, spread over the points by length (the parts are often
    // one; the others share the remaining points by their length).
    int64_t total = 0;
    for (size_t p = 0; p < m.info.part_count; p++) {
        char path[64];
        part_path(m.info.id, m.info.parts[p].k, path, sizeof(path));
        FileSource src(path);
        m.part_len_ms[p] = 0;
        m.part_bytes[p] = src.size();
        m.bytes += src.size();
        if (!src.ok() || !r->open(src)) {
            continue;
        }
        const PartStats st = scan_part(*r);
        m.part_len_ms[p] = st.length_ms;
        m.duration_ms += st.length_ms;
        m.gaps += st.gaps;
        m.gap_ms += st.gap_ms;
        m.bad += st.bad_records;
        total += st.length_ms;
    }
    size_t at = 0;
    for (size_t p = 0; p < m.info.part_count && at < kCoverPoints; p++) {
        size_t n = total > 0 ? static_cast<size_t>((m.part_len_ms[p] * static_cast<int64_t>(kCoverPoints) + total / 2) /
                                                   total)
                             : (p == 0 ? kCoverPoints : 0);
        if (p + 1 == m.info.part_count || at + n > kCoverPoints) {
            n = kCoverPoints - at;
        }
        if (n == 0) {
            continue;
        }
        char path[64];
        part_path(m.info.id, m.info.parts[p].k, path, sizeof(path));
        FileSource src(path);
        if (src.ok() && r->open(src)) {
            cover(*r, 0, m.cover + at, n);
        }
        at += n;
    }
    char path[64];
    marks_path(m.info.id, path, sizeof(path));
    m.markers = static_cast<uint32_t>(file_size(path) / kMarkerSize);
    m.bytes += file_size(path);
    m.scanned = true;
}

// ---- JSON -------------------------------------------------------------------------------------------------

void add_utc(cJSON *o, const char *key, int64_t unix_ms) {
    char iso[32];
    if (unix_ms > 0 && time_format_iso(unix_ms, iso, sizeof(iso))) {
        cJSON_AddStringToObject(o, key, iso);
    } else {
        cJSON_AddNullToObject(o, key);
    }
}

double round_to(double v, int decimals) {
    double m = 1.0;
    for (int k = 0; k < decimals; k++) {
        m *= 10.0;
    }
    return std::round(v * m) / m;
}

void add_float_or_null(cJSON *arr, float v, int decimals) {
    if (std::isfinite(v)) {
        cJSON_AddItemToArray(arr, cJSON_CreateNumber(round_to(v, decimals)));
    } else {
        cJSON_AddItemToArray(arr, cJSON_CreateNull());
    }
}

cJSON *channel_object(uint8_t idx) {
    const ChannelDef &d = channel_def(idx);
    cJSON *c = cJSON_CreateObject();
    cJSON_AddStringToObject(c, "name", d.name);
    cJSON_AddStringToObject(c, "unit", d.unit);
    cJSON_AddStringToObject(c, "label", kLabels[idx]);
    return c;
}

// <recording> (api.md). Caller holds the lock; m is a recording of the list.
cJSON *recording_json_locked(const Meta &m) {
    const RecInfo &i = m.info;
    const bool running = g_st->running >= 0 && &g_st->list[g_st->running] == &m;
    uint64_t bytes = m.bytes;
    int64_t duration = m.duration_ms;
    uint64_t gaps = m.gaps;
    int64_t gap_ms = m.gap_ms;
    uint32_t markers = m.markers;
    uint32_t dropped = i.dropped_readings;
    int64_t left = -1;
    if (running) {
        const Live &l = g_st->live;
        bytes = l.bytes;
        duration = l.duration_ms;
        gaps = l.gaps;
        gap_ms = l.gap_ms;
        markers = l.markers;
        dropped = l.dropped;
        left = l.left_s;
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "id", i.id);
    cJSON_AddStringToObject(o, "name", i.name);
    cJSON_AddStringToObject(o, "state", running ? "recording" : "done");
    cJSON_AddStringToObject(o, "source", rec_source_key(i.source));
    if (i.source_name[0] != '\0') {
        cJSON_AddStringToObject(o, "source_name", i.source_name);
    } else {
        cJSON_AddNullToObject(o, "source_name");
    }
    cJSON *ch = cJSON_AddArrayToObject(o, "channels");
    for (size_t k = 0; k < i.channel_count; k++) {
        cJSON_AddItemToArray(ch, channel_object(i.channels[k]));
    }
    cJSON_AddNumberToObject(o, "step_s", static_cast<double>(i.step_ms) / 1000.0);
    add_utc(o, "started_utc", i.part_count > 0 && i.parts[0].start_unix_ms > 0 ? i.parts[0].start_unix_ms
                                                                                : i.created_unix_ms);
    // Before the boot scan has read a recording's files its numbers are not known: null, never 0.
    const bool known = running || m.scanned;
    auto num = [&](const char *key, double v) {
        if (known) {
            cJSON_AddNumberToObject(o, key, v);
        } else {
            cJSON_AddNullToObject(o, key);
        }
    };
    num("duration_s", round_to(static_cast<double>(duration) / 1000.0, 1));
    num("bytes", static_cast<double>(bytes));
    cJSON_AddNumberToObject(o, "parts", i.part_count);
    num("gaps", static_cast<double>(gaps));
    num("gap_s", round_to(static_cast<double>(gap_ms) / 1000.0, 1));
    num("bad_records", running ? 0.0 : static_cast<double>(m.bad));
    cJSON_AddNumberToObject(o, "dropped_readings", dropped);
    num("markers", markers);
    if (!running && rec_end_key(i.end) != nullptr) {
        cJSON_AddStringToObject(o, "end", rec_end_key(i.end));
        cJSON_AddStringToObject(o, "text", i.end_text);
    } else {
        cJSON_AddNullToObject(o, "end");
        char text[120];
        rdc::TextBuf t(text, sizeof(text));
        t.s("Recording: ").dur_ms(duration).s(", ");
        if (bytes < 1024 * 1024) {
            t.i(static_cast<long long>((bytes + 512) / 1024)).s(" KB.");
        } else {
            t.f(static_cast<float>(static_cast<double>(bytes) / 1048576.0), 1).s(" MB.");
        }
        cJSON_AddStringToObject(o, "text", text);
    }
    if (i.max_duration_ms > 0) {
        cJSON_AddNumberToObject(o, "max_duration_s", static_cast<double>(i.max_duration_ms) / 1000.0);
    } else {
        cJSON_AddNullToObject(o, "max_duration_s");
    }
    if (running && left >= 0) {
        cJSON_AddNumberToObject(o, "left_s", static_cast<double>(left));
    } else {
        cJSON_AddNullToObject(o, "left_s");
    }
    cJSON *cv = cJSON_AddArrayToObject(o, "cover");
    const int dec = i.channel_count > 0 ? channel_def(i.channels[0]).decimals : 3;
    for (size_t k = 0; k < kCoverPoints; k++) {
        add_float_or_null(cv, m.scanned ? m.cover[k] : NAN, dec);
    }
    return o;
}

// The flash the long history's files take (one block each); 0 while none are made.
std::atomic<int64_t> g_lh_bytes{0};

int64_t long_history_bytes() {
    return g_lh_bytes.load();
}

cJSON *space_json() {
    const size_t used = static_cast<size_t>(g_fs_used.load()), total = static_cast<size_t>(g_fs_total.load());
    cJSON *o = cJSON_CreateObject();
    if (!space_known()) { // not measured yet: null, never 0
        cJSON_AddNullToObject(o, "total");
        cJSON_AddNullToObject(o, "used");
        cJSON_AddNumberToObject(o, "reserve", kReserveBytes);
        cJSON_AddNullToObject(o, "free_for_recordings");
        cJSON_AddNumberToObject(o, "long_history", static_cast<double>(long_history_bytes()));
        return o;
    }
    const int64_t free = static_cast<int64_t>(total) - static_cast<int64_t>(used) - kReserveBytes;
    cJSON_AddNumberToObject(o, "total", static_cast<double>(total));
    cJSON_AddNumberToObject(o, "used", static_cast<double>(used));
    cJSON_AddNumberToObject(o, "reserve", kReserveBytes);
    cJSON_AddNumberToObject(o, "free_for_recordings", static_cast<double>(free > 0 ? free : 0));
    cJSON_AddNumberToObject(o, "long_history", static_cast<double>(long_history_bytes()));
    return o;
}

// ---- commands from the API to the task -------------------------------------------------------------------

enum class CmdKind : uint8_t { none, start, stop, note, rename, remove, marker_at, save, flush_reboot };

// A command for the recorder task, which does every flash write of the recordings. Each command
// has its own storage and two owners (the caller and the task): a caller that gave up waiting
// drops its reference, and the task's late completion goes into this command only, never into the
// next one (no shared slot to be reused). Allocated in PSRAM.
struct Cmd {
    CmdKind kind = CmdKind::none;
    RecInfo info;                         // start: the settings; the task fills info.id
    char id[12] = "";                     // rename, remove, note, marker_at, save
    char text[kRecNameBytes > kMarkerTextSize + 1 ? kRecNameBytes : kMarkerTextSize + 1] = ""; // note, rename
    double t_s = 0;                       // marker_at
    uint32_t session_seq = 0;
    uint32_t events_from = 0;             // start: markers from the events after this id
    int status = 0;                       // the answer
    char err[200] = "";
    SemaphoreHandle_t done = nullptr;     // given by the task when it ran
    std::atomic<int> refs{2};
};

QueueHandle_t g_cmds = nullptr; // Cmd*, to the task
Cmd *g_flush_cmd = nullptr;     // the reboot flush (preallocated)

Cmd *cmd_new(CmdKind kind) {
    void *mem = mem_calloc_ext(1, sizeof(Cmd));
    if (mem == nullptr) {
        return nullptr;
    }
    Cmd *c = new (mem) Cmd();
    c->kind = kind;
    c->done = xSemaphoreCreateBinary();
    if (c->done == nullptr) {
        c->~Cmd();
        free(mem);
        return nullptr;
    }
    return c;
}

void cmd_release(Cmd *c) {
    if (c != nullptr && c->refs.fetch_sub(1) == 1) {
        vSemaphoreDelete(c->done);
        c->~Cmd();
        free(c);
    }
}

// Hands c to the task and waits. 0 when it ran (c->status, c->err hold the answer); the caller
// releases c either way. Never call it from the httpd task: it waits on flash writes.
bool cmd_run(Cmd *c, uint32_t timeout_ms) {
    if (g_task == nullptr || g_cmds == nullptr || xQueueSend(g_cmds, &c, 0) != pdTRUE) {
        cmd_release(c); // the task's reference: it never got it
        c->status = 503;
        snprintf(c->err, sizeof(c->err), "The recorder is busy. Try again in a moment.");
        return false;
    }
    xTaskNotifyGive(g_task);
    if (xSemaphoreTake(c->done, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        c->status = 503;
        snprintf(c->err, sizeof(c->err), "The recorder is busy writing. Try again in a moment.");
        return false;
    }
    return true;
}

// Runs a command from a worker and copies its answer: the status (err holds the sentence).
int exec_cmd(Cmd *c, uint32_t timeout_ms, char *err, size_t len) {
    if (c == nullptr) {
        snprintf(err, len, "Out of memory.");
        return 500;
    }
    cmd_run(c, timeout_ms);
    const int st = c->status;
    if (st != 200 && err != nullptr) {
        snprintf(err, len, "%s", c->err);
    }
    return st;
}

// ---- the task: starting and ending ---------------------------------------------------------------------
//
// Everything here runs on the recorder task. The session (g_session) is the task's alone; the
// lock is taken only to read or publish the list and the live statistics, never across flash I/O.

PartHeader header_template() {
    PartHeader h;
    char devid[24];
    device_id_str(devid, sizeof(devid));
    set_text(h.device_id, devid);
    set_text(h.firmware, FIRMWARE_VERSION);
    set_text(h.model, "");
    return h;
}

// The highest id number in use: the list, and directories without a readable info.json (flash
// I/O: no lock held).
uint32_t next_id_number() {
    uint32_t best = 0;
    {
        RecLock lock;
        for (size_t k = 0; k < g_st->count; k++) {
            const uint32_t n = id_number(g_st->list[k].info.id);
            best = n > best ? n : best;
        }
    }
    if (DIR *d = opendir(kRecDir)) {
        while (const struct dirent *e = readdir(d)) {
            const uint32_t n = id_number(e->d_name);
            best = n > best ? n : best;
        }
        closedir(d);
    }
    return best + 1;
}

void publish_live_locked() {
    Live &l = g_st->live;
    if (!g_session->active()) {
        l = Live();
        return;
    }
    l.bytes = g_session->bytes();
    l.duration_ms = g_session->duration_ms();
    l.gaps = g_session->gaps();
    l.gap_ms = g_session->gap_ms();
    l.markers = g_session->markers();
    l.dropped = g_session->dropped_readings();
    l.left_s = space_known() ? g_session->left_s(free_for_recordings()) : -1;
}

void publish_status() {
    recorder_status_t s = {};
    if (g_session->active()) {
        const RecInfo &i = g_session->info();
        s.active = true;
        snprintf(s.id, sizeof(s.id), "%s", i.id);
        snprintf(s.name, sizeof(s.name), "%s", i.name);
        s.source = static_cast<int>(i.source);
        s.elapsed_s = static_cast<double>(g_session->elapsed_ms(now_ms())) / 1000.0; // the time recorded
        s.bytes = g_session->bytes();
        s.left_s = space_known() ? g_session->left_s(free_for_recordings()) : -1;
        s.step_s = static_cast<double>(i.step_ms) / 1000.0;
    }
    taskENTER_CRITICAL(&g_status_mux);
    g_status = s;
    taskEXIT_CRITICAL(&g_status_mux);
    RecLock lock;
    publish_live_locked();
}

uint32_t oldest_event_id() {
    // The first event the RAM ring still holds: at boot, the events before the recorder started
    // (a charge's resume decision) become markers too.
    uint32_t last = 0;
    rdc::Event e;
    if (psu_service_events_since(0, &e, 1, &last) == 1) {
        return e.id - 1;
    }
    return last;
}

uint32_t newest_event_id() {
    uint32_t last = 0;
    psu_service_events_since(UINT32_MAX - 1, nullptr, 0, &last);
    return last;
}

// Task: a new recording (Cmd start).
void do_start(Cmd &c) {
    if (g_session->active()) {
        c.status = 409;
        snprintf(c.err, sizeof(c.err), "A recording is already running. Stop it first.");
        return;
    }
    {
        RecLock lock;
        if (g_st->count >= kMaxRecordings) {
            c.status = 409;
            snprintf(c.err, sizeof(c.err), "There are %u recordings, the most the controller keeps. Delete one first.",
                     static_cast<unsigned>(kMaxRecordings));
            return;
        }
    }
    // The events from the session's start on (a charge's first phase comes before this command).
    const uint32_t events_from = c.events_from;
    const uint32_t n = next_id_number();
    RecInfo &info = c.info; // in PSRAM (the command): not a copy on this task's stack
    snprintf(info.id, sizeof(info.id), "r%lu", static_cast<unsigned long>(n));
    if (info.name[0] == '\0') {
        const int64_t u = unix_now();
        if (u > 0) {
            const time_t t = static_cast<time_t>(u / 1000);
            struct tm tm;
            gmtime_r(&t, &tm);
            snprintf(info.name, sizeof(info.name), "Recording %04d-%02d-%02d %02d:%02d", tm.tm_year + 1900,
                     tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min);
        } else {
            snprintf(info.name, sizeof(info.name), "Recording %lu", static_cast<unsigned long>(n));
        }
    }
    char dir[48];
    dir_path(info.id, dir, sizeof(dir));
    if (mkdir(dir, 0775) != 0 && errno != EEXIST) {
        c.status = 500;
        snprintf(c.err, sizeof(c.err), "The recording could not be created on the flash.");
        return;
    }
    if (!g_session->start(g_files, info, header_template(), now_ms(), unix_now(), c.err, sizeof(c.err))) {
        c.status = 500;
        return;
    }
    RecLock lock;
    Meta &m = g_st->list[g_st->count];
    m.~Meta();
    new (&m) Meta();
    m.info = g_session->info();
    m.scanned = true; // nothing to read yet; the cover comes at the end
    for (size_t k = 0; k < kCoverPoints; k++) {
        m.cover[k] = NAN;
    }
    g_st->running = static_cast<int>(g_st->count);
    g_st->count++;
    g_st->running_seq = c.session_seq;
    g_st->tail_noted = false;
    g_st->last_event_id = events_from;
    publish_live_locked();
    c.status = 200;
}

// Reads a recording's files (no lock held), then publishes the statistics and the cover into its
// list entry: only those, never the info, so a rename is never reverted. The list changes only on
// this task, so the entry cannot change meanwhile; the id is checked all the same.
void scan_and_publish(const char *id) {
    ext_ptr<Meta> tmp = ext_new<Meta>();
    if (!tmp) {
        return;
    }
    {
        RecLock lock;
        const Meta *m = find_locked(id);
        if (m == nullptr) {
            return;
        }
        *tmp = *m;
    }
    scan_meta(*tmp);
    RecLock lock;
    Meta *m = find_locked(id);
    if (m == nullptr) {
        return;
    }
    memcpy(m->part_len_ms, tmp->part_len_ms, sizeof(m->part_len_ms));
    memcpy(m->part_bytes, tmp->part_bytes, sizeof(m->part_bytes));
    m->bytes = tmp->bytes;
    m->duration_ms = tmp->duration_ms;
    m->gaps = tmp->gaps;
    m->gap_ms = tmp->gap_ms;
    m->bad = tmp->bad;
    m->markers = tmp->markers;
    memcpy(m->cover, tmp->cover, sizeof(m->cover));
    m->scanned = true;
}

// Task: the running recording ended. Its entry gets the session's final counts at once, then the
// files are read (without the lock) for the cover curve.
void finish_running() {
    char id[12];
    {
        RecLock lock;
        if (g_st->running < 0) {
            return;
        }
        Meta &m = g_st->list[g_st->running];
        m.info = g_session->info();
        m.bytes = g_session->bytes();
        m.duration_ms = g_session->duration_ms();
        m.gaps = g_session->gaps();
        m.gap_ms = g_session->gap_ms();
        m.markers = g_session->markers();
        snprintf(id, sizeof(id), "%s", m.info.id);
        g_st->running = -1;
        publish_live_locked();
    }
    scan_and_publish(id);
}

void do_stop() {
    if (g_session->active()) {
        g_session->stop(g_files, RecEnd::stopped, "Stopped.", now_ms(), unix_now());
    }
    finish_running();
}

// Task: rename (the running one through its session, which owns its info.json).
void do_rename(Cmd &c) {
    ext_ptr<RecInfo> info = ext_new<RecInfo>();
    if (!info) {
        c.status = 500;
        snprintf(c.err, sizeof(c.err), "Out of memory.");
        return;
    }
    bool running = false;
    {
        RecLock lock;
        Meta *m = find_locked(c.id);
        if (m == nullptr) {
            c.status = 404;
            snprintf(c.err, sizeof(c.err), "There is no recording with this id.");
            return;
        }
        running = g_st->running >= 0 && &g_st->list[g_st->running] == m;
        *info = m->info;
    }
    bool ok;
    if (running) {
        g_session->rename(c.text);
        ok = g_files.write_info(g_session->info());
        *info = g_session->info();
    } else {
        snprintf(info->name, sizeof(info->name), "%.192s", c.text); // checked by the caller: at most 48 characters
        ok = write_info_file(*info);
    }
    if (!ok) {
        c.status = 500;
        snprintf(c.err, sizeof(c.err), "The new name could not be written to the flash.");
        return;
    }
    RecLock lock;
    if (Meta *m = find_locked(c.id)) {
        snprintf(m->info.name, sizeof(m->info.name), "%s", info->name);
    }
}

// Task: delete a finished recording (409 while it runs or is downloaded: api.md).
void do_remove(Cmd &c) {
    ext_ptr<RecInfo> info = ext_new<RecInfo>();
    if (!info) {
        c.status = 500;
        snprintf(c.err, sizeof(c.err), "Out of memory.");
        return;
    }
    {
        RecLock lock;
        Meta *m = find_locked(c.id);
        if (m == nullptr) {
            c.status = 404;
            snprintf(c.err, sizeof(c.err), "There is no recording with this id.");
            return;
        }
        if (g_st->running >= 0 && &g_st->list[g_st->running] == m) {
            c.status = 409;
            snprintf(c.err, sizeof(c.err), "Stop the recording first.");
            return;
        }
        if (m->readers > 0) {
            c.status = 409;
            snprintf(c.err, sizeof(c.err), "The recording is being downloaded. Try again when that is done.");
            return;
        }
        *info = m->info;
        // Out of the list first: no new download can start on files that are going.
        const size_t k = static_cast<size_t>(m - g_st->list);
        for (size_t j = k + 1; j < g_st->count; j++) {
            g_st->list[j - 1] = g_st->list[j];
        }
        g_st->count--;
        if (g_st->running > static_cast<int>(k)) {
            g_st->running--;
        }
    }
    char dir[48];
    dir_path(info->id, dir, sizeof(dir));
    if (DIR *d = opendir(dir)) {
        while (const struct dirent *e = readdir(d)) {
            if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) {
                char file[96];
                snprintf(file, sizeof(file), "%s/%.20s", dir, e->d_name);
                remove(file);
            }
        }
        closedir(d);
    }
    if (rmdir(dir) != 0) {
        ESP_LOGW(TAG, "%s: the directory could not be removed (its files are gone)", info->id);
    }
    measure_space();
}

// The recording time line: each part's t0 (ms from the recording's start), from the meta.
void part_t0s(const Meta &m, int64_t *t0) {
    int64_t prev_t0 = 0, prev_len = 0;
    for (size_t p = 0; p < m.info.part_count; p++) {
        t0[p] = part_t0_ms(p == 0, m.info.parts[0].start_unix_ms, m.info.parts[p].start_unix_ms, prev_t0, prev_len);
        prev_t0 = t0[p];
        // the running length saved at a clean reboot (its last step may be only partly filled),
        // else the file's extent: the next part is never placed later than it began
        prev_len = part_ran_ms(m.info.parts[p], m.part_len_ms[p]);
    }
}

// Task: a note at a time inside a finished recording.
void do_marker_at(Cmd &c) {
    ext_ptr<Meta> m = ext_new<Meta>();
    if (!m) {
        c.status = 500;
        snprintf(c.err, sizeof(c.err), "Out of memory.");
        return;
    }
    {
        RecLock lock;
        const Meta *found = find_locked(c.id);
        if (found == nullptr) {
            c.status = 404;
            snprintf(c.err, sizeof(c.err), "There is no recording with this id.");
            return;
        }
        if (g_st->running >= 0 && &g_st->list[g_st->running] == found) {
            c.status = 409;
            snprintf(c.err, sizeof(c.err), "A note with a time goes into a finished recording; this one is still running.");
            return;
        }
        *m = *found;
    }
    char path[64];
    marks_path(c.id, path, sizeof(path));
    // The cap from the file itself (cheap), also before the boot scan counted it.
    if (file_size(path) / kMarkerSize >= kMaxMarkers) {
        c.status = 409;
        snprintf(c.err, sizeof(c.err), "The recording has 1,000 markers, the most it keeps.");
        return;
    }
    // The space rule holds for notes too: a client must not fill the flash with them.
    if (!space_known() || free_for_recordings() < static_cast<int64_t>(kMarkerSize) + kFullMarginBytes) {
        c.status = 507;
        snprintf(c.err, sizeof(c.err), "The flash is full: the note was not saved. Delete old recordings to make room.");
        return;
    }
    int64_t t0[kMaxParts];
    part_t0s(*m, t0);
    const int64_t t = static_cast<int64_t>(c.t_s * 1000.0); // range-checked by the caller
    size_t p = 0;
    while (p + 1 < m->info.part_count && t >= t0[p + 1]) {
        p++;
    }
    Marker mk;
    mk.part = m->info.parts[p].k;
    mk.kind = MarkerKind::note;
    const int64_t rel = t - t0[p];
    mk.t_ms = rel < 0 ? 0 : rel > 0xFFFFFFFFLL ? 0xFFFFFFFFu : static_cast<uint32_t>(rel);
    set_text(mk.text, c.text);
    uint8_t rec[kMarkerSize];
    encode_marker(mk, rec);
    // After the last whole marker: a torn one at the end (a power cut) is overwritten, never
    // followed, so marks.bin stays in steps of kMarkerSize.
    int e = 0;
    const uint64_t at = file_size(path) / kMarkerSize * kMarkerSize;
    int64_t grown = 0;
    if (!(at == 0 ? write_file(path, "wb", rec, sizeof(rec), &e) : write_at(path, at, rec, sizeof(rec), &e, &grown))) {
        c.status = 500;
        snprintf(c.err, sizeof(c.err), "The note could not be written to the flash.");
        return;
    }
    g_fs_used.fetch_add(at == 0 ? static_cast<int64_t>(kMarkerSize) : grown);
    RecLock lock;
    if (Meta *found = find_locked(c.id)) {
        found->markers++;
    }
}

// ---- the task: the boot continuation ----------------------------------------------------------------------

void resume_at_boot() {
    ext_ptr<Meta> m = ext_new<Meta>();
    ext_ptr<RecInfo> older = ext_new<RecInfo>();
    if (!m || !older) {
        return;
    }
    int idx = -1;
    {
        RecLock lock;
        for (size_t k = 0; k < g_st->count; k++) {
            if (g_st->list[k].info.recording) {
                idx = static_cast<int>(k);
            }
        }
        if (idx < 0) {
            return;
        }
        *m = g_st->list[idx];
    }
    // Only one recording runs at a time; an older one still marked "recording" ends here.
    for (size_t k = 0;; k++) {
        bool found = false;
        {
            RecLock lock;
            if (k >= g_st->count) {
                break;
            }
            Meta &e = g_st->list[k];
            if (static_cast<int>(k) != idx && e.info.recording) {
                e.info.recording = false;
                e.info.end = RecEnd::stopped;
                snprintf(e.info.end_text, sizeof(e.info.end_text), "Stopped.");
                *older = e.info;
                found = true;
            }
        }
        if (found) {
            write_info_file(*older);
        }
    }
    ClosedParts closed;
    for (size_t p = 0; p < m->info.part_count; p++) {
        closed.bytes += m->part_bytes[p];
        closed.length_ms += m->part_len_ms[p];
        // The time each part ran: info.json's length after a clean end or reboot, else the file's.
        closed.elapsed_ms += part_ran_ms(m->info.parts[p], m->part_len_ms[p]);
    }
    closed.gaps = m->gaps;
    closed.gap_ms = m->gap_ms;
    closed.bad_records = m->bad;
    closed.markers = m->markers;
    const RecPart &last = m->info.parts[m->info.part_count - 1];
    const int64_t prev_end =
        last.start_unix_ms > 0 ? last.start_unix_ms + part_ran_ms(last, m->part_len_ms[m->info.part_count - 1]) : 0;
    bool alive = true;
    if (m->info.source == Source::run) {
        alive = false; // runs never resume
    } else if (m->info.source == Source::charge) {
        alive = g_boot_charge_pending.load() && g_session_seq[1].load() == 0;
    }
    const uint32_t from = oldest_event_id();
    const bool going = g_session->resume(g_files, m->info, header_template(), closed, now_ms(), unix_now(), prev_end,
                                         alive);
    // After resume(): its own recording_resumed marker is not taken twice from the ring.
    const uint32_t after = newest_event_id();
    {
        RecLock lock;
        g_st->last_event_id = going ? from : after;
        g_st->skip_until_event = after; // the recording_resumed that resume() wrote itself
        g_st->running_seq = 0;
        g_st->tail_noted = !alive;
        if (Meta *e = find_locked(m->info.id)) {
            e->info = g_session->info();
            if (going) {
                g_st->running = static_cast<int>(e - g_st->list);
                publish_live_locked();
            }
        }
    }
    if (!going) {
        scan_and_publish(m->info.id);
    }
}

// ---- the task: the long history ---------------------------------------------------------------------------
//
// One header file and one file per 78 slots of each tier (rec_format.h, recording-format.md): a
// file of at most 4,056 B is one LittleFS block, so rewriting a slot in place rewrites that block
// only (LittleFS copies everything after a write position to new blocks). A 10-min flush touches
// two or three files: two or three block erases, 300 to 430 a day.

void long_path(LongTier t, uint32_t file, char *out, size_t len) {
    char name[16];
    long_file_name(t, file, name, sizeof(name));
    snprintf(out, len, "%s/%s", kHistDir, name);
}

void long_header_path(char *out, size_t len) {
    snprintf(out, len, "%s/%s", kHistDir, kLongHeaderName);
}

// A file of `size` zero bytes (the header file: its bytes), synced.
bool make_long_file(const char *path, size_t size, const uint8_t *header) {
    FILE *f = fopen(path, "wb");
    if (f == nullptr) {
        return false;
    }
    uint8_t *zero = static_cast<uint8_t *>(mem_calloc_ext(1, kLongFileBytes));
    bool ok = zero != nullptr && size <= kLongFileBytes;
    if (ok) {
        ok = fwrite(header != nullptr ? header : zero, 1, size, f) == size;
    }
    ok = ok && fflush(f) == 0 && fsync(fileno(f)) == 0;
    ok = fclose(f) == 0 && ok;
    free(zero);
    if (!ok) {
        remove(path);
    }
    return ok;
}

// At every start (the recorder task): the files that are missing or have the wrong size are made,
// but only when the flash has room for them beyond the reserve; otherwise the long history is off
// until the next start (GET /api/history/long answers 503). Never blocks the boot: the task does
// it. The old one-file layout (/data/hist/long.bin, development data) is deleted.
void long_history_setup() {
    mkdir(kHistDir, 0775);
    struct stat st;
    if (stat(kLongOldPath, &st) == 0) {
        remove(kLongOldPath);
        ESP_LOGI(TAG, "%s (the old one-file long history) deleted", kLongOldPath);
    }
    char path[48];
    // Which files are there with their size (the header also with a good CRC).
    bool header_ok = false;
    long_header_path(path, sizeof(path));
    uint8_t *hdr = g_st->lh_span; // 512 B of the PSRAM span buffer, not on this task's stack
    if (file_size(path) == kLongHeaderSize) {
        FileSource src(path);
        header_ok = src.read_at(0, hdr, kLongHeaderSize) == kLongHeaderSize &&
                    decode_long_header(hdr, kLongHeaderSize, nullptr, 0);
    }
    uint32_t missing = header_ok ? 0 : 1;
    for (int t = 0; t < 2; t++) {
        const LongTier tier = t == 0 ? LongTier::fine : LongTier::coarse;
        for (uint32_t k = 0; k < long_files(tier); k++) {
            long_path(tier, k, path, sizeof(path));
            missing += file_size(path) == long_file_bytes(tier, k) ? 0 : 1;
        }
    }
    const int64_t all = static_cast<int64_t>(kLongFiles) * kLfsBlock;
    if (missing > 0) {
        // The room: one block per file to make, beyond the reserve that the other files keep.
        size_t used = 0, total = 0;
        const int64_t need = static_cast<int64_t>(missing) * kLfsBlock + kReserveBytes;
        const bool known = fs_usage(&used, &total);
        const int64_t free_bytes = static_cast<int64_t>(total) - static_cast<int64_t>(used);
        if (!known || free_bytes < need) {
            ESP_LOGW(TAG, "long history: %u files to make need %lld KB with the reserve, %s: no long history until the "
                          "next start",
                     static_cast<unsigned>(missing), static_cast<long long>(need / 1024),
                     known ? "the flash has less free" : "the flash's use is not known");
            g_lh_bytes.store(static_cast<int64_t>(kLongFiles - missing) * kLfsBlock);
            RecLock lock;
            g_st->lh_file = false;
            g_st->lh_why = "The long history is off: the flash had too little free space when the controller "
                           "started (it needs about 376 KB beyond the 256 KB reserve). Delete old recordings; it is "
                           "set up at the next start.";
            return;
        }
        bool ok = true;
        if (!header_ok) {
            encode_long_header(hdr);
            long_header_path(path, sizeof(path));
            ok = make_long_file(path, kLongHeaderSize, hdr);
        }
        for (int t = 0; t < 2 && ok; t++) {
            const LongTier tier = t == 0 ? LongTier::fine : LongTier::coarse;
            for (uint32_t k = 0; k < long_files(tier) && ok; k++) {
                long_path(tier, k, path, sizeof(path));
                if (file_size(path) != long_file_bytes(tier, k)) {
                    ok = make_long_file(path, long_file_bytes(tier, k), nullptr);
                }
            }
        }
        measure_space();
        if (!ok) {
            ESP_LOGW(TAG, "long history: %s could not be made (errno %d): no long history until the next start", path,
                     errno);
            g_lh_bytes.store(all); // about: some of them are made
            RecLock lock;
            g_st->lh_file = false;
            g_st->lh_why = "The long history is off: its files could not be made on the flash. It is tried again at "
                           "the next start.";
            return;
        }
        ESP_LOGI(TAG, "long history: %u files made (%lld KB)", static_cast<unsigned>(missing),
                 static_cast<long long>(static_cast<int64_t>(missing) * kLfsBlock / 1024));
    }
    g_lh_bytes.store(all);
    RecLock lock;
    g_st->lh_file = true;
}

// Writes one file's share of a flush: one write and one fsync, so one block erase. The span is
// read first when the pending records do not cover it (a minute without readings in between).
bool write_long_file(const LongFileWrite &w) {
    char path[48];
    long_path(w.tier, w.file, path, sizeof(path));
    FILE *f = fopen(path, "r+b");
    if (f == nullptr) {
        return false;
    }
    setvbuf(f, nullptr, _IONBF, 0); // one LittleFS write for the span, no stdio pieces
    uint8_t *span = g_st->lh_span;
    const size_t n = static_cast<size_t>(w.end - w.begin);
    bool ok = n <= sizeof(g_st->lh_span);
    if (ok && w.read_first) {
        ok = fseek(f, static_cast<long>(w.begin), SEEK_SET) == 0 && fread(span, 1, n, f) == n;
    }
    if (ok) {
        RecLock lock;
        g_st->lh.fill(w, span);
    }
    ok = ok && fseek(f, static_cast<long>(w.begin), SEEK_SET) == 0 && fwrite(span, 1, n, f) == n;
    ok = ok && fflush(f) == 0 && fsync(fileno(f)) == 0;
    ok = fclose(f) == 0 && ok;
    return ok;
}

// Writes the queued records (the recorder task; it alone changes the queue, and readers copy the
// LongHistory under the lock, so the queue is changed under the lock). Each file touched is
// written once; its records leave the queue only once its write is synced. A failure keeps them
// for the next round, not before kLongRetryMs (the queue counts what overflows). force: also when
// not due, and without the wait (a clean reboot).
void long_history_write(bool force) {
    if (!g_st->lh_file || (!force && now_ms() < g_st->lh_retry_at)) {
        return;
    }
    size_t files;
    {
        RecLock lock;
        if (!force && !g_st->lh.due()) {
            return;
        }
        files = g_st->lh.plan_flush(g_st->lh_plan, kLongQueue);
    }
    bool failed = false;
    for (size_t k = 0; k < files; k++) {
        const LongFileWrite &w = g_st->lh_plan[k];
        if (write_long_file(w)) {
            RecLock lock;
            g_st->lh.consume_file(w.tier, w.file);
        } else {
            failed = true;
        }
    }
    if (failed) {
        g_st->lh_retry_at = now_ms() + kLongRetryMs;
        ESP_LOGW(TAG, "long history: a write failed (errno %d); tried again in %lld s", errno,
                 static_cast<long long>(kLongRetryMs / 1000));
    }
}

// The long history's files for LongCursor (a download worker: an internal stack).
class FsLongSource final : public LongSource {
 public:
    size_t read(LongTier tier, uint32_t file, uint32_t offset, uint8_t *buf, size_t len) override {
        char path[48];
        long_path(tier, file, path, sizeof(path));
        FILE *f = fopen(path, "rb");
        if (f == nullptr) {
            return 0;
        }
        size_t n = 0;
        if (fseek(f, static_cast<long>(offset), SEEK_SET) == 0) {
            n = fread(buf, 1, len, f);
        }
        fclose(f);
        return n;
    }
};

// The slot's 52 bytes from its file.
bool read_long_slot(LongTier t, uint32_t unix_minute, uint8_t *out) {
    const LongPos p = long_pos(t, unix_minute);
    char path[48];
    long_path(t, p.file, path, sizeof(path));
    FileSource src(path);
    return src.read_at(p.offset, out, kLongRecordSize) == kLongRecordSize;
}

// The clock: the long history keys its buckets by Unix minute.
void long_history_clock() {
    if (!time_is_valid()) {
        return;
    }
    const int64_t offset = time_unix_ms() - now_ms();
    uint32_t m = 0;
    bool seed = false;
    {
        RecLock lock;
        if (!g_st->lh.clock_set() || std::llabs(offset - g_st->lh_offset_ms) > 2000) {
            g_st->lh.set_clock(offset);
            g_st->lh_offset_ms = offset;
        }
        seed = !g_st->lh_seeded && g_st->lh_file && g_st->lh.current_minute(now_ms(), m);
        if (!g_st->lh_file) {
            g_st->lh_seeded = true;
        }
    }
    if (!seed) {
        return;
    }
    // After a reboot: what the files hold for the buckets open now (long_history.h). Read without
    // the lock, then seeded under it.
    uint8_t fine[kLongRecordSize], coarse[kLongRecordSize];
    const bool f_ok = read_long_slot(LongTier::fine, m, fine);
    const bool c_ok = read_long_slot(LongTier::coarse, m, coarse);
    RecLock lock;
    if (f_ok) {
        g_st->lh.seed_slot(LongTier::fine, fine);
    }
    if (c_ok) {
        g_st->lh.seed_slot(LongTier::coarse, coarse);
    }
    g_st->lh_seeded = true;
}

// ---- the task loop ------------------------------------------------------------------------------------------

bool pop_reading(Reading &r) {
    bool got = false;
    taskENTER_CRITICAL(&g_ring_mux);
    if (g_ring_len > 0) {
        r = g_ring[g_ring_head];
        g_ring_head = (g_ring_head + 1) % kRingSize;
        g_ring_len--;
        got = true;
    }
    taskEXIT_CRITICAL(&g_ring_mux);
    return got;
}

void run_one(Cmd &c) {
    c.status = 200;
    c.err[0] = '\0';
    switch (c.kind) {
        case CmdKind::start: do_start(c); break;
        case CmdKind::stop: do_stop(); break;
        case CmdKind::note: {
            if (!g_session->active() || strcmp(g_session->info().id, c.id) != 0) {
                c.status = 409;
                snprintf(c.err, sizeof(c.err), "The recording is not running: give the note a time (t_s).");
                break;
            }
            c.status = g_session->note(g_files, c.text, now_ms());
            if (c.status == 409) {
                snprintf(c.err, sizeof(c.err), "The recording has 1,000 markers, the most it keeps.");
            } else if (c.status == 507) {
                snprintf(c.err, sizeof(c.err), "The flash is full: the note was not saved. Delete old recordings to make room.");
            } else if (c.status == 500) {
                snprintf(c.err, sizeof(c.err), "The note could not be written to the flash.");
            } else if (c.status == 422) {
                snprintf(c.err, sizeof(c.err), "A note is 1 to 214 bytes of text.");
            }
            break;
        }
        case CmdKind::rename: do_rename(c); break;
        case CmdKind::remove: do_remove(c); break;
        case CmdKind::marker_at: do_marker_at(c); break;
        case CmdKind::save:
            if (g_session->active() && strcmp(g_session->info().id, c.id) == 0) {
                g_session->save_now(g_files, now_ms());
            }
            c.status = 200;
            break;
        case CmdKind::flush_reboot:
            g_session->flush_for_reboot(g_files, now_ms()); // the open time step too
            {
                RecLock lock;
                g_st->lh.close_all();
            }
            for (int round = 0; round < 16; round++) { // bounded: a write that keeps failing gives up
                long_history_write(true);
                RecLock lock;
                if (g_st->lh.pending() == 0 || !g_st->lh_file) {
                    break;
                }
            }
            break;
        case CmdKind::none: break;
    }
}

void run_commands() {
    Cmd *c = nullptr;
    while (g_cmds != nullptr && xQueueReceive(g_cmds, &c, 0) == pdTRUE && c != nullptr) {
        run_one(*c);
        xSemaphoreGive(c->done);
        cmd_release(c); // the task's reference
        publish_status();
    }
}

void recorder_task(void *arg) {
    (void)arg;
    measure_space();
    long_history_setup();
    // The statistics of every recording (they read the files), once, without the lock; the API
    // shows them as they come in.
    for (size_t k = 0;; k++) {
        char id[12];
        {
            RecLock lock;
            if (k >= g_st->count) {
                break;
            }
            snprintf(id, sizeof(id), "%s", g_st->list[k].info.id);
        }
        scan_and_publish(id);
    }
    resume_at_boot();
    publish_status();
    bool stack_logged = false;
    int64_t space_at = now_ms();
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(kLoopMs));
        const int64_t now = now_ms();
        if (now - space_at >= kSpaceRefreshMs) {
            space_at = now;
            measure_space();
        }
        // The readings, the dropped count and the events first, the commands after them: a Stop or
        // a reboot flush must close a recording that already holds every reading and event
        // received before it (a stopped or parked session takes no more). A Start simply begins
        // with the readings after it.
        // The readings: the long history always, the running recording when there is one. The
        // session's writes happen here without the lock.
        Reading r;
        int taken = 0;
        while (taken < static_cast<int>(kRingSize) && pop_reading(r)) {
            taken++;
            bool fresh[kChannelCount];
            for (size_t c = 0; c < kChannelCount; c++) {
                fresh[c] = (r.fresh >> c) & 1u;
            }
            {
                RecLock lock;
                g_st->lh.add(r.t_ms, r.v, fresh);
            }
            if (g_session->active()) {
                g_session->add(g_files, r.t_ms, r.v, fresh, now_ms(), unix_now());
            }
        }
        const uint32_t lost = g_ring_dropped.exchange(0);
        if (g_session->active()) {
            if (lost > 0) {
                g_session->count_dropped(lost);
            }
            // The events since the last loop become markers.
            uint32_t from, skip;
            {
                RecLock lock;
                from = g_st->last_event_id;
                skip = g_st->skip_until_event;
            }
            rdc::Event ev[4];
            for (int round = 0; round < 8; round++) {
                uint32_t last = 0;
                const size_t n = psu_service_events_since(from, ev, 4, &last);
                if (n > 0 && ev[0].id > from + 1) {
                    // The ring went past us: those events are gone, counted as dropped markers.
                    g_session->count_markers_dropped(ev[0].id - from - 1);
                }
                for (size_t k = 0; k < n; k++) {
                    from = ev[k].id;
                    if (ev[k].id <= skip && strcmp(ev[k].name.data(), "recording_resumed") == 0) {
                        continue; // resume() wrote this one itself
                    }
                    // at the event's own time (the same boot clock), not when the recorder drains
                    // it: a busy recorder must not shift STOP or a phase change off its readings
                    g_session->event_marker(g_files, static_cast<uint8_t>(ev[k].level), ev[k].name.data(),
                                            ev[k].text.data(), ev[k].t_ms);
                }
                if (n < 4) {
                    break;
                }
            }
            bool tail = false;
            {
                RecLock lock;
                g_st->last_event_id = from;
                const Source src = g_session->info().source;
                if (src != Source::manual && !g_st->tail_noted &&
                    g_session_seq[static_cast<int>(src)].load() != g_st->running_seq) {
                    g_st->tail_noted = true;
                    tail = true;
                }
            }
            if (tail) {
                g_session->session_ended(now);
            }
            g_session->poll(g_files, now_ms(), unix_now());
            g_session->fill_part_clock(unix_now() > 0 ? unix_now() - now_ms() : 0, g_files);
            // The list entry follows the session's parts: a start time filled in once the clock
            // is known, a new part after 49.7 days (the chart data and the CSV read them).
            RecLock lock;
            if (g_st->running >= 0 && g_session->active()) {
                RecInfo &li = g_st->list[g_st->running].info;
                li.part_count = g_session->info().part_count;
                memcpy(li.parts, g_session->info().parts, sizeof(li.parts));
            }
        }
        run_commands();
        bool ended;
        {
            RecLock lock;
            ended = !g_session->active() && g_st->running >= 0;
        }
        if (ended) {
            finish_running();
        }
        publish_status();
        long_history_clock();
        long_history_write(false);
        if (!stack_logged && now > 120000) {
            stack_logged = true;
            ESP_LOGI(TAG, "recorder task stack: %u of %u bytes never used",
                     static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)), static_cast<unsigned>(kTaskStack));
        }
    }
}

// ---- the list at boot ---------------------------------------------------------------------------------------

void load_list() {
    mkdir(kRecDir, 0775);
    DIR *d = opendir(kRecDir);
    if (d == nullptr) {
        return;
    }
    char *json = nullptr;
    while (const struct dirent *e = readdir(d)) {
        if (id_number(e->d_name) == 0 || g_st->count >= kMaxRecordings) {
            continue;
        }
        char path[64];
        snprintf(path, sizeof(path), "%s/%.12s/info.json", kRecDir, e->d_name); // an id: r1 .. r999999
        json = fs_read_all(path, 16 * 1024, nullptr, nullptr);
        if (json == nullptr) {
            ESP_LOGW(TAG, "%s has no readable info.json: not listed", e->d_name);
            continue;
        }
        cJSON *o = cJSON_Parse(json);
        free(json);
        Meta &m = g_st->list[g_st->count];
        m.~Meta();
        new (&m) Meta();
        if (info_from_json(o, m.info) && strcmp(m.info.id, e->d_name) == 0) {
            g_st->count++;
        } else {
            ESP_LOGW(TAG, "%s: info.json cannot be used: not listed", e->d_name);
        }
        cJSON_Delete(o);
    }
    closedir(d);
    // Oldest first (by id number); the API lists the newest first.
    ext_ptr<Meta> tmp = ext_new<Meta>(); // 1.7 KB: not on the main task's stack
    for (size_t a = 1; tmp && a < g_st->count; a++) {
        for (size_t b = a; b > 0 && id_number(g_st->list[b - 1].info.id) > id_number(g_st->list[b].info.id); b--) {
            *tmp = g_st->list[b - 1];
            g_st->list[b - 1] = g_st->list[b];
            g_st->list[b] = *tmp;
        }
    }
}

} // namespace

// ================================================================================================
// C interface

extern "C" {

bool recorder_init(void) {
    if (g_mtx == nullptr) {
        g_mtx = xSemaphoreCreateMutexStatic(&g_mtx_buf);
    }
    g_cmds = xQueueCreate(8, sizeof(Cmd *));
    g_ring = static_cast<Reading *>(mem_calloc_ext(kRingSize, sizeof(Reading)));
    void *st = mem_calloc_ext(1, sizeof(State));
    void *ses = mem_calloc_ext(1, sizeof(RecSession));
    uint8_t *wbuf = static_cast<uint8_t *>(mem_calloc_ext(1, kWriterBuffer));
    // The reboot flush's command, made now: the reboot task has a small stack and must not
    // allocate or print on that path.
    g_flush_cmd = cmd_new(CmdKind::flush_reboot);
    if (g_cmds == nullptr || g_ring == nullptr || st == nullptr || ses == nullptr || wbuf == nullptr ||
        g_flush_cmd == nullptr) {
        ESP_LOGW(TAG, "no memory for the recorder: nothing is recorded");
        g_unavailable = "Recording is not available: the controller has no memory for it.";
        free(st);
        free(ses);
        free(wbuf);
        return false;
    }
    g_st = new (st) State();
    g_session = new (ses) RecSession(wbuf, kWriterBuffer);
    if (!fs_ready()) {
        ESP_LOGW(TAG, "/data is not mounted: nothing is recorded");
        return false;
    }
    measure_space();
    load_list(); // the statistics are read by the task (the boot does not wait for the files)
    g_ready = true;
    ESP_LOGI(TAG, "%u recordings; state %u B, session %u B, ring %u B (PSRAM)", static_cast<unsigned>(g_st->count),
             static_cast<unsigned>(sizeof(State)), static_cast<unsigned>(sizeof(RecSession) + kWriterBuffer),
             static_cast<unsigned>(kRingSize * sizeof(Reading)));
    return true;
}

bool recorder_start(void) {
    if (!g_ready) {
        return false;
    }
    if (xTaskCreate(recorder_task, "rec", kTaskStack, nullptr, kTaskPriority, &g_task) != pdPASS) {
        ESP_LOGW(TAG, "the recorder task could not start: nothing is recorded");
        g_task = nullptr;
        return false;
    }
    return true;
}

void recorder_boot_charge_pending(bool pending) {
    g_boot_charge_pending.store(pending);
}

void recorder_push(int64_t t_ms, const float *values, const bool *fresh) {
    if (g_ring == nullptr || g_task == nullptr) {
        return;
    }
    Reading r;
    r.t_ms = t_ms;
    r.fresh = 0;
    for (size_t c = 0; c < kChannelCount; c++) {
        r.v[c] = values[c];
        if (fresh[c]) {
            r.fresh |= static_cast<uint16_t>(1u << c);
        }
    }
    bool dropped = false;
    taskENTER_CRITICAL(&g_ring_mux);
    if (g_ring_len < kRingSize) {
        g_ring[(g_ring_head + g_ring_len) % kRingSize] = r;
        g_ring_len++;
    } else {
        dropped = true;
    }
    taskEXIT_CRITICAL(&g_ring_mux);
    if (dropped) {
        g_ring_dropped.fetch_add(1);
    }
}

void recorder_session_ended(int source) {
    if (source >= 1 && source <= 2) {
        g_session_seq[source].fetch_add(1);
    }
}

uint32_t recorder_session_seq(int source) {
    return source >= 1 && source <= 2 ? g_session_seq[source].load() : 0;
}

void recorder_flush_for_reboot(uint32_t timeout_ms) {
    // On the reboot task (a small stack): the preallocated command, no allocation, no printing,
    // a bounded wait. Its references are never used up, so it is never freed.
    if (!g_ready || g_task == nullptr || g_flush_cmd == nullptr || g_cmds == nullptr) {
        return;
    }
    g_flush_cmd->refs.store(1 << 20);
    xSemaphoreTake(g_flush_cmd->done, 0);
    Cmd *c = g_flush_cmd;
    if (xQueueSend(g_cmds, &c, 0) != pdTRUE) {
        return;
    }
    xTaskNotifyGive(g_task);
    xSemaphoreTake(g_flush_cmd->done, pdMS_TO_TICKS(timeout_ms));
}

void recorder_status(recorder_status_t *out) {
    taskENTER_CRITICAL(&g_status_mux);
    *out = g_status;
    taskEXIT_CRITICAL(&g_status_mux);
}

} // extern "C"

// ================================================================================================
// Sessions (charge, run)

RecordRequest recorder_charge_default(void) {
    RecordRequest r;
    r.on = true;
    const uint8_t ch[] = {kOutV, kOutI, kOutP, kTempExt};
    memcpy(r.channels, ch, sizeof(ch));
    r.channel_count = sizeof(ch);
    r.step_ms = 10000;
    return r;
}

RecordRequest recorder_run_default(void) {
    RecordRequest r = recorder_charge_default();
    r.on = false;
    r.channels[3] = kOutOn; // a program switches the output; as the web page's default
    r.step_ms = 1000;
    return r;
}

namespace {

// Channels, time step and name of a request; shared by the manual start and the session record.
int parse_common(const cJSON *o, RecordRequest *out, char *err, size_t len) {
    const cJSON *ch = cJSON_GetObjectItemCaseSensitive(o, "channels");
    if (ch != nullptr && !cJSON_IsNull(ch)) {
        if (!cJSON_IsArray(ch) || cJSON_GetArraySize(ch) == 0) {
            snprintf(err, len, "Choose at least one channel.");
            return 422;
        }
        out->channel_count = 0;
        const cJSON *c;
        cJSON_ArrayForEach(c, ch) {
            const int idx = cJSON_IsString(c) ? channel_index(c->valuestring) : -1;
            if (idx < 0) {
                snprintf(err, len, "The channel \"%.20s\" is not known. The channels are out1.v, out1.i, out1.p, "
                                   "out1.v_set, out1.i_set, out1.on, in.v, temp.int and temp.ext.",
                         cJSON_IsString(c) ? c->valuestring : "?");
                return 422;
            }
            bool dup = false;
            for (size_t k = 0; k < out->channel_count; k++) {
                dup = dup || out->channels[k] == idx;
            }
            if (!dup && out->channel_count < kChannelCount) {
                out->channels[out->channel_count++] = static_cast<uint8_t>(idx);
            }
        }
    }
    const cJSON *step = cJSON_GetObjectItemCaseSensitive(o, "step_s");
    if (step != nullptr && !cJSON_IsNull(step)) {
        bool ok = false;
        if (cJSON_IsNumber(step)) {
            for (uint32_t s : kStepsMs) {
                if (std::fabs(step->valuedouble * 1000.0 - s) < 0.5) {
                    out->step_ms = s;
                    ok = true;
                }
            }
        }
        if (!ok) {
            snprintf(err, len, "The time step must be 0 (every reading), 1, 2, 5, 10, 30 or 60 s.");
            return 422;
        }
    }
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(o, "name");
    if (name != nullptr && !cJSON_IsNull(name)) {
        if (!cJSON_IsString(name) || utf8_chars(name->valuestring) > kRecNameChars ||
            strlen(name->valuestring) >= sizeof(out->name)) {
            snprintf(err, len, "The name must be text of at most 48 characters.");
            return 422;
        }
        snprintf(out->name, sizeof(out->name), "%s", name->valuestring);
    }
    return 200;
}

void name_with_time(char *out, size_t len, const char *base) {
    const int64_t u = unix_now();
    if (u > 0) {
        const time_t t = static_cast<time_t>(u / 1000);
        struct tm tm;
        gmtime_r(&t, &tm);
        char stamp[64];
        snprintf(stamp, sizeof(stamp), "%04d-%02d-%02d %02d:%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                 tm.tm_hour, tm.tm_min);
        // At most 48 characters: the base is cut first.
        char cut[rdc::rec::kRecNameBytes];
        snprintf(cut, sizeof(cut), "%s", base);
        while (utf8_chars(cut) > kRecNameChars - 18 && cut[0] != '\0') {
            size_t n = strlen(cut);
            do {
                n--;
            } while (n > 0 && (static_cast<unsigned char>(cut[n]) & 0xC0) == 0x80);
            cut[n] = '\0';
        }
        snprintf(out, len, "%s, %s", cut, stamp);
    } else {
        snprintf(out, len, "%s", base);
        while (utf8_chars(out) > kRecNameChars && out[0] != '\0') {
            size_t n = strlen(out);
            do {
                n--;
            } while (n > 0 && (static_cast<unsigned char>(out[n]) & 0xC0) == 0x80);
            out[n] = '\0';
        }
    }
}

} // namespace

int recorder_parse_request(const cJSON *v, const RecordRequest &def, RecordRequest *out, char *err, size_t len) {
    *out = def;
    if (v == nullptr || cJSON_IsNull(v)) {
        return 200;
    }
    if (cJSON_IsFalse(v)) {
        out->on = false;
        return 200;
    }
    if (!cJSON_IsObject(v)) {
        snprintf(err, len, "\"record\" is false, or the channels, time step and name of the recording.");
        return 422;
    }
    for (const cJSON *it = v->child; it != nullptr; it = it->next) {
        if (strcmp(it->string, "channels") != 0 && strcmp(it->string, "step_s") != 0 && strcmp(it->string, "name") != 0) {
            snprintf(err, len, "The recording does not know the setting \"%.30s\".", it->string);
            return 422;
        }
    }
    RecordRequest r = def; // its channels and step as the defaults of an object
    r.on = true;
    const int st = parse_common(v, &r, err, len);
    if (st != 200) {
        return st;
    }
    *out = r;
    return 200;
}

uint32_t recorder_events_mark(void) {
    return newest_event_id();
}

int64_t recorder_estimate_s(const RecordRequest &r) {
    if (!g_ready || !space_known()) {
        return -1; // not known: null, never 0
    }
    RecInfo i;
    i.step_ms = r.step_ms;
    i.channel_count = r.channel_count;
    const double rate = rec_bytes_per_s(i);
    const int64_t free = free_for_recordings();
    if (rate <= 0) {
        return -1;
    }
    return free > 0 ? static_cast<int64_t>(static_cast<double>(free) / rate) : 0;
}

void recorder_start_for_session(const RecordRequest &r, Source source, const char *source_name, uint32_t session_seq,
                                uint32_t events_from, char *id, size_t id_len, char *note, size_t note_len) {
    id[0] = '\0';
    note[0] = '\0';
    const char *what = source == Source::run ? "run" : "charge";
    if (!r.on) {
        return;
    }
    if (!g_ready || g_task == nullptr) {
        snprintf(note, note_len, "Recording is not available on this controller now; the %s starts without one.", what);
        return;
    }
    {
        RecLock lock;
        if (g_st->running >= 0) {
            // No second recording: the session's events go into the running one as markers.
            snprintf(note, note_len, "Recording \"%.60s\" is already running; the %s's events are marked in it.",
                     g_st->list[g_st->running].info.name, what);
            return;
        }
    }
    const int64_t est = recorder_estimate_s(r);
    if (est < kSessionMinS) {
        char t[40];
        rdc::TextBuf(t, sizeof(t)).dur_ms(est * 1000);
        snprintf(note, note_len, "There is room for only %s of recording; the %s starts without one.", t, what);
        return;
    }
    Cmd *c = cmd_new(CmdKind::start);
    if (c == nullptr) {
        snprintf(note, note_len, "The recording could not start (out of memory); the %s runs without one.", what);
        return;
    }
    c->info.step_ms = r.step_ms;
    c->info.channel_count = r.channel_count;
    memcpy(c->info.channels, r.channels, r.channel_count);
    c->info.source = source;
    snprintf(c->info.source_name, sizeof(c->info.source_name), "%s", source_name != nullptr ? source_name : "");
    if (r.name[0] != '\0') {
        snprintf(c->info.name, sizeof(c->info.name), "%s", r.name);
    } else {
        name_with_time(c->info.name, sizeof(c->info.name), source_name != nullptr && source_name[0] ? source_name : what);
    }
    c->session_seq = session_seq;
    c->events_from = events_from;
    char err[200] = "";
    if (exec_cmd(c, 10000, err, sizeof(err)) == 200) {
        snprintf(id, id_len, "%s", c->info.id);
    } else {
        snprintf(note, note_len, "The recording could not start (%s); the %s runs without one.", err, what);
    }
    cmd_release(c);
}

void recorder_annotate(cJSON *out, bool start, int status, const RecordRequest &r, Source source,
                       const char *source_name, uint32_t session_seq, uint32_t events_from) {
    if (out == nullptr) {
        return;
    }
    const char *what = source == Source::run ? "run" : "charge";
    cJSON *check = cJSON_GetObjectItemCaseSensitive(out, "check");
    if (cJSON_IsObject(check)) {
        const int64_t est = r.on ? recorder_estimate_s(r) : -1;
        if (est >= 0) {
            cJSON_AddNumberToObject(check, "record_estimate_s", static_cast<double>(est));
        } else {
            cJSON_AddNullToObject(check, "record_estimate_s");
        }
        // record_note: always present; the sentence when a recording runs already or the space is
        // under 10 minutes (a warning, never a refusal), else null.
        char note[200] = "";
        bool running = false;
        if (r.on && g_ready) {
            RecLock lock;
            if (g_st->running >= 0) {
                running = true;
                snprintf(note, sizeof(note), "Recording \"%.60s\" is already running; the %s's events are marked in it.",
                         g_st->list[g_st->running].info.name, what);
            }
        }
        if (!running && r.on && est >= 0 && est < kSessionMinS) {
            char t[40];
            rdc::TextBuf(t, sizeof(t)).dur_ms(est * 1000);
            snprintf(note, sizeof(note), "There is room for only %s of recording; the %s starts without one.", t, what);
        }
        if (note[0] != '\0') {
            cJSON_AddStringToObject(check, "record_note", note);
        } else {
            cJSON_AddNullToObject(check, "record_note");
        }
    }
    if (!start || status != 200) {
        return;
    }
    char id[12], note[200];
    recorder_start_for_session(r, source, source_name, session_seq, events_from, id, sizeof(id), note, sizeof(note));
    if (id[0] != '\0') {
        cJSON_AddStringToObject(out, "recording", id);
    } else {
        cJSON_AddNullToObject(out, "recording");
    }
    if (note[0] != '\0') {
        cJSON_AddStringToObject(out, "record_note", note);
    }
}

// ================================================================================================
// The API

int recorder_list(psu_write_fn write, void *ctx, char *err, size_t len) {
    if (!g_ready) {
        snprintf(err, len, "%s", g_unavailable);
        return 503;
    }
    // A snapshot under a short lock (no I/O), one recording at a time, sent outside it.
    if (write(ctx, "{\"recordings\":[", 15) != 0) {
        return -1;
    }
    size_t n;
    {
        RecLock lock;
        n = g_st->count;
    }
    bool first = true;
    for (size_t k = n; k-- > 0;) {
        char *t = nullptr;
        {
            RecLock lock;
            if (k >= g_st->count) {
                continue;
            }
            cJSON *o = recording_json_locked(g_st->list[k]);
            t = cJSON_PrintUnformatted(o);
            cJSON_Delete(o);
        }
        if (t == nullptr) {
            return -1;
        }
        const int r = (first ? 0 : write(ctx, ",", 1)) == 0 ? write(ctx, t, strlen(t)) : -1;
        cJSON_free(t);
        if (r != 0) {
            return -1;
        }
        first = false;
    }
    cJSON *tail = cJSON_CreateObject();
    {
        RecLock lock;
        if (g_st->running >= 0) {
            cJSON_AddStringToObject(tail, "running", g_st->list[g_st->running].info.id);
        } else {
            cJSON_AddNullToObject(tail, "running");
        }
    }
    cJSON_AddItemToObject(tail, "space", space_json());
    char *t = cJSON_PrintUnformatted(tail);
    cJSON_Delete(tail);
    if (t == nullptr) {
        return -1;
    }
    int r = write(ctx, "],", 2); // "{...}" -> "],<...>}"
    if (r == 0) {
        r = write(ctx, t + 1, strlen(t) - 1);
    }
    cJSON_free(t);
    return r == 0 ? 200 : -1;
}

int recorder_get(const char *id, cJSON **out, char *err, size_t len) {
    *out = nullptr;
    if (!g_ready) {
        snprintf(err, len, "%s", g_unavailable);
        return 503;
    }
    RecLock lock;
    const Meta *m = find_locked(id);
    if (m == nullptr) {
        snprintf(err, len, "There is no recording with this id.");
        return 404;
    }
    *out = cJSON_CreateObject();
    cJSON_AddItemToObject(*out, "recording", recording_json_locked(*m));
    return 200;
}

// The mutations run on the recorder task (it does every flash write of the recordings); these
// wait for it, so they are called from the API's control worker, never from the httpd task.

int recorder_rename(const char *id, const cJSON *body, cJSON **out, char *err, size_t len) {
    *out = nullptr;
    if (!g_ready) {
        snprintf(err, len, "%s", g_unavailable);
        return 503;
    }
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(body, "name");
    if (!cJSON_IsString(name) || name->valuestring[0] == '\0' || utf8_chars(name->valuestring) > kRecNameChars ||
        strlen(name->valuestring) >= kRecNameBytes) {
        snprintf(err, len, "The name must be 1 to 48 characters.");
        return 422;
    }
    Cmd *c = cmd_new(CmdKind::rename);
    if (c != nullptr) {
        snprintf(c->id, sizeof(c->id), "%s", id);
        snprintf(c->text, sizeof(c->text), "%s", name->valuestring);
    }
    const int st = exec_cmd(c, 10000, err, len);
    cmd_release(c);
    return st == 200 ? recorder_get(id, out, err, len) : st;
}

int recorder_delete(const char *id, char *err, size_t len) {
    if (!g_ready) {
        snprintf(err, len, "%s", g_unavailable);
        return 503;
    }
    Cmd *c = cmd_new(CmdKind::remove);
    if (c != nullptr) {
        snprintf(c->id, sizeof(c->id), "%s", id);
    }
    const int st = exec_cmd(c, 30000, err, len);
    cmd_release(c);
    return st;
}

int recorder_start_manual(const cJSON *body, cJSON **out, char *err, size_t len) {
    *out = nullptr;
    if (!g_ready || g_task == nullptr) {
        snprintf(err, len, "%s", g_unavailable);
        return 503;
    }
    for (const cJSON *it = body->child; it != nullptr; it = it->next) {
        if (strcmp(it->string, "name") != 0 && strcmp(it->string, "channels") != 0 && strcmp(it->string, "step_s") != 0 &&
            strcmp(it->string, "max_duration_s") != 0) {
            snprintf(err, len, "A recording does not know the setting \"%.30s\".", it->string);
            return 422;
        }
    }
    RecordRequest r;
    const uint8_t ch[] = {kOutV, kOutI, kOutP, kOutOn};
    memcpy(r.channels, ch, sizeof(ch));
    r.channel_count = sizeof(ch);
    r.step_ms = 1000;
    int st = parse_common(body, &r, err, len);
    if (st != 200) {
        return st;
    }
    int64_t max_ms = 0;
    const cJSON *md = cJSON_GetObjectItemCaseSensitive(body, "max_duration_s");
    if (md != nullptr && !cJSON_IsNull(md)) {
        if (!cJSON_IsNumber(md) || !std::isfinite(md->valuedouble) || md->valuedouble < 1 ||
            md->valuedouble > 366.0 * 86400) {
            snprintf(err, len, "The length must be empty (until stopped) or from 1 s to 366 days.");
            return 422;
        }
        max_ms = static_cast<int64_t>(md->valuedouble * 1000.0);
    }
    r.on = true;
    const int64_t est = recorder_estimate_s(r);
    if (est < 0) {
        snprintf(err, len, "The free space on the flash is not known yet. Try again in a few seconds.");
        return 503;
    }
    if (est < kMinStartS) {
        snprintf(err, len, "The flash has room for less than 1 minute at this rate. Delete old recordings, or choose "
                           "fewer channels or a longer time step.");
        return 507;
    }
    Cmd *c = cmd_new(CmdKind::start);
    if (c != nullptr) {
        c->info.step_ms = r.step_ms;
        c->info.channel_count = r.channel_count;
        memcpy(c->info.channels, r.channels, r.channel_count);
        c->info.max_duration_ms = max_ms;
        c->info.source = Source::manual;
        snprintf(c->info.name, sizeof(c->info.name), "%s", r.name);
        c->events_from = newest_event_id();
    }
    st = exec_cmd(c, 10000, err, len);
    char id[12] = "";
    if (st == 200) {
        snprintf(id, sizeof(id), "%s", c->info.id);
    }
    cmd_release(c);
    return st == 200 ? recorder_get(id, out, err, len) : st;
}

cJSON *recorder_stop_manual(void) {
    char id[12] = "";
    if (g_ready && g_task != nullptr) {
        {
            RecLock lock;
            if (g_st->running >= 0) {
                snprintf(id, sizeof(id), "%s", g_st->list[g_st->running].info.id);
            }
        }
        if (id[0] != '\0') {
            Cmd *c = cmd_new(CmdKind::stop);
            char err[200];
            exec_cmd(c, 30000, err, sizeof(err));
            cmd_release(c);
        }
    }
    cJSON *o = nullptr;
    char err[80];
    if (id[0] != '\0' && recorder_get(id, &o, err, sizeof(err)) == 200) {
        return o;
    }
    o = cJSON_CreateObject();
    cJSON_AddNullToObject(o, "recording");
    return o;
}

int recorder_add_marker(const char *id, const cJSON *body, char *err, size_t len) {
    if (!g_ready) {
        snprintf(err, len, "%s", g_unavailable);
        return 503;
    }
    const cJSON *text = cJSON_GetObjectItemCaseSensitive(body, "text");
    if (!cJSON_IsString(text) || text->valuestring[0] == '\0' || strlen(text->valuestring) > kMarkerTextSize) {
        snprintf(err, len, "A note is 1 to 214 bytes of text.");
        return 422;
    }
    const cJSON *ts = cJSON_GetObjectItemCaseSensitive(body, "t_s");
    const bool at = ts != nullptr && !cJSON_IsNull(ts);
    if (at && (!cJSON_IsNumber(ts) || !std::isfinite(ts->valuedouble) || ts->valuedouble < 0 ||
               ts->valuedouble > 1e10)) {
        snprintf(err, len, "The time of the note (t_s) must be a number of seconds from the start.");
        return 422;
    }
    Cmd *c = cmd_new(at ? CmdKind::marker_at : CmdKind::note);
    if (c != nullptr) {
        snprintf(c->id, sizeof(c->id), "%s", id);
        snprintf(c->text, sizeof(c->text), "%s", text->valuestring);
        c->t_s = at ? ts->valuedouble : 0;
    }
    const int st = exec_cmd(c, 10000, err, len);
    cmd_release(c);
    return st;
}

// ---- downloads (the download worker: an internal stack, it reads the flash) -----------------------------

namespace {

// Before a recording is read: the running one's readings that are not on the flash yet are written
// (RecSession::save_now), or a short recording would read as empty for its first 30 s. When the
// recorder does not get to it in time, the reader gets what is there. Called from the workers that
// stream a recording, before they take their Hold.
void save_if_running(const char *id) {
    {
        RecLock lock;
        if (!g_ready || g_st->running < 0 || strcmp(g_st->list[g_st->running].info.id, id) != 0) {
            return;
        }
    }
    Cmd *c = cmd_new(CmdKind::save);
    if (c == nullptr) {
        return;
    }
    snprintf(c->id, sizeof(c->id), "%s", id);
    if (exec_cmd(c, 3000, nullptr, 0) != 200) {
        ESP_LOGW(TAG, "recording %s is read without its newest readings: %s", id, c->err);
    }
    cmd_release(c);
}

// A copy of a recording's meta for a download, with its reader count held (a delete waits).
class Hold {
 public:
    explicit Hold(const char *id) {
        meta_ = ext_new<Meta>();
        if (!meta_ || !g_ready) {
            oom_ = !meta_;
            return;
        }
        RecLock lock;
        Meta *m = find_locked(id);
        if (m == nullptr) {
            return;
        }
        m->readers++;
        *meta_ = *m;
        running_ = g_st->running >= 0 && &g_st->list[g_st->running] == m;
        found_ = true;
        snprintf(id_, sizeof(id_), "%s", id);
    }
    ~Hold() {
        if (!found_) {
            return;
        }
        RecLock lock;
        if (Meta *m = find_locked(id_)) {
            m->readers--;
        }
    }
    Hold(const Hold &) = delete;
    Hold &operator=(const Hold &) = delete;
    bool found() const { return found_; }
    // The sentence and status when not found: 500 out of memory, 503 no /data, 404.
    int refuse(char *err, size_t len) const {
        snprintf(err, len, "%s", oom_ ? "Out of memory." : !g_ready ? g_unavailable : "There is no recording with this id.");
        return oom_ ? 500 : !g_ready ? 503 : 404;
    }
    Meta &meta() { return *meta_; }
    bool running() const { return running_; }

 private:
    ext_ptr<Meta> meta_;
    bool found_ = false;
    bool oom_ = false;
    bool running_ = false;
    char id_[12] = "";
};

// The parts' lengths from the files (the running one changes); fills meta.part_len_ms.
void fresh_lengths(Meta &m, RecReader &r) {
    for (size_t p = 0; p < m.info.part_count; p++) {
        char path[64];
        part_path(m.info.id, m.info.parts[p].k, path, sizeof(path));
        FileSource src(path);
        m.part_len_ms[p] = src.ok() && r.open(src) ? r.length_ms() : 0;
    }
}

// Chunks of about 2 KB for a writer.
class Out {
 public:
    Out(psu_write_fn write, void *ctx) : write_(write), ctx_(ctx) {
        buf_ = static_cast<char *>(mem_alloc_ext(kSize));
    }
    ~Out() { free(buf_); }
    Out(const Out &) = delete;
    Out &operator=(const Out &) = delete;
    bool ok() const { return buf_ != nullptr && ok_; }
    void put(const char *s, size_t n) {
        if (!ok()) {
            return;
        }
        if (len_ + n > kSize) {
            flush();
        }
        if (n > kSize) {
            ok_ = write_(ctx_, s, n) == 0;
            return;
        }
        memcpy(buf_ + len_, s, n);
        len_ += n;
    }
    void put(const char *s) { put(s, strlen(s)); }
    void num(float v, int decimals) {
        char b[32];
        const size_t n = csv_number(v, decimals, '.', b, sizeof(b));
        if (n == 0) {
            put("null", 4);
        } else {
            put(b, n);
        }
    }
    void dnum(double v, int decimals) {
        char b[40];
        snprintf(b, sizeof(b), "%.*f", decimals, v);
        put(b);
    }
    bool flush() {
        if (ok() && len_ > 0) {
            ok_ = write_(ctx_, buf_, len_) == 0;
        }
        len_ = 0;
        return ok();
    }

 private:
    static constexpr size_t kSize = 2048;
    psu_write_fn write_;
    void *ctx_;
    char *buf_ = nullptr;
    size_t len_ = 0;
    bool ok_ = true;
};

// The query's values (core/query.h): a value that does not fit is refused, never taken as absent.
bool query_str(const char *query, const char *key, char *out, size_t size) {
    return rdc::query_get(query, key, out, size) == rdc::QueryStatus::ok;
}

// The first of `keys` whose value is too long: 422 with a sentence; 0 when none.
int refuse_long_values(const char *query, const char *const *keys, size_t n, char *err, size_t len) {
    char v[64];
    for (size_t k = 0; k < n; k++) {
        if (rdc::query_get(query, keys[k], v, sizeof(v)) == rdc::QueryStatus::too_long) {
            snprintf(err, len, "The value of %s is too long.", keys[k]);
            return 422;
        }
    }
    return 0;
}

// A number in [lo, hi], or def when absent. False (with the 422 sentence) for anything else: not a
// number, not finite, out of range, too long. Checked before any cast to an integer.
bool query_num(const char *query, const char *key, double lo, double hi, double def, double &out, char *err,
               size_t len) {
    double d = def;
    const rdc::QueryStatus st = rdc::query_number(query, key, lo, hi, d);
    if (st == rdc::QueryStatus::absent) {
        out = def;
        return true;
    }
    if (st != rdc::QueryStatus::ok) {
        snprintf(err, len, "%s must be a number from %g to %g.", key, lo, hi);
        return false;
    }
    out = d;
    return true;
}

// A time from the query, URL-decoded (encodeURIComponent writes ':' as %3A).
std::optional<int64_t> parse_query_time(const char *v) {
    char d[40];
    size_t o = 0;
    for (size_t i = 0; v[i] != '\0' && o + 1 < sizeof(d); i++) {
        if (v[i] == '%' && v[i + 1] != '\0' && v[i + 2] != '\0') {
            const char hex[3] = {v[i + 1], v[i + 2], 0};
            d[o++] = static_cast<char>(strtol(hex, nullptr, 16));
            i += 2;
        } else {
            d[o++] = v[i] == '+' ? ' ' : v[i];
        }
    }
    d[o] = '\0';
    return rdc::parse_utc_iso8601(d);
}

} // namespace

int recorder_markers(const char *id, psu_write_fn write, void *ctx, char *err, size_t len) {
    Hold h(id);
    if (!h.found()) {
        return h.refuse(err, len);
    }
    Meta &m = h.meta();
    ext_ptr<RecReader> r = ext_new<RecReader>();
    if (!r) {
        snprintf(err, len, "Out of memory.");
        return 500;
    }
    fresh_lengths(m, *r);
    int64_t t0[kMaxParts];
    part_t0s(m, t0);
    char path[64];
    marks_path(id, path, sizeof(path));
    FileSource src(path);
    Out out(write, ctx);
    out.put("{\"markers\":[");
    uint8_t rec[kMarkerSize];
    bool first = true;
    for (uint64_t at = 0; src.ok() && at + kMarkerSize <= src.size() && out.ok(); at += kMarkerSize) {
        Marker mk;
        if (src.read_at(at, rec, sizeof(rec)) != sizeof(rec) || !decode_marker(rec, mk)) {
            continue;
        }
        size_t p = 0;
        while (p < m.info.part_count && m.info.parts[p].k != mk.part) {
            p++;
        }
        if (p == m.info.part_count) {
            continue;
        }
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "t_s", round_to(static_cast<double>(t0[p] + mk.t_ms) / 1000.0, 3));
        cJSON_AddNumberToObject(o, "part", mk.part);
        cJSON_AddStringToObject(o, "kind", mk.kind == MarkerKind::note ? "note" : "event");
        cJSON_AddStringToObject(o, "level", mk.level == 2 ? "alarm" : mk.level == 1 ? "warning" : "info");
        cJSON_AddStringToObject(o, "name", mk.name.data());
        cJSON_AddStringToObject(o, "text", mk.text.data());
        char *t = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
        if (t == nullptr) {
            break;
        }
        if (!first) {
            out.put(",");
        }
        out.put(t);
        cJSON_free(t);
        first = false;
    }
    out.put("]}");
    out.flush();
    return out.ok() ? 200 : -1;
}

int recorder_data(const char *id, double from_s, double to_s, const char *channels, int max_points, psu_write_fn write,
                  void *ctx, char *err, size_t len) {
    save_if_running(id);
    Hold h(id);
    if (!h.found()) {
        return h.refuse(err, len);
    }
    Meta &m = h.meta();
    if (max_points <= 0) {
        max_points = 2000;
    }
    // The arrays below take max_points x (3 x channels + 1) floats of PSRAM: 5,000 points of 9
    // channels are 560 KB for the time of one answer (one at a time: the download worker).
    if (max_points > 5000) {
        max_points = 5000;
    }
    // The channels asked for, as positions in the recording's channel table.
    // The channels asked for, as positions in the recording's table: each one of its own, once,
    // so never more than it has (select_channels, host-tested).
    uint8_t sel[kMaxChannels];
    size_t nsel = 0;
    if (!select_channels(channels, m.info.channels, m.info.channel_count, sel, &nsel, err, len)) {
        return 422;
    }
    ext_ptr<RecReader> r = ext_new<RecReader>();
    ext_ptr<BucketCursor> cur = ext_new<BucketCursor>();
    ext_ptr<Bucket> b = ext_new<Bucket>();
    if (!r || !cur || !b) {
        snprintf(err, len, "Out of memory.");
        return 500;
    }
    fresh_lengths(m, *r);
    int64_t t0[kMaxParts];
    part_t0s(m, t0);
    const int64_t from_ms = from_s >= 0 ? static_cast<int64_t>(from_s * 1000.0) : 0;
    const int64_t to_ms = to_s >= 0 ? static_cast<int64_t>(to_s * 1000.0) : BucketCursor::kAll;
    // The overlap of each part with the range, for the share of max_points.
    int64_t overlap[kMaxParts] = {};
    int64_t total = 0;
    for (size_t p = 0; p < m.info.part_count; p++) {
        const int64_t a = t0[p] > from_ms ? t0[p] : from_ms;
        const int64_t e = t0[p] + m.part_len_ms[p];
        const int64_t z = to_ms < e ? to_ms : e;
        overlap[p] = z > a ? z - a : (m.part_len_ms[p] == 0 && t0[p] >= from_ms && t0[p] < to_ms ? 1 : 0);
        total += overlap[p];
    }
    // One pass over the flash per part: the points go into PSRAM arrays (min, max, mean per
    // channel and a time per point), then the JSON is written from them. Reading the file once per
    // channel would read it up to 9 times; the arrays are at most 5,000 x (9 x 3 + 1) floats.
    float *arr = static_cast<float *>(mem_alloc_ext(static_cast<size_t>(max_points) * (nsel * 3 + 1) * sizeof(float)));
    if (arr == nullptr) {
        snprintf(err, len, "Out of memory.");
        return 500;
    }
    Out out(write, ctx);
    out.put("{\"parts\":[");
    bool first_part = true;
    for (size_t p = 0; p < m.info.part_count && out.ok(); p++) {
        if (overlap[p] <= 0) {
            continue;
        }
        char path[64];
        part_path(m.info.id, m.info.parts[p].k, path, sizeof(path));
        FileSource src(path);
        if (!src.ok() || !r->open(src)) {
            continue;
        }
        size_t share = total > 0 ? static_cast<size_t>(static_cast<double>(max_points) * overlap[p] / total) : 1;
        if (share < 1) {
            share = 1;
        }
        const int64_t f = from_ms - t0[p] > 0 ? from_ms - t0[p] : 0;
        const int64_t t = to_ms == BucketCursor::kAll ? BucketCursor::kAll : to_ms - t0[p];
        if (!cur->begin(*r, f, t, share)) {
            continue;
        }
        const BucketPlan &plan = cur->plan();
        const bool readings = r->kind() == Kind::readings && !plan.bucketed;
        size_t n = 0;
        float *times = arr;
        float *vals = arr + max_points;
        while (n < static_cast<size_t>(max_points) && cur->next(*b)) {
            times[n] = static_cast<float>(static_cast<double>(b->t_ms - plan.t0_ms) / 1000.0);
            for (size_t c = 0; c < nsel; c++) {
                const StepValue &v = b->v[sel[c]];
                const bool has = b->count > 0;
                float *slot = vals + (c * 3) * max_points;
                slot[n] = has ? v.min : NAN;
                slot[max_points + n] = has ? v.max : NAN;
                slot[2 * max_points + n] = has ? v.mean : NAN;
            }
            n++;
        }
        if (!first_part) {
            out.put(",");
        }
        first_part = false;
        out.put("{\"k\":");
        out.dnum(m.info.parts[p].k, 0);
        out.put(",\"t0_s\":");
        out.dnum(static_cast<double>(t0[p] + plan.t0_ms) / 1000.0, 3);
        out.put(",\"start_utc\":");
        char iso[32];
        if (m.info.parts[p].start_unix_ms > 0 && time_format_iso(m.info.parts[p].start_unix_ms, iso, sizeof(iso))) {
            out.put("\"");
            out.put(iso);
            out.put("\"");
        } else {
            out.put("null");
        }
        out.put(",\"dt_s\":");
        if (readings) {
            out.put("null");
        } else {
            out.dnum(static_cast<double>(plan.dt_ms) / 1000.0, 3);
        }
        out.put(",\"count\":");
        out.dnum(static_cast<double>(n), 0);
        out.put(",\"bucketed\":");
        out.put(plan.bucketed ? "true" : "false");
        if (readings) {
            out.put(",\"t\":[");
            for (size_t k = 0; k < n; k++) {
                if (k > 0) {
                    out.put(",");
                }
                out.dnum(times[k], 3);
            }
            out.put("]");
        }
        out.put(",\"ch\":{");
        for (size_t c = 0; c < nsel; c++) {
            const ChannelDef &d = channel_def(m.info.channels[sel[c]]);
            if (c > 0) {
                out.put(",");
            }
            out.put("\"");
            out.put(d.name);
            out.put("\":{");
            const char *names[3] = {"min", "max", "mean"};
            const int which_count = readings ? 1 : 3;
            for (int w = 0; w < which_count; w++) {
                const int src_slot = readings ? 2 : w; // kind 1: the value is the mean of one reading
                out.put(w > 0 ? ",\"" : "\"");
                out.put(readings ? "v" : names[w]);
                out.put("\":[");
                const float *slot = vals + (c * 3 + src_slot) * max_points;
                for (size_t k = 0; k < n; k++) {
                    if (k > 0) {
                        out.put(",");
                    }
                    out.num(slot[k], d.decimals);
                }
                out.put("]");
            }
            out.put("}");
        }
        out.put("}}");
    }
    free(arr);
    out.put("],\"markers\":");
    out.flush();
    if (!out.ok()) {
        return -1;
    }
    // The markers, as GET .../markers gives them.
    struct Cap {
        psu_write_fn w;
        void *c;
        bool skip;  // drop the {"markers": wrapper
    };
    Cap cap{write, ctx, true};
    auto strip = [](void *cx, const char *data, size_t n) -> int {
        Cap *k = static_cast<Cap *>(cx);
        if (k->skip) {
            // The first chunk starts with {"markers":
            const size_t pre = strlen("{\"markers\":");
            k->skip = false;
            if (n >= pre) {
                return k->w(k->c, data + pre, n - pre);
            }
            return 0;
        }
        return k->w(k->c, data, n);
    };
    char e2[80];
    if (recorder_markers(id, strip, &cap, e2, sizeof(e2)) != 200) {
        return -1;
    }
    // recorder_markers ended with "]}": that closes the markers list and the whole answer.
    return 200;
}

int recorder_csv(const char *id, const char *query, recorder_headers_fn headers, psu_write_fn write, void *ctx,
                 char *err, size_t len) {
    // The choices (422 for one not in the list, or a value too long to be one).
    static const char *const kKeys[] = {"delimiter", "decimal", "time", "values", "markers", "bom",
                                        "tz_offset_min", "from_s", "to_s"};
    if (refuse_long_values(query, kKeys, sizeof(kKeys) / sizeof(kKeys[0]), err, len) != 0) {
        return 422;
    }
    CsvOptions o;
    char v[24];
    if (query_str(query, "delimiter", v, sizeof(v)) && !parse_csv_delimiter(v, o.delimiter)) {
        snprintf(err, len, "delimiter must be comma, semicolon or tab.");
        return 422;
    }
    if (query_str(query, "decimal", v, sizeof(v)) && !parse_csv_decimal(v, o.decimal)) {
        snprintf(err, len, "decimal must be point or comma.");
        return 422;
    }
    bool time_given = false;
    if (query_str(query, "time", v, sizeof(v))) {
        time_given = true;
        if (!parse_csv_time(v, o.time)) {
            snprintf(err, len, "time must be utc, local or seconds.");
            return 422;
        }
    }
    if (query_str(query, "values", v, sizeof(v)) && !parse_csv_values(v, o.values)) {
        snprintf(err, len, "values must be mean or all.");
        return 422;
    }
    auto flag = [&](const char *key, bool &out) {
        if (!query_str(query, key, v, sizeof(v))) {
            return true;
        }
        if (strcmp(v, "true") == 0 || strcmp(v, "1") == 0) {
            out = true;
        } else if (strcmp(v, "false") == 0 || strcmp(v, "0") == 0) {
            out = false;
        } else {
            return false;
        }
        return true;
    };
    if (!flag("markers", o.markers) || !flag("bom", o.bom)) {
        snprintf(err, len, "markers and bom must be true or false.");
        return 422;
    }
    double tz = 0;
    if (!query_num(query, "tz_offset_min", kMinTzOffsetMin, kMaxTzOffsetMin, 0, tz, err, len)) {
        return 422;
    }
    if (tz != std::floor(tz)) {
        snprintf(err, len, "tz_offset_min must be a whole number of minutes.");
        return 422;
    }
    o.tz_offset_min = static_cast<int32_t>(tz); // in range: checked above
    if (!csv_options_ok(o, err, len)) {
        return 422;
    }
    double from_s = -1, to_s = -1;
    if (!query_num(query, "from_s", 0, 1e10, -1, from_s, err, len) || !query_num(query, "to_s", 0, 1e10, -1, to_s, err, len)) {
        return 422;
    }
    save_if_running(id);
    Hold h(id);
    if (!h.found()) {
        return h.refuse(err, len);
    }
    Meta &m = h.meta();
    if (!time_given) {
        o.time = m.info.parts[0].start_unix_ms > 0 ? CsvTime::utc : CsvTime::seconds;
    }
    ext_ptr<RecReader> r = ext_new<RecReader>();
    ext_ptr<CsvPartRows> rows = ext_new<CsvPartRows>();
    MarkRef *refs = static_cast<MarkRef *>(mem_alloc_ext(kMaxMarkers * sizeof(MarkRef)));
    char *buf = static_cast<char *>(mem_alloc_ext(2048 + kCsvMaxPiece));
    if (!r || !rows || refs == nullptr || buf == nullptr) {
        free(refs);
        free(buf);
        snprintf(err, len, "Out of memory.");
        return 500;
    }
    fresh_lengths(m, *r);
    int64_t t0[kMaxParts];
    part_t0s(m, t0);
    char fname[96];
    csv_file_name(m.info.name, m.info.parts[0].start_unix_ms, "recording", fname, sizeof(fname));
    // At least one part must be readable before the answer starts: otherwise a proper status.
    bool readable = false;
    for (size_t p = 0; p < m.info.part_count && !readable; p++) {
        char path[64];
        part_path(m.info.id, m.info.parts[p].k, path, sizeof(path));
        FileSource src(path);
        readable = src.ok() && r->open(src);
    }
    if (!readable) {
        free(refs);
        free(buf);
        snprintf(err, len, "The recording's files could not be read from the flash.");
        return 500;
    }
    headers(ctx, fname);
    char mpath[64];
    marks_path(id, mpath, sizeof(mpath));
    FileSource marks(mpath);
    bool ok = true;
    bool header_done = false;
    const int64_t from_ms = from_s >= 0 ? static_cast<int64_t>(from_s * 1000.0) : 0;
    const int64_t to_ms = to_s >= 0 ? static_cast<int64_t>(to_s * 1000.0) : BucketCursor::kAll;
    for (size_t p = 0; p < m.info.part_count && ok; p++) {
        char path[64];
        part_path(m.info.id, m.info.parts[p].k, path, sizeof(path));
        FileSource src(path);
        if (!src.ok() || !r->open(src)) {
            continue;
        }
        if (!header_done) {
            const size_t n = csv_header(o, r->header(), buf, 2048);
            ok = n > 0 && write(ctx, buf, n) == 0;
            header_done = true;
        }
        size_t nrefs = 0;
        if (o.markers && marks.ok()) {
            nrefs = build_mark_index(marks, m.info.parts[p].k, refs, kMaxMarkers, nullptr, nullptr);
        }
        // info.json's start wins when the part header has none (a part begun before the clock
        // was set: fill_part_clock, recording-format.md).
        if (!rows->begin(o, *r, t0[p], from_ms, to_ms, marks.ok() ? &marks : nullptr, refs, nrefs,
                         m.info.parts[p].start_unix_ms)) {
            continue;
        }
        while (ok) {
            size_t n = 0;
            while (n + kCsvMaxPiece <= 2048 + kCsvMaxPiece && n < 2048) {
                const size_t k = rows->fill(buf + n, 2048 + kCsvMaxPiece - n);
                if (k == 0) {
                    break;
                }
                n += k;
            }
            if (n == 0) {
                break;
            }
            ok = write(ctx, buf, n) == 0;
        }
    }
    free(refs);
    free(buf);
    return ok ? 200 : -1;
}

int recorder_part(const char *id, int k, recorder_headers_fn headers, psu_write_fn write, void *ctx, char *err,
                  size_t len) {
    save_if_running(id);
    Hold h(id);
    if (!h.found()) {
        return h.refuse(err, len);
    }
    bool listed = false;
    for (size_t p = 0; p < h.meta().info.part_count; p++) {
        listed = listed || h.meta().info.parts[p].k == k;
    }
    char path[64];
    part_path(id, k, path, sizeof(path));
    FileSource src(path);
    if (!listed || !src.ok()) {
        snprintf(err, len, "The recording has no part %d.", k);
        return 404;
    }
    char fname[24];
    snprintf(fname, sizeof(fname), "p%d.rec", k);
    headers(ctx, fname);
    uint8_t *buf = static_cast<uint8_t *>(mem_alloc_ext(2048));
    if (buf == nullptr) {
        return -1;
    }
    bool ok = true;
    for (uint64_t at = 0; ok && at < src.size(); at += 2048) {
        const size_t n = src.read_at(at, buf, 2048);
        if (n == 0) {
            break;
        }
        ok = write(ctx, reinterpret_cast<const char *>(buf), n) == 0;
    }
    free(buf);
    return ok ? 200 : -1;
}

int recorder_long_history(const char *query, psu_write_fn write, void *ctx, char *err, size_t len) {
    if (!time_is_valid()) {
        snprintf(err, len, "The clock is not set.");
        return 409;
    }
    if (!g_ready) {
        snprintf(err, len, "The long history is not available: the controller's flash file system is not mounted.");
        return 503;
    }
    {
        RecLock lock;
        if (!g_st->lh_file) {
            snprintf(err, len, "%s", g_st->lh_why);
            return 503;
        }
    }
    const int64_t now = time_unix_ms();
    static const char *const kKeys[] = {"from_utc", "to_utc", "max_points"};
    if (refuse_long_values(query, kKeys, 3, err, len) != 0) {
        return 422;
    }
    char v[40];
    int64_t from = now - 2LL * 86400 * 1000, to = now;
    if (query_str(query, "from_utc", v, sizeof(v))) {
        const std::optional<int64_t> t = parse_query_time(v);
        if (!t) {
            snprintf(err, len, "from_utc must be a date and time such as 2026-12-20T14:00:00Z.");
            return 422;
        }
        from = *t;
    }
    if (query_str(query, "to_utc", v, sizeof(v))) {
        const std::optional<int64_t> t = parse_query_time(v);
        if (!t) {
            snprintf(err, len, "to_utc must be a date and time such as 2026-12-20T14:00:00Z.");
            return 422;
        }
        to = *t;
    }
    if (to <= from) {
        snprintf(err, len, "to_utc must be after from_utc.");
        return 422;
    }
    double mp = 2000;
    if (!query_num(query, "max_points", 1, 1e9, 2000, mp, err, len)) {
        return 422;
    }
    if (mp > 5000) {
        mp = 5000; // as /data
    }
    // A copy of the RAM part (the queue and the open buckets) so the file can be read without the lock.
    ext_ptr<LongHistory> ram = ext_new<LongHistory>();
    ext_ptr<LongCursor> cur = ext_new<LongCursor>();
    if (!ram || !cur) {
        snprintf(err, len, "Out of memory.");
        return 500;
    }
    {
        RecLock lock;
        *ram = g_st->lh;
    }
    const LongPlan plan = plan_long(from, to, now, static_cast<size_t>(mp));
    FsLongSource file;
    if (!cur->begin(file, ram.get(), plan)) {
        snprintf(err, len, "The long history could not be read.");
        return 500;
    }
    // Points into PSRAM arrays (11 fields each), then the JSON per channel.
    LongRecord *pts = static_cast<LongRecord *>(mem_alloc_ext((plan.points + 1) * sizeof(LongRecord)));
    if (pts == nullptr) {
        snprintf(err, len, "Out of memory.");
        return 500;
    }
    uint32_t n = 0;
    while (n < plan.points && cur->next(pts[n])) {
        n++;
    }
    Out out(write, ctx);
    out.put("{\"tier\":");
    out.put(plan.tier == LongTier::fine ? "\"fine\"" : "\"coarse\"");
    char iso[32];
    out.put(",\"t0_utc\":");
    if (time_format_iso(static_cast<int64_t>(plan.first_minute) * 60000, iso, sizeof(iso))) {
        out.put("\"");
        out.put(iso);
        out.put("\"");
    } else {
        out.put("null");
    }
    out.put(",\"dt_s\":");
    out.dnum(static_cast<double>(plan.bucket_minutes) * plan.per_point * 60, 0);
    out.put(",\"count\":");
    out.dnum(n, 0);
    out.put(",\"ch\":{");
    struct Field {
        const char *ch;
        const char *what;
        uint8_t f;
        int decimals;
    };
    const Field fields[] = {
        {"out1.v", "min", kLVMin, 3},       {"out1.v", "max", kLVMax, 3},     {"out1.v", "mean", kLVMean, 3},
        {"out1.i", "min", kLIMin, 4},       {"out1.i", "max", kLIMax, 4},     {"out1.i", "mean", kLIMean, 4},
        {"out1.p", "max", kLPMax, 3},       {"out1.p", "mean", kLPMean, 3},   {"out1.on", "mean", kLOnMean, 3},
        {"temp.int", "mean", kLTempIntMean, 1}, {"temp.ext", "mean", kLTempExtMean, 1},
    };
    const char *open_ch = nullptr;
    for (const Field &fd : fields) {
        if (open_ch == nullptr || strcmp(open_ch, fd.ch) != 0) {
            if (open_ch != nullptr) {
                out.put("},");
            }
            out.put("\"");
            out.put(fd.ch);
            out.put("\":{");
            open_ch = fd.ch;
        } else {
            out.put(",");
        }
        out.put("\"");
        out.put(fd.what);
        out.put("\":[");
        for (uint32_t k = 0; k < n; k++) {
            if (k > 0) {
                out.put(",");
            }
            if (pts[k].count == 0) {
                out.put("null", 4);
            } else {
                out.num(pts[k].f[fd.f], fd.decimals);
            }
        }
        out.put("]");
    }
    out.put("}}}");
    free(pts);
    out.flush();
    return out.ok() ? 200 : -1;
}

// ================================================================================================
// The long history needs every status read too: recorder_push feeds both.

int recorder_data_query(const char *id, const char *query, psu_write_fn write, void *ctx, char *err, size_t len) {
    // channels is not in the generic 63-byte check: all nine names come to 73 bytes. It has its own
    // 160-byte buffer below (and select_channels refuses unknown or repeated names).
    static const char *const kKeys[] = {"from_s", "to_s", "max_points"};
    if (refuse_long_values(query, kKeys, sizeof(kKeys) / sizeof(kKeys[0]), err, len) != 0) {
        return 422;
    }
    double from = -1, to = -1, mp = 2000;
    if (!query_num(query, "from_s", 0, 1e10, -1, from, err, len) || !query_num(query, "to_s", 0, 1e10, -1, to, err, len) ||
        !query_num(query, "max_points", 1, 1e9, 2000, mp, err, len)) {
        return 422;
    }
    char channels[160] = "";
    if (rdc::query_get(query, "channels", channels, sizeof(channels)) == rdc::QueryStatus::too_long) {
        snprintf(err, len, "The list of channels is too long.");
        return 422;
    }
    return recorder_data(id, from, to, channels[0] ? channels : nullptr, mp > 5000 ? 5000 : static_cast<int>(mp), write,
                         ctx, err, len);
}
