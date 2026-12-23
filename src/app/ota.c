// OTA core, ported from VibraShock (src/ota.c). Changes: cross-task locking (the upload runs on
// the httpd task, the GitHub download on its own task), a blocker hook instead of a recorder
// check, sequential erase (esp_ota_begin returns at once instead of erasing 3 MB first).

#include "ota.h"
#include "benchlink_service.h"
#include "recorder.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "ota_token.h"

static const char *TAG = "ota";

static const char s_ota_token[] = OTA_UPDATE_TOKEN;
#define OTA_TOKEN_LEN (sizeof(s_ota_token) - 1)
#define OTA_TOKEN_MAX 96
_Static_assert(OTA_TOKEN_LEN < OTA_TOKEN_MAX, "OTA update token is too long");

// Session state. The writer (one task at a time) owns the handle and the token scan; the status
// fields are read by the httpd task, so they are copied under the lock.
static SemaphoreHandle_t s_lock;
static StaticSemaphore_t s_lock_buf;
static ota_state_t s_state = OTA_IDLE;
static ota_source_t s_source = OTA_SRC_UPLOAD;
static esp_ota_handle_t s_handle = 0;
static const esp_partition_t *s_target = NULL;
static uint32_t s_written = 0;
static uint32_t s_total = 0;
static char s_error[96] = "";
static ota_blocker_fn s_blocker = NULL;

static bool s_token_found = false;
static uint8_t s_token_tail[OTA_TOKEN_MAX];
static size_t s_token_tail_len = 0;

// Boot watchdog for a fresh update: while the running image is still "pending verify", a hang
// before ota_mark_valid() (a deadlock rather than a crash) would never roll back. A one-shot
// timer restarts the device after this long; the bootloader then goes back to the old image.
#define BOOT_VERIFY_TIMEOUT_US (90LL * 1000 * 1000)
static esp_timer_handle_t s_verify_timer = NULL;

static void verify_timeout(void *arg) {
    (void)arg;
    ESP_LOGE(TAG, "new firmware did not finish booting in 90 s: restarting to roll back");
    esp_restart();
}

static void arm_verify_timer(void) {
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t st;
    if (run == NULL || esp_ota_get_state_partition(run, &st) != ESP_OK || st != ESP_OTA_IMG_PENDING_VERIFY) {
        return;
    }
    const esp_timer_create_args_t args = {
        .callback = verify_timeout,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "ota_verify",
        .skip_unhandled_events = true,
    };
    if (esp_timer_create(&args, &s_verify_timer) == ESP_OK &&
        esp_timer_start_once(s_verify_timer, BOOT_VERIFY_TIMEOUT_US) == ESP_OK) {
        ESP_LOGW(TAG, "new firmware on trial: it must finish booting within 90 s");
    }
}

void ota_init(void) {
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutexStatic(&s_lock_buf); // static: cannot fail
        arm_verify_timer();
    }
}

static void lock(void) {
    ota_init(); // in case a caller comes before app_main's ota_init()
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void unlock(void) {
    xSemaphoreGive(s_lock);
}

// Caller holds the lock.
static void fail_locked(const char *msg) {
    snprintf(s_error, sizeof(s_error), "%s", msg);
    s_state = OTA_ERROR;
    ESP_LOGW(TAG, "%s", msg);
}

static bool find_bytes(const uint8_t *hay, size_t hlen, const uint8_t *needle, size_t nlen) {
    if (nlen == 0 || hlen < nlen) {
        return false;
    }
    for (size_t i = 0; i + nlen <= hlen; i++) {
        if (hay[i] == needle[0] && memcmp(hay + i, needle, nlen) == 0) {
            return true;
        }
    }
    return false;
}

// Finds the token even when it straddles two chunks (keeps the last TOKEN_LEN-1 bytes).
static void scan_for_token(const uint8_t *data, size_t len) {
    if (OTA_TOKEN_LEN == 0 || s_token_found) {
        return;
    }
    const uint8_t *tok = (const uint8_t *)s_ota_token;
    size_t keep = OTA_TOKEN_LEN - 1;
    if (s_token_tail_len > 0) {
        uint8_t boundary[OTA_TOKEN_MAX * 2];
        size_t take = len < keep ? len : keep;
        memcpy(boundary, s_token_tail, s_token_tail_len);
        memcpy(boundary + s_token_tail_len, data, take);
        if (find_bytes(boundary, s_token_tail_len + take, tok, OTA_TOKEN_LEN)) {
            s_token_found = true;
            return;
        }
    }
    if (find_bytes(data, len, tok, OTA_TOKEN_LEN)) {
        s_token_found = true;
        return;
    }
    if (len >= keep) {
        memcpy(s_token_tail, data + len - keep, keep);
        s_token_tail_len = keep;
    } else {
        uint8_t tmp[OTA_TOKEN_MAX * 2];
        size_t combined = s_token_tail_len + len;
        memcpy(tmp, s_token_tail, s_token_tail_len);
        memcpy(tmp + s_token_tail_len, data, len);
        size_t start = combined > keep ? combined - keep : 0;
        s_token_tail_len = combined - start;
        memcpy(s_token_tail, tmp + start, s_token_tail_len);
    }
}

void ota_set_blocker(ota_blocker_fn fn) {
    s_blocker = fn;
}

bool ota_begin(uint32_t total_bytes, ota_source_t source, char *err, size_t err_len) {
    lock();
    if (s_state == OTA_WRITING) {
        unlock();
        snprintf(err, err_len, "An update is already running.");
        return false;
    }
    if (s_state == OTA_DONE) {
        // The new image is already set for the next boot; a second update would write the slot
        // the bootloader is about to start.
        unlock();
        snprintf(err, err_len, "New firmware is installed and the controller is about to restart.");
        return false;
    }
    char why[96] = "";
    if (s_blocker != NULL && s_blocker(why, sizeof(why))) {
        fail_locked(why[0] ? why : "The output is in use. Stop it first.");
        snprintf(err, err_len, "%s", s_error);
        unlock();
        return false;
    }
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    if (next == NULL) {
        fail_locked("This device has no second firmware slot. Flash the OTA layout over USB once.");
        snprintf(err, err_len, "%s", s_error);
        unlock();
        return false;
    }
    if (total_bytes > next->size) {
        fail_locked("The image is larger than the firmware slot.");
        snprintf(err, err_len, "%s", s_error);
        unlock();
        return false;
    }
    // Sequential writes: erase sector by sector while writing, so begin returns at once.
    esp_err_t e = esp_ota_begin(next, OTA_WITH_SEQUENTIAL_WRITES, &s_handle);
    if (e != ESP_OK) {
        char msg[80];
        snprintf(msg, sizeof(msg), "The update could not start (%s).", esp_err_to_name(e));
        fail_locked(msg);
        snprintf(err, err_len, "%s", s_error);
        unlock();
        return false;
    }
    s_target = next;
    s_source = source;
    s_written = 0;
    s_total = total_bytes;
    s_error[0] = '\0';
    s_token_found = false;
    s_token_tail_len = 0;
    s_state = OTA_WRITING;
    unlock();
    ESP_LOGI(TAG, "writing %s (%lu bytes)", next->label, (unsigned long)total_bytes);
    return true;
}

bool ota_write(const void *data, size_t len) {
    // Only the session's writer calls this, so the handle needs no lock; the counters do.
    if (s_state != OTA_WRITING) {
        return false;
    }
    esp_err_t e = esp_ota_write(s_handle, data, len);
    if (e != ESP_OK) {
        esp_ota_abort(s_handle);
        lock();
        fail_locked("Writing to flash failed.");
        unlock();
        return false;
    }
    scan_for_token((const uint8_t *)data, len);
    lock();
    s_written += (uint32_t)len;
    unlock();
    return true;
}

bool ota_end(void) {
    if (s_state != OTA_WRITING) {
        return false;
    }
    if (OTA_TOKEN_LEN > 0 && !s_token_found) {
        esp_ota_abort(s_handle);
        lock();
        fail_locked("This is not an RD6024 controller build (its update token is missing).");
        unlock();
        return false;
    }
    esp_err_t e = esp_ota_end(s_handle); // checks magic, segments, SHA-256; frees the handle
    if (e != ESP_OK) {
        lock();
        fail_locked(e == ESP_ERR_OTA_VALIDATE_FAILED ? "The image is damaged or not a valid build."
                                                      : "The update could not be finished.");
        unlock();
        return false;
    }
    e = esp_ota_set_boot_partition(s_target);
    lock();
    if (e != ESP_OK) {
        fail_locked("The new firmware could not be selected for the next boot.");
        unlock();
        return false;
    }
    s_state = OTA_DONE;
    unlock();
    ESP_LOGI(TAG, "update written to %s", s_target->label);
    return true;
}

void ota_abort(const char *reason) {
    lock();
    if (s_state == OTA_WRITING) {
        esp_ota_abort(s_handle);
        fail_locked(reason != NULL ? reason : "The update was cancelled.");
    }
    unlock();
}

void ota_get_status(ota_status_t *out) {
    memset(out, 0, sizeof(*out));
    lock();
    out->state = s_state;
    out->source = s_source;
    out->bytes_written = s_written;
    out->total_bytes = s_total;
    snprintf(out->error, sizeof(out->error), "%s", s_error);
    unlock();
    const esp_partition_t *run = esp_ota_get_running_partition();
    if (run != NULL) {
        snprintf(out->running_partition, sizeof(out->running_partition), "%s", run->label);
    }
    out->available = esp_ota_get_next_update_partition(NULL) != NULL;
}

bool ota_busy(void) {
    lock();
    bool busy = s_state == OTA_WRITING || s_state == OTA_DONE;
    unlock();
    return busy;
}

void ota_mark_valid(void) {
    if (s_verify_timer != NULL) {
        esp_timer_stop(s_verify_timer);
        esp_timer_delete(s_verify_timer);
        s_verify_timer = NULL;
    }
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t st;
    if (run != NULL && esp_ota_get_state_partition(run, &st) == ESP_OK &&
        st == ESP_OTA_IMG_PENDING_VERIFY) {
        esp_ota_mark_app_valid_cancel_rollback();
        ESP_LOGI(TAG, "new firmware confirmed (rollback cancelled)");
    }
}

// The reboot task's stack (internal RAM). Its deepest path is esp_restart(): the shutdown
// handlers run on this task (esp_wifi_stop among them, with its event posting and logging), and
// the log line below (vprintf, about 1 KB). The recorder flush itself only queues a preallocated
// command and waits (a few hundred bytes). 2,048 B left no margin for the log line and Wi-Fi's
// shutdown together; 4,096 B does. The high-water mark is logged before the restart.
#define REBOOT_TASK_STACK 4096

static void reboot_task(void *arg) {
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(1500)); // let the HTTP answer reach the browser first
    benchlink_hold_for_reboot(25000); // a pairing that is running (15 s, and the name server)
    // A clean reboot: the running recording and the long history write what they hold (at most a
    // few blocks; the recorder task does the writing, this task only waits).
    recorder_flush_for_reboot(5000);
    ESP_LOGI(TAG, "reboot task stack: %u of %u bytes never used", (unsigned)uxTaskGetStackHighWaterMark(NULL),
             (unsigned)REBOOT_TASK_STACK);
    esp_restart();
}

void ota_schedule_reboot(void) {
    xTaskCreate(reboot_task, "reboot", REBOOT_TASK_STACK, NULL, 5, NULL);
}
