#include "ota_github.h"

#include <ctype.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mem.h"
#include "ota.h"
#include "store.h"
#include "version.h"

static const char *TAG = "ota_github";

#define API_LATEST_URL "https://api.github.com/repos/" FIRMWARE_GITHUB_REPO "/releases/latest"
// "latest" never is a pre-release; the list has them, newest first (drafts only with a login).
// Five are enough: versions only go up, and it keeps the answer (with all notes) small.
#define API_LIST_URL "https://api.github.com/repos/" FIRMWARE_GITHUB_REPO "/releases?per_page=5"
#define PRERELEASE_KEY "prerelease"
#define USER_AGENT FIRMWARE_NAME "/" FIRMWARE_VERSION " (ESP32 OTA)"
#define API_MAX_BODY (128 * 1024) // the release JSON incl. notes; read into PSRAM
#define DL_CHUNK 4096
#define HTTP_TIMEOUT_MS 20000
#define MAX_REDIRECTS 5
#define DOWNLOAD_ATTEMPTS 3     // whole-download retries on a transport failure
#define DOWNLOAD_RETRY_MS 3000  // pause between them (let Wi-Fi recover)
// TLS handshake + flash writes: the stack must be internal RAM (flash writes) and roomy (TLS).
// 8 KB matches ESP-IDF's esp_https_ota example and VibraShock's ota_cloud task.
#define TASK_STACK 8192

typedef enum { JOB_CHECK, JOB_INSTALL } job_t;

static atomic_bool s_busy = false; // set by claim()
static volatile ota_github_phase_t s_phase = OTA_GH_IDLE;
static char s_err[160] = "";
static job_t s_job;

// The last check, for GET /api/ota/check. Written by the OTA task, read by httpd: copied under a
// spinlock (a plain memcpy of < 1 KB).
static portMUX_TYPE s_check_mux = portMUX_INITIALIZER_UNLOCKED;
static ota_github_check_t s_check;
static ota_github_check_state_t s_check_state = OTA_GH_CHECK_IDLE;

static void store_check(const ota_github_check_t *r, ota_github_check_state_t state) {
    taskENTER_CRITICAL(&s_check_mux);
    if (r != NULL) {
        s_check = *r;
    }
    s_check_state = state;
    taskEXIT_CRITICAL(&s_check_mux);
}

// --- versions --------------------------------------------------------------------------------------

typedef struct {
    long n[3];
    const char *pre; // pre-release suffix after '-', or NULL
} semver_t;

static void parse_ver(const char *s, semver_t *v) {
    v->n[0] = v->n[1] = v->n[2] = 0;
    v->pre = NULL;
    if (s == NULL) {
        return;
    }
    if (*s == 'v' || *s == 'V') {
        s++;
    }
    for (int i = 0; i < 3; i++) {
        char *end;
        v->n[i] = strtol(s, &end, 10);
        s = end;
        if (*s != '.') {
            break;
        }
        s++;
    }
    while (*s != '\0' && *s != '-' && *s != '+') {
        s++;
    }
    if (*s == '-') {
        v->pre = s + 1;
    }
}

int ota_github_compare_versions(const char *a, const char *b) {
    semver_t va, vb;
    parse_ver(a, &va);
    parse_ver(b, &vb);
    for (int i = 0; i < 3; i++) {
        if (va.n[i] != vb.n[i]) {
            return va.n[i] > vb.n[i] ? 1 : -1;
        }
    }
    if (va.pre == NULL && vb.pre == NULL) {
        return 0;
    }
    if (va.pre == NULL) {
        return 1; // release > pre-release
    }
    if (vb.pre == NULL) {
        return -1;
    }
    int c = strcmp(va.pre, vb.pre);
    return c > 0 ? 1 : (c < 0 ? -1 : 0);
}

// --- HTTP ------------------------------------------------------------------------------------------

static esp_http_client_handle_t client_new(const char *url) {
    esp_http_client_config_t cfg = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = HTTP_TIMEOUT_MS,
        .user_agent = USER_AGENT, // GitHub's API refuses requests without one
        .keep_alive_enable = false,
        // The redirect to the download host carries a long signed URL: the request line and the
        // Location header need more than the 512-byte defaults.
        .buffer_size = 4096,
        .buffer_size_tx = 2048,
    };
    return esp_http_client_init(&cfg);
}

static void client_free(esp_http_client_handle_t c) {
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
}

static bool is_redirect(int status) {
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

// Opens the request and follows redirects (esp_http_client follows them only in perform()).
// Returns the final HTTP status, or -1 on a transport failure (err set).
static int open_follow(esp_http_client_handle_t c, int64_t *content_len, char *err,
                       size_t err_len) {
    for (int hop = 0; hop <= MAX_REDIRECTS; hop++) {
        esp_err_t e = esp_http_client_open(c, 0);
        if (e != ESP_OK) {
            snprintf(err, err_len, "Could not connect to GitHub (%s).", esp_err_to_name(e));
            return -1;
        }
        int64_t len = esp_http_client_fetch_headers(c);
        if (len < 0) {
            snprintf(err, err_len, "GitHub did not answer properly.");
            return -1;
        }
        int status = esp_http_client_get_status_code(c);
        if (!is_redirect(status)) {
            *content_len = len;
            return status;
        }
        if (esp_http_client_set_redirection(c) != ESP_OK) {
            snprintf(err, err_len, "GitHub sent a redirect that could not be followed.");
            return -1;
        }
        int flushed = 0;
        esp_http_client_flush_response(c, &flushed); // discard the redirect body
    }
    snprintf(err, err_len, "Too many redirects.");
    return -1;
}

static void status_error(int status, char *err, size_t err_len) {
    if (status == 404) {
        snprintf(err, err_len, "No release has been published yet.");
    } else if (status == 403 || status == 429) {
        snprintf(err, err_len, "GitHub refused the request (rate limit?). Try again later.");
    } else {
        snprintf(err, err_len, "GitHub answered with HTTP %d.", status);
    }
}

// --- check -----------------------------------------------------------------------------------------

// Reads one release object. False when it has no version tag.
static bool read_release(const cJSON *rel, ota_github_check_t *r) {
    const cJSON *tag = cJSON_GetObjectItemCaseSensitive(rel, "tag_name");
    if (!cJSON_IsString(tag) || tag->valuestring == NULL) {
        return false;
    }
    const char *ver = tag->valuestring;
    if (*ver == 'v' || *ver == 'V') {
        ver++;
    }
    snprintf(r->latest, sizeof(r->latest), "%s", ver);
    r->prerelease = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(rel, "prerelease"));
    r->page_url[0] = '\0';
    const cJSON *page = cJSON_GetObjectItemCaseSensitive(rel, "html_url");
    if (cJSON_IsString(page) && page->valuestring != NULL) {
        snprintf(r->page_url, sizeof(r->page_url), "%s", page->valuestring);
    }
    r->asset_url[0] = '\0';
    r->size = 0;
    char want[64];
    snprintf(want, sizeof(want), "%s-v%s.bin", FIRMWARE_NAME, r->latest);
    const cJSON *assets = cJSON_GetObjectItemCaseSensitive(rel, "assets");
    const cJSON *asset;
    cJSON_ArrayForEach(asset, assets) {
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(asset, "name");
        if (!cJSON_IsString(name) || name->valuestring == NULL ||
            strcmp(name->valuestring, want) != 0) {
            continue;
        }
        const cJSON *url = cJSON_GetObjectItemCaseSensitive(asset, "browser_download_url");
        const cJSON *size = cJSON_GetObjectItemCaseSensitive(asset, "size");
        if (cJSON_IsString(url) && url->valuestring != NULL &&
            strlen(url->valuestring) < sizeof(r->asset_url)) {
            snprintf(r->asset_url, sizeof(r->asset_url), "%s", url->valuestring);
        }
        if (cJSON_IsNumber(size) && size->valuedouble > 0) {
            r->size = (uint32_t)size->valuedouble;
        }
        break;
    }
    return true;
}

// The highest version of a list of releases. False when none has a version tag.
static bool read_newest(const cJSON *list, ota_github_check_t *r) {
    const cJSON *best = NULL;
    const char *best_tag = NULL;
    const cJSON *rel;
    cJSON_ArrayForEach(rel, list) {
        const cJSON *tag = cJSON_GetObjectItemCaseSensitive(rel, "tag_name");
        if (cJSON_IsString(tag) && tag->valuestring != NULL &&
            (best == NULL || ota_github_compare_versions(tag->valuestring, best_tag) > 0)) {
            best = rel;
            best_tag = tag->valuestring;
        }
    }
    return best != NULL && read_release(best, r);
}

static void do_check(ota_github_check_t *r) {
    memset(r, 0, sizeof(*r));
    snprintf(r->current, sizeof(r->current), "%s", FIRMWARE_VERSION);

    const bool prereleases = ota_github_get_prereleases();
    esp_http_client_handle_t c = client_new(prereleases ? API_LIST_URL : API_LATEST_URL);
    if (c == NULL) {
        snprintf(r->error, sizeof(r->error), "Out of memory.");
        return;
    }
    esp_http_client_set_header(c, "Accept", "application/vnd.github+json");
    esp_http_client_set_header(c, "X-GitHub-Api-Version", "2022-11-28");

    int64_t clen = 0;
    int status = open_follow(c, &clen, r->error, sizeof(r->error));
    if (status < 0) {
        client_free(c);
        return;
    }
    if (status != 200) {
        status_error(status, r->error, sizeof(r->error));
        client_free(c);
        return;
    }
    char *body = mem_alloc_ext(API_MAX_BODY);
    if (body == NULL) {
        snprintf(r->error, sizeof(r->error), "Out of memory.");
        client_free(c);
        return;
    }
    int total = 0;
    for (;;) {
        int n = esp_http_client_read(c, body + total, API_MAX_BODY - 1 - total);
        if (n <= 0) {
            break;
        }
        total += n;
        if (total >= API_MAX_BODY - 1) {
            break;
        }
    }
    body[total] = '\0';
    client_free(c);

    cJSON *root = cJSON_Parse(body);
    free(body);
    if (root == NULL) {
        snprintf(r->error, sizeof(r->error), "GitHub's answer could not be read.");
        return;
    }
    const bool none = prereleases && cJSON_IsArray(root) && cJSON_GetArraySize(root) == 0;
    const bool found = prereleases ? read_newest(root, r) : read_release(root, r);
    cJSON_Delete(root);
    if (!found) {
        snprintf(r->error, sizeof(r->error), "%s",
                 none ? "No release has been published yet." : "The latest release has no version tag.");
        return;
    }
    r->ok = true;
    r->newer = ota_github_compare_versions(r->latest, r->current) > 0;
    ESP_LOGI(TAG, "latest %s %s (running %s)%s", r->prerelease ? "pre-release" : "release",
             r->latest, r->current, r->asset_url[0] ? "" : ", no matching .bin asset");
}

// --- download --------------------------------------------------------------------------------------

// 1 = installed (reboot next), 0 = transport failure worth a retry, -1 = fatal.
static int download_once(const char *url, char *err, size_t err_len) {
    esp_http_client_handle_t c = client_new(url);
    if (c == NULL) {
        snprintf(err, err_len, "Out of memory.");
        return 0;
    }
    int64_t clen = 0;
    int status = open_follow(c, &clen, err, err_len);
    if (status < 0) {
        client_free(c);
        return 0;
    }
    if (status != 200) {
        status_error(status, err, err_len);
        client_free(c);
        return -1;
    }
    if (!ota_begin(clen > 0 ? (uint32_t)clen : 0, OTA_SRC_GITHUB, err, err_len)) {
        client_free(c);
        return -1; // blocked, busy or no slot: a retry will not help
    }
    uint8_t *buf = malloc(DL_CHUNK);
    if (buf == NULL) {
        ota_abort("Out of memory.");
        client_free(c);
        snprintf(err, err_len, "Out of memory.");
        return 0;
    }
    bool stream_ok = true;
    bool write_failed = false;
    for (;;) {
        int n = esp_http_client_read(c, (char *)buf, DL_CHUNK);
        if (n < 0) {
            stream_ok = false;
            break;
        }
        if (n == 0) {
            break;
        }
        if (!ota_write(buf, (size_t)n)) {
            write_failed = true;
            break;
        }
    }
    free(buf);
    bool complete = stream_ok && !write_failed && esp_http_client_is_complete_data_received(c);
    client_free(c);

    ota_status_t st;
    if (write_failed) {
        ota_get_status(&st);
        snprintf(err, err_len, "%s", st.error[0] ? st.error : "Writing to flash failed.");
        return -1;
    }
    if (!complete) {
        ota_abort("The download was interrupted.");
        snprintf(err, err_len, "The download was interrupted.");
        return 0;
    }
    if (!ota_end()) {
        ota_get_status(&st);
        snprintf(err, err_len, "%s", st.error[0] ? st.error : "The image was refused.");
        return -1;
    }
    return 1;
}

// --- task ------------------------------------------------------------------------------------------

// The version the user chose to install: with releases published automatically, a newer one can
// appear between the check on the page and the click.
static char s_want[sizeof(((ota_github_check_t *)0)->latest)];

static void ota_task(void *arg) {
    (void)arg;
    static ota_github_check_t r; // ~800 bytes: kept off the task stack
    // An install reports "downloading" from the start (its check is part of it), so the UI never
    // sees "idle" while an install runs.
    s_phase = s_job == JOB_INSTALL ? OTA_GH_DOWNLOADING : OTA_GH_CHECKING;
    store_check(NULL, OTA_GH_CHECK_CHECKING);
    do_check(&r);
    store_check(&r, r.ok ? OTA_GH_CHECK_DONE : OTA_GH_CHECK_ERROR); // installs record it too

    if (s_job == JOB_CHECK) {
        s_phase = OTA_GH_IDLE;
        s_busy = false;
        vTaskDelete(NULL);
        return;
    }

    char err[160] = "";
    int result = -1;
    if (!r.ok) {
        snprintf(err, sizeof(err), "%s", r.error);
    } else if (strcmp(r.latest, s_want) != 0) {
        snprintf(err, sizeof(err), "GitHub now offers version %s instead of %s. Nothing was installed.", r.latest, s_want);
    } else if (!r.newer) {
        snprintf(err, sizeof(err), "Version %s is already the latest.", r.current);
    } else if (r.asset_url[0] == '\0') {
        snprintf(err, sizeof(err), "Release %s has no %s-v%s.bin file.", r.latest, FIRMWARE_NAME,
                 r.latest);
    } else {
        ESP_LOGI(TAG, "installing %s", r.latest);
        for (int attempt = 1; attempt <= DOWNLOAD_ATTEMPTS; attempt++) {
            result = download_once(r.asset_url, err, sizeof(err));
            if (result != 0) {
                break;
            }
            ESP_LOGW(TAG, "download attempt %d/%d failed: %s", attempt, DOWNLOAD_ATTEMPTS, err);
            if (attempt < DOWNLOAD_ATTEMPTS) {
                vTaskDelay(pdMS_TO_TICKS(DOWNLOAD_RETRY_MS));
            }
        }
    }
    if (result > 0) {
        s_err[0] = '\0';
        s_phase = OTA_GH_DONE; // the UI shows "done" until the reboot
        ota_schedule_reboot(); // s_busy stays true: the reboot ends it
        vTaskDelete(NULL);
        return;
    }
    snprintf(s_err, sizeof(s_err), "%s", err[0] ? err : "The update failed.");
    ESP_LOGW(TAG, "install failed: %s", s_err);
    s_phase = OTA_GH_IDLE;
    s_busy = false;
    vTaskDelete(NULL);
}

// One job at a time. The web server and Benchlink ask from different tasks: the exchange lets only one
// of them through, and only that one may write s_job and s_want.
static bool claim(char *err, size_t err_len) {
    // ota_busy() also covers "installed, waiting for the reboot": no second update then.
    if (ota_busy() || atomic_exchange(&s_busy, true)) {
        snprintf(err, err_len, "An update or check is already running, or the controller is about to restart.");
        return false;
    }
    return true;
}

static bool start(job_t job, char *err, size_t err_len) { // after claim()
    s_job = job;
    if (job == JOB_INSTALL) {
        s_err[0] = '\0';
    }
    if (xTaskCreate(ota_task, "ota_github", TASK_STACK, NULL, 5, NULL) != pdPASS) {
        s_busy = false;
        size_t freeb = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        snprintf(err, err_len, "Not enough memory: %u KB internal RAM free, largest block %u KB.",
                 (unsigned)(freeb / 1024), (unsigned)(largest / 1024));
        return false;
    }
    return true;
}

bool ota_github_start_check(char *err, size_t err_len) {
    return claim(err, err_len) && start(JOB_CHECK, err, err_len);
}

void ota_github_get_check(ota_github_check_t *out, ota_github_check_state_t *state) {
    taskENTER_CRITICAL(&s_check_mux);
    *out = s_check;
    *state = s_check_state;
    taskEXIT_CRITICAL(&s_check_mux);
    if (out->current[0] == '\0') {
        snprintf(out->current, sizeof(out->current), "%s", FIRMWARE_VERSION);
    }
}

bool ota_github_get_prereleases(void) {
    return store_get_u8(STORE_NS_OTA, PRERELEASE_KEY, 0) != 0;
}

bool ota_github_set_prereleases(bool on, char *err, size_t err_len) {
    if (on == ota_github_get_prereleases()) {
        return true;
    }
    if (s_busy || ota_busy()) {
        snprintf(err, err_len, "An update or check is running. Try again when it is done.");
        return false;
    }
    if (!store_set_u8(STORE_NS_OTA, PRERELEASE_KEY, on ? 1 : 0)) {
        snprintf(err, err_len, "The setting could not be saved.");
        return false;
    }
    store_check(NULL, OTA_GH_CHECK_IDLE);
    return true;
}

bool ota_github_start_install(const char *version, char *err, size_t err_len) {
    if (!claim(err, err_len)) { // s_want belongs to the running job
        return false;
    }
    snprintf(s_want, sizeof(s_want), "%s", version);
    return start(JOB_INSTALL, err, err_len);
}

void ota_github_get_status(ota_github_phase_t *phase, char *err, size_t err_len) {
    if (phase != NULL) {
        *phase = s_phase;
    }
    if (err != NULL && err_len > 0) {
        snprintf(err, err_len, "%s", s_err);
    }
}
