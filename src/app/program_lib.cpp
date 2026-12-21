// The programs library on /data (program_lib.h).

#include "program_lib.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <new>
#include <sys/stat.h>

#include "charge_link.h"  // parse_utc_iso8601
#include "crc32.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "fs.h"
#include "json_reader.h"
#include "mem.h"
#include "program_builtin.h"
#include "psu_run.h"
#include "text_buf.h"
#include "timeutil.h"

namespace {

const char *TAG = "programs";
constexpr const char *kDir = FS_BASE "/programs";
constexpr const char *kIndexPath = FS_BASE "/programs/index.json";
constexpr int kFormat = 1;
// A stored file holds the program as the core wrote it back, which can be longer than what was
// sent (defaults filled in), plus the wrapper.
constexpr size_t kFileMaxBytes = 96 * 1024;

struct ProgramInfo {
    char id[kProgramIdSize] = "";
    char name[rdc::kProgramNameSize] = "";
    char *notes = nullptr; // PSRAM, or nullptr for none
    bool builtin = false;
    uint16_t steps = 0;
    uint16_t measures = 0;
    int64_t max_duration_ms = 0;
    bool end_hold = false;
    int64_t created_unix_ms = 0; // 0 = the clock was not set (or built in)
    uint32_t number = 0;         // n of "p<n>" (saved ones)
    uint32_t revision = 0;       // CRC-32 of the stored file's bytes (built in: of its text)
};

constexpr size_t kMaxBuiltin = 32;

struct Library {
    ProgramInfo builtin[kMaxBuiltin];
    size_t builtin_count = 0;
    ProgramInfo saved[kMaxSavedPrograms]; // in creation order (by number)
    size_t saved_count = 0;
    uint32_t next_id = 1;
};

StaticSemaphore_t g_mtx_buf;
SemaphoreHandle_t g_mtx = nullptr;
Library *g_lib = nullptr; // PSRAM
bool g_ready = false;     // saved programs available (the file system is mounted and readable)
const char *g_unavailable = nullptr;

class LibLock {
 public:
    LibLock() { xSemaphoreTake(g_mtx, portMAX_DELAY); }
    ~LibLock() { xSemaphoreGive(g_mtx); }
    LibLock(const LibLock &) = delete;
    LibLock &operator=(const LibLock &) = delete;
};

char *dup_text(const char *s) {
    if (s == nullptr || s[0] == '\0') {
        return nullptr;
    }
    const size_t n = strlen(s);
    char *d = static_cast<char *>(mem_alloc_ext(n + 1));
    if (d != nullptr) {
        memcpy(d, s, n + 1);
    }
    return d;
}

void set_notes(ProgramInfo &i, const char *notes) {
    free(i.notes);
    i.notes = dup_text(notes);
}

void fill_info(ProgramInfo &i, const rdc::Program &p) {
    snprintf(i.name, sizeof(i.name), "%s", p.name);
    i.steps = p.step_count;
    i.measures = 0;
    for (size_t k = 0; k < p.step_count; k++) {
        if (p.steps[k].kind == rdc::StepKind::measure) {
            i.measures++;
        }
    }
    i.max_duration_ms = p.max_duration_ms;
    i.end_hold = p.end == rdc::EndState::hold;
}

void add_utc(cJSON *o, const char *key, int64_t unix_ms) {
    char iso[32];
    if (unix_ms > 0 && time_format_iso(unix_ms, iso, sizeof(iso))) {
        cJSON_AddStringToObject(o, key, iso);
    } else {
        cJSON_AddNullToObject(o, key);
    }
}

cJSON *info_json(const ProgramInfo &i) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "id", i.id);
    cJSON_AddStringToObject(o, "name", i.name);
    cJSON_AddStringToObject(o, "notes", i.notes != nullptr ? i.notes : "");
    cJSON_AddBoolToObject(o, "builtin", i.builtin);
    cJSON_AddNumberToObject(o, "steps", i.steps);
    cJSON_AddNumberToObject(o, "max_duration_s", static_cast<double>(i.max_duration_ms) / 1000.0);
    cJSON_AddStringToObject(o, "end", i.end_hold ? "hold" : "off");
    cJSON_AddNumberToObject(o, "measures", i.measures);
    add_utc(o, "created_utc", i.builtin ? 0 : i.created_unix_ms);
    char rev[9];
    rdc::crc32_hex(i.revision, rev, sizeof(rev));
    cJSON_AddStringToObject(o, "revision", rev);
    return o;
}

// "p12" -> 12; 0 when it is not a saved program's id.
uint32_t saved_number(const char *id) {
    if (id == nullptr || id[0] != 'p' || id[1] < '1' || id[1] > '9') {
        return 0;
    }
    char *end = nullptr;
    const unsigned long n = strtoul(id + 1, &end, 10);
    if (*end != '\0' || n >= 1000000000UL) {
        return 0;
    }
    return static_cast<uint32_t>(n);
}

void file_path(uint32_t n, char *out, size_t len) {
    snprintf(out, len, "%s/p%lu.json", kDir, static_cast<unsigned long>(n));
}

ProgramInfo *find_saved_locked(const char *id) {
    for (size_t k = 0; k < g_lib->saved_count; k++) {
        if (strcmp(g_lib->saved[k].id, id) == 0) {
            return &g_lib->saved[k];
        }
    }
    return nullptr;
}

int find_builtin_locked(const char *id) {
    for (size_t k = 0; k < g_lib->builtin_count; k++) {
        if (strcmp(g_lib->builtin[k].id, id) == 0) {
            return static_cast<int>(k);
        }
    }
    return -1;
}

bool save_index_locked() {
    char text[64];
    snprintf(text, sizeof(text), "{\"format\":%d,\"next_id\":%lu}", kFormat, static_cast<unsigned long>(g_lib->next_id));
    return fs_write_atomic(kIndexPath, text, strlen(text));
}

// The whole file of a saved program.
bool write_file(uint32_t n, const char *id, int64_t created_unix_ms, const rdc::Program &p, const char *notes,
                uint32_t *revision) {
    cJSON *prog = program_json(p, notes);
    if (prog == nullptr) {
        return false;
    }
    cJSON *f = cJSON_CreateObject();
    cJSON_AddNumberToObject(f, "format", kFormat);
    cJSON_AddStringToObject(f, "id", id);
    add_utc(f, "created_utc", created_unix_ms);
    cJSON_AddItemToObject(f, "program", prog);
    char *text = cJSON_PrintUnformatted(f);
    cJSON_Delete(f);
    if (text == nullptr) {
        return false;
    }
    char path[64];
    file_path(n, path, sizeof(path));
    const size_t len = strlen(text);
    const bool ok = fs_write_atomic(path, text, len);
    *revision = rdc::crc32(text, len);
    cJSON_free(text);
    return ok;
}

// The "program" object of a stored file (detached; the caller deletes it), or nullptr.
// *newer: the file has a newer format than this firmware reads. *revision (if not NULL): the CRC-32
// of the very bytes read.
cJSON *read_file_program(uint32_t n, int64_t *created, bool *newer, uint32_t *revision = nullptr) {
    *newer = false;
    char path[64];
    file_path(n, path, sizeof(path));
    size_t len = 0;
    char *text = fs_read_all(path, kFileMaxBytes, &len, nullptr);
    if (text == nullptr) {
        return nullptr;
    }
    if (revision != nullptr) {
        *revision = rdc::crc32(text, len);
    }
    cJSON *f = cJSON_Parse(text);
    free(text);
    const cJSON *format = cJSON_GetObjectItemCaseSensitive(f, "format");
    if (cJSON_IsNumber(format) && format->valuedouble > kFormat) {
        *newer = true;
        cJSON_Delete(f);
        return nullptr;
    }
    if (created != nullptr) {
        const cJSON *c = cJSON_GetObjectItemCaseSensitive(f, "created_utc");
        *created = cJSON_IsString(c) ? rdc::parse_utc_iso8601(c->valuestring).value_or(0) : 0;
    }
    cJSON *prog = cJSON_DetachItemFromObjectCaseSensitive(f, "program");
    cJSON_Delete(f);
    if (!cJSON_IsObject(prog)) {
        cJSON_Delete(prog);
        return nullptr;
    }
    return prog;
}

// Parses a program object (cJSON) with the core.
size_t parse_object(const cJSON *prog, rdc::Program &out, ProgramProblems &pr) {
    char *text = cJSON_PrintUnformatted(prog);
    if (text == nullptr) {
        program_problems_clear(pr);
        pr.count = 1;
        snprintf(pr.list[0].text, sizeof(pr.list[0].text), "Out of memory.");
        return 1;
    }
    const size_t n = program_parse(text, strlen(text), out, pr);
    cJSON_free(text);
    return n;
}

// A free name for a damaged file: p3.bad.json, then p3.bad2.json, ...
void bad_path(uint32_t n, char *out, size_t len) {
    snprintf(out, len, "%s/p%lu.bad.json", kDir, static_cast<unsigned long>(n));
    for (int k = 2; k < 100 && fs_exists(out); k++) {
        snprintf(out, len, "%s/p%lu.bad%d.json", kDir, static_cast<unsigned long>(n), k);
    }
}

// The highest n of every p<n>... file in the directory (damaged ones too): never reused.
uint32_t scan_dir(uint32_t *numbers, size_t max, size_t *count) {
    uint32_t best = 0;
    *count = 0;
    DIR *d = opendir(kDir);
    if (d == nullptr) {
        return 0;
    }
    while (const struct dirent *e = readdir(d)) {
        if (e->d_name[0] != 'p' || e->d_name[1] < '1' || e->d_name[1] > '9') {
            continue;
        }
        char *end = nullptr;
        const unsigned long n = strtoul(e->d_name + 1, &end, 10);
        if (end == e->d_name + 1 || n >= 1000000000UL) {
            continue;
        }
        if (n > best) {
            best = static_cast<uint32_t>(n);
        }
        if (strcmp(end, ".json") == 0 && *count < max) {
            numbers[(*count)++] = static_cast<uint32_t>(n);
        }
    }
    closedir(d);
    return best;
}

void load_builtin() {
    ext_ptr<rdc::Program> p = ext_new<rdc::Program>();
    ProgramProblems *pr = static_cast<ProgramProblems *>(mem_alloc_ext(sizeof(ProgramProblems)));
    if (!p || pr == nullptr) {
        free(pr);
        ESP_LOGW(TAG, "no memory for the built-in programs");
        return;
    }
    new (pr) ProgramProblems();
    for (size_t k = 0; k < rdc::builtin_program_count() && g_lib->builtin_count < kMaxBuiltin; k++) {
        size_t len = 0;
        const char *text = rdc::builtin_program_json(k, &len);
        if (program_parse(text, len, *p, *pr) != 0) {
            // test_host checks every one; this would be a build from unchecked files.
            ESP_LOGE(TAG, "built-in program %s is not valid: %s", rdc::builtin_program_id(k), pr->list[0].text);
            continue;
        }
        ProgramInfo &i = g_lib->builtin[g_lib->builtin_count++];
        snprintf(i.id, sizeof(i.id), "%s%s", kBuiltinPrefix, rdc::builtin_program_id(k));
        i.builtin = true;
        i.revision = rdc::crc32(text, len);
        fill_info(i, *p);
        cJSON *o = cJSON_ParseWithLength(text, len);
        const cJSON *notes = cJSON_GetObjectItemCaseSensitive(o, "notes");
        set_notes(i, cJSON_IsString(notes) ? notes->valuestring : nullptr);
        cJSON_Delete(o);
    }
    free(pr);
}

void load_saved() {
    uint32_t numbers[kMaxSavedPrograms * 2];
    size_t count = 0;
    const uint32_t highest = scan_dir(numbers, sizeof(numbers) / sizeof(numbers[0]), &count);
    std::sort(numbers, numbers + count);
    ext_ptr<rdc::Program> p = ext_new<rdc::Program>();
    ext_ptr<ProgramProblems> pr = ext_new<ProgramProblems>();
    if (!p || !pr) {
        ESP_LOGW(TAG, "no memory to read the saved programs");
        return;
    }
    int damaged = 0;
    for (size_t k = 0; k < count; k++) {
        const uint32_t n = numbers[k];
        if (g_lib->saved_count >= kMaxSavedPrograms) {
            ESP_LOGW(TAG, "more than %u programs on the flash: p%lu and later are not listed",
                     static_cast<unsigned>(kMaxSavedPrograms), static_cast<unsigned long>(n));
            break;
        }
        int64_t created = 0;
        bool newer = false;
        uint32_t revision = 0;
        cJSON *prog = read_file_program(n, &created, &newer, &revision);
        if (newer) {
            ESP_LOGW(TAG, "p%lu was written by a newer firmware: left as it is, not listed", static_cast<unsigned long>(n));
            continue;
        }
        if (prog == nullptr || parse_object(prog, *p, *pr) != 0) {
            // Kept for a person to look at; the id stays used (scan_dir counts it).
            char from[64], to[64];
            file_path(n, from, sizeof(from));
            bad_path(n, to, sizeof(to));
            ESP_LOGW(TAG, "p%lu cannot be used (%s): kept as %s", static_cast<unsigned long>(n),
                     prog == nullptr ? "damaged" : pr->list[0].text, to);
            rename(from, to);
            cJSON_Delete(prog);
            damaged++;
            continue;
        }
        ProgramInfo &i = g_lib->saved[g_lib->saved_count++];
        snprintf(i.id, sizeof(i.id), "p%lu", static_cast<unsigned long>(n));
        i.number = n;
        i.created_unix_ms = created;
        i.revision = revision;
        fill_info(i, *p);
        const cJSON *notes = cJSON_GetObjectItemCaseSensitive(prog, "notes");
        set_notes(i, cJSON_IsString(notes) ? notes->valuestring : nullptr);
        cJSON_Delete(prog);
    }
    if (damaged > 0) {
        char msg[160];
        snprintf(msg, sizeof(msg),
                 "%d saved program%s could not be read or are not valid with this firmware; kept on the flash as "
                 "programs/p<number>.bad.json and not listed.",
                 damaged, damaged == 1 ? "" : "s");
        psu_service_event(PSU_EV_WARNING, "programs_damaged", msg);
    }
    // next_id from the index, but never at or below an id on the flash.
    char *text = fs_read_all(kIndexPath, 256, nullptr, nullptr);
    if (text != nullptr) {
        cJSON *o = cJSON_Parse(text);
        free(text);
        const cJSON *next = cJSON_GetObjectItemCaseSensitive(o, "next_id");
        if (cJSON_IsNumber(next) && next->valuedouble >= 1 && next->valuedouble < 1e9) {
            g_lib->next_id = static_cast<uint32_t>(next->valuedouble);
        }
        cJSON_Delete(o);
    }
    if (highest >= g_lib->next_id) {
        g_lib->next_id = highest + 1;
    }
}

// The sentence for a write that failed: a full flash says so (the person can make room).
void write_failed_text(size_t need, char *err, size_t err_len) {
    size_t used = 0, total = 0;
    if (fs_usage(&used, &total) && total > used && total - used < need + 16 * 1024) {
        snprintf(err, err_len, "The controller's flash is full, so the program could not be saved. Delete saved "
                               "programs (or batteries) you no longer need and try again.");
        return;
    }
    snprintf(err, err_len, "The program could not be saved to the controller's flash.");
}

bool unavailable(char *err, size_t err_len) {
    if (g_ready) {
        return false;
    }
    snprintf(err, err_len, "%s",
             g_unavailable != nullptr ? g_unavailable : "Saved programs are not available: the controller's flash file system is not mounted.");
    return true;
}

// Parses a request body: the program and its notes. 200; 422 with *out = {"error", "problems"}.
int parse_body(const char *body, size_t len, rdc::Program &p, char *notes_out, size_t notes_len, cJSON **out,
               char *err, size_t err_len) {
    ext_ptr<ProgramProblems> pr = ext_new<ProgramProblems>();
    if (!pr) {
        return 500;
    }
    if (program_parse(body, len, p, *pr) != 0) {
        char sentence[200];
        program_problems_sentence(*pr, sentence, sizeof(sentence));
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "error", sentence);
        cJSON_AddItemToObject(o, "problems", program_problems_json(*pr));
        *out = o;
        return 422;
    }
    notes_out[0] = '\0';
    cJSON *o = cJSON_ParseWithLength(body, len);
    const cJSON *notes = cJSON_GetObjectItemCaseSensitive(o, "notes");
    if (cJSON_IsString(notes)) {
        snprintf(notes_out, notes_len, "%s", notes->valuestring);
    }
    cJSON_Delete(o);
    // The limit is on what is saved and returned (every default filled in, compact), so whatever GET
    // gives can always be saved again.
    cJSON *norm = program_json(p, notes_out);
    char *text = norm != nullptr ? cJSON_PrintUnformatted(norm) : nullptr;
    cJSON_Delete(norm);
    if (text == nullptr) {
        return 500;
    }
    const size_t size = strlen(text);
    cJSON_free(text);
    if (size > kProgramMaxBytes) {
        snprintf(err, err_len, "This program is %.1f KB once every default is filled in; at most %u KB can be saved.",
                 static_cast<double>(size) / 1024.0, static_cast<unsigned>(kProgramMaxBytes / 1024));
        return 413;
    }
    return 200;
}

} // namespace

// ---- the shared helpers ---------------------------------------------------------------------------

size_t program_parse(const char *json, size_t len, rdc::Program &out, ProgramProblems &problems) {
    program_problems_clear(problems);
    size_t want = len / 2 + 8;
    if (want > kProgramMaxTokens) {
        want = kProgramMaxTokens;
    }
    rdc::JsonToken *tokens = static_cast<rdc::JsonToken *>(mem_alloc_ext(want * sizeof(rdc::JsonToken)));
    if (tokens == nullptr) {
        problems.count = 1;
        snprintf(problems.list[0].text, sizeof(problems.list[0].text), "The controller has no memory to read the program now.");
        return 1;
    }
    problems.count = rdc::parse_program(json, len, tokens, want, out, problems.list, ProgramProblems::kMax);
    free(tokens);
    return problems.count;
}

void program_problems_sentence(const ProgramProblems &problems, char *out, size_t len) {
    if (problems.count == 0) {
        snprintf(out, len, "The program is valid.");
        return;
    }
    rdc::TextBuf t(out, len);
    t.s("The program is not valid: ").s(problems.list[0].text);
    if (problems.count > 1) {
        t.s(" (").i(static_cast<long long>(problems.count - 1)).s(problems.count == 2 ? " more problem)" : " more problems)");
    }
}

cJSON *program_problems_json(const ProgramProblems &problems) {
    cJSON *a = cJSON_CreateArray();
    for (size_t k = 0; k < problems.count && k < ProgramProblems::kMax; k++) {
        cJSON_AddItemToArray(a, cJSON_CreateString(problems.list[k].text));
    }
    return a;
}

cJSON *program_json(const rdc::Program &p, const char *notes) {
    for (size_t size = 64 * 1024; size <= 256 * 1024; size *= 4) {
        char *buf = static_cast<char *>(mem_alloc_ext(size));
        if (buf == nullptr) {
            return nullptr;
        }
        const size_t n = rdc::write_program_json(p, buf, size);
        cJSON *o = n > 0 ? cJSON_ParseWithLength(buf, n) : nullptr;
        free(buf);
        if (n == 0) {
            continue; // did not fit: once more with a larger buffer
        }
        if (o != nullptr && notes != nullptr && notes[0] != '\0') {
            cJSON_AddStringToObject(o, "notes", notes);
        }
        return o;
    }
    return nullptr;
}

// ---- the library ----------------------------------------------------------------------------------

bool program_lib_start(void) {
    if (g_mtx == nullptr) {
        g_mtx = xSemaphoreCreateMutexStatic(&g_mtx_buf);
    }
    void *mem = mem_calloc_ext(1, sizeof(Library));
    if (mem == nullptr) {
        ESP_LOGW(TAG, "no memory for the programs library");
        return false;
    }
    g_lib = new (mem) Library();
    load_builtin();
    if (!fs_ready()) {
        ESP_LOGW(TAG, "/data is not mounted: only the built-in programs are available");
        g_unavailable = "Saved programs are not available: the controller's flash file system is not mounted. The "
                        "built-in programs still work.";
        return false;
    }
    mkdir(kDir, 0775); // exists already after the first boot
    load_saved();
    g_ready = true;
    ESP_LOGI(TAG, "%u built-in and %u saved programs, next id p%lu", static_cast<unsigned>(g_lib->builtin_count),
             static_cast<unsigned>(g_lib->saved_count), static_cast<unsigned long>(g_lib->next_id));
    return true;
}

int program_lib_list(psu_write_fn write, void *ctx) {
    if (g_lib == nullptr) {
        const char *empty = "{\"programs\":[]}";
        return write(ctx, empty, strlen(empty));
    }
    LibLock lock;
    if (write(ctx, "{\"programs\":[", 13) != 0) {
        return -1;
    }
    bool first = true;
    auto one = [&](const ProgramInfo &i) {
        cJSON *o = info_json(i);
        char *text = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
        if (text == nullptr) {
            return -1;
        }
        int r = first ? 0 : write(ctx, ",", 1);
        if (r == 0) {
            r = write(ctx, text, strlen(text));
        }
        cJSON_free(text);
        first = false;
        return r;
    };
    for (size_t k = 0; k < g_lib->builtin_count; k++) {
        if (one(g_lib->builtin[k]) != 0) {
            return -1;
        }
    }
    for (size_t k = 0; k < g_lib->saved_count; k++) {
        if (one(g_lib->saved[k]) != 0) {
            return -1;
        }
    }
    return write(ctx, "]}", 2);
}

int program_lib_get(const char *id, cJSON **out, char *err, size_t err_len) {
    *out = nullptr;
    if (g_lib == nullptr) {
        snprintf(err, err_len, "There is no program with this id.");
        return 404;
    }
    ext_ptr<rdc::Program> p = ext_new<rdc::Program>();
    ext_ptr<ProgramProblems> pr = ext_new<ProgramProblems>();
    if (!p || !pr) {
        snprintf(err, err_len, "Out of memory.");
        return 500;
    }
    LibLock lock;
    const int b = find_builtin_locked(id);
    if (b >= 0) {
        const ProgramInfo &i = g_lib->builtin[b];
        const int k = rdc::find_builtin_program(id + strlen(kBuiltinPrefix));
        size_t len = 0;
        const char *text = rdc::builtin_program_json(static_cast<size_t>(k), &len);
        if (text == nullptr || program_parse(text, len, *p, *pr) != 0) {
            snprintf(err, err_len, "This built-in program cannot be read.");
            return 500;
        }
        cJSON *prog = program_json(*p, i.notes);
        if (prog == nullptr) {
            snprintf(err, err_len, "Out of memory.");
            return 500;
        }
        *out = cJSON_CreateObject();
        cJSON_AddItemToObject(*out, "program", prog);
        cJSON_AddItemToObject(*out, "info", info_json(i));
        return 200;
    }
    const ProgramInfo *i = g_ready ? find_saved_locked(id) : nullptr;
    if (i == nullptr) {
        snprintf(err, err_len, "There is no program with this id.");
        return 404;
    }
    bool newer = false;
    uint32_t revision = 0;
    cJSON *prog = read_file_program(i->number, nullptr, &newer, &revision);
    if (prog == nullptr) {
        snprintf(err, err_len, "The program could not be read from the controller's flash.");
        return 500;
    }
    ProgramInfo shown = *i;
    shown.revision = revision; // of the bytes this answer carries
    *out = cJSON_CreateObject();
    cJSON_AddItemToObject(*out, "program", prog); // stored as the core wrote it: every default filled in
    cJSON_AddItemToObject(*out, "info", info_json(shown));
    return 200;
}

int program_lib_create(const char *body, size_t len, cJSON **out, char *err, size_t err_len) {
    *out = nullptr;
    if (unavailable(err, err_len)) {
        return 503;
    }
    ext_ptr<rdc::Program> p = ext_new<rdc::Program>();
    char *notes = static_cast<char *>(mem_alloc_ext(len + 1)); // the notes are part of the body
    if (!p || notes == nullptr) {
        free(notes);
        snprintf(err, err_len, "Out of memory.");
        return 500;
    }
    int st = parse_body(body, len, *p, notes, len + 1, out, err, err_len);
    if (st != 200) {
        free(notes);
        if (st == 500) {
            snprintf(err, err_len, "Out of memory.");
        }
        return st;
    }
    LibLock lock;
    if (g_lib->saved_count >= kMaxSavedPrograms) {
        free(notes);
        snprintf(err, err_len, "The library is full (%u programs). Delete one first.",
                 static_cast<unsigned>(kMaxSavedPrograms));
        return 409;
    }
    const uint32_t n = g_lib->next_id;
    ProgramInfo i;
    snprintf(i.id, sizeof(i.id), "p%lu", static_cast<unsigned long>(n));
    i.number = n;
    i.created_unix_ms = time_unix_ms();
    fill_info(i, *p);
    // The id is used from here on, even if the program's own file cannot be written.
    g_lib->next_id = n + 1;
    if (!save_index_locked() || !write_file(n, i.id, i.created_unix_ms, *p, notes, &i.revision)) {
        free(notes);
        write_failed_text(len * 2, err, err_len);
        return 500;
    }
    set_notes(i, notes);
    free(notes);
    ProgramInfo &slot = g_lib->saved[g_lib->saved_count++];
    slot = i;
    i.notes = nullptr; // now owned by the slot
    *out = cJSON_CreateObject();
    cJSON_AddItemToObject(*out, "info", info_json(slot));
    return 200;
}

int program_lib_update(const char *id, const char *body, size_t len, cJSON **out, char *err, size_t err_len) {
    *out = nullptr;
    if (g_lib != nullptr) {
        LibLock lock;
        if (find_builtin_locked(id) >= 0) {
            snprintf(err, err_len, "A built-in program cannot be changed. Save it as a new program and change that one.");
            return 409;
        }
    }
    if (unavailable(err, err_len)) {
        return 503;
    }
    {
        LibLock lock;
        if (find_saved_locked(id) == nullptr) {
            snprintf(err, err_len, "There is no program with this id.");
            return 404;
        }
    }
    ext_ptr<rdc::Program> p = ext_new<rdc::Program>();
    char *notes = static_cast<char *>(mem_alloc_ext(len + 1)); // the notes are part of the body
    if (!p || notes == nullptr) {
        free(notes);
        snprintf(err, err_len, "Out of memory.");
        return 500;
    }
    int st = parse_body(body, len, *p, notes, len + 1, out, err, err_len);
    if (st != 200) {
        free(notes);
        if (st == 500) {
            snprintf(err, err_len, "Out of memory.");
        }
        return st;
    }
    LibLock lock;
    ProgramInfo *i = find_saved_locked(id);
    if (i == nullptr) {
        free(notes);
        snprintf(err, err_len, "There is no program with this id.");
        return 404;
    }
    // Checked and written under the library mutex: a start registers itself as pending under the
    // same mutex while it loads the file (program_lib_load), so either it loads these new bytes (and
    // a revision it was checked with no longer matches) or this answers 409.
    if (psu_run_program_busy(id)) {
        free(notes);
        snprintf(err, err_len, "This program is starting or running: stop it first.");
        return 409;
    }
    uint32_t revision = 0;
    if (!write_file(i->number, i->id, i->created_unix_ms, *p, notes, &revision)) {
        free(notes);
        write_failed_text(len * 2, err, err_len);
        return 500;
    }
    i->revision = revision;
    fill_info(*i, *p);
    set_notes(*i, notes);
    free(notes);
    *out = cJSON_CreateObject();
    cJSON_AddItemToObject(*out, "info", info_json(*i));
    return 200;
}

int program_lib_delete(const char *id, char *err, size_t err_len) {
    if (g_lib != nullptr) {
        LibLock lock;
        if (find_builtin_locked(id) >= 0) {
            snprintf(err, err_len, "A built-in program cannot be deleted.");
            return 409;
        }
    }
    if (unavailable(err, err_len)) {
        return 503;
    }
    LibLock lock;
    ProgramInfo *i = find_saved_locked(id);
    if (i == nullptr) {
        snprintf(err, err_len, "There is no program with this id.");
        return 404;
    }
    if (psu_run_program_busy(id)) { // as in update: under the library mutex
        snprintf(err, err_len, "This program is starting or running: stop it first.");
        return 409;
    }
    char path[64];
    file_path(i->number, path, sizeof(path));
    if (!fs_remove(path)) {
        snprintf(err, err_len, "The program could not be deleted from the controller's flash.");
        return 500;
    }
    free(i->notes);
    const size_t k = static_cast<size_t>(i - g_lib->saved);
    for (size_t j = k + 1; j < g_lib->saved_count; j++) {
        g_lib->saved[j - 1] = g_lib->saved[j];
    }
    g_lib->saved_count--;
    g_lib->saved[g_lib->saved_count] = ProgramInfo(); // its notes pointer moved down
    return 200;
}

int program_lib_load(const char *id, rdc::Program *out, uint32_t *revision, uint32_t *pending, char *err,
                     size_t err_len) {
    if (g_lib == nullptr) {
        snprintf(err, err_len, "There is no program with this id.");
        return 422;
    }
    ext_ptr<ProgramProblems> pr = ext_new<ProgramProblems>();
    if (!pr) {
        snprintf(err, err_len, "Out of memory.");
        return 500;
    }
    if (strncmp(id, kBuiltinPrefix, strlen(kBuiltinPrefix)) == 0) {
        const int k = rdc::find_builtin_program(id + strlen(kBuiltinPrefix));
        size_t len = 0;
        const char *text = k >= 0 ? rdc::builtin_program_json(static_cast<size_t>(k), &len) : nullptr;
        if (text == nullptr) {
            snprintf(err, err_len, "There is no built-in program with this id.");
            return 422;
        }
        *revision = rdc::crc32(text, len); // of the very text parsed
        if (program_parse(text, len, *out, *pr) != 0) {
            program_problems_sentence(*pr, err, err_len);
            return 422;
        }
        return 200;
    }
    if (saved_number(id) == 0) {
        snprintf(err, err_len, "There is no program with this id.");
        return 422;
    }
    if (unavailable(err, err_len)) {
        return 503;
    }
    LibLock lock;
    const ProgramInfo *i = find_saved_locked(id);
    if (i == nullptr) {
        snprintf(err, err_len, "There is no program with this id.");
        return 422;
    }
    if (pending != nullptr) {
        // A start: registered in the same critical section that reads the file, so no PUT or DELETE
        // can come between this load and the start (psu_run_program_busy).
        *pending = psu_run_begin_pending(id);
        if (*pending == 0) {
            snprintf(err, err_len, "Another start is on its way. Try again in a moment.");
            return 409;
        }
    }
    bool newer = false;
    // Read and parsed under the library mutex: the revision is that of the very bytes parsed.
    cJSON *prog = read_file_program(i->number, nullptr, &newer, revision);
    if (prog == nullptr) {
        snprintf(err, err_len, "The program could not be read from the controller's flash.");
        return 500;
    }
    const size_t n = parse_object(prog, *out, *pr);
    cJSON_Delete(prog);
    if (n != 0) {
        program_problems_sentence(*pr, err, err_len);
        return 422;
    }
    return 200;
}
