#include "admin.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "mbedtls/sha256.h"
#include "store.h"

static const char *TAG = "admin";

#define SALT_LEN 16
#define HASH_LEN 32
#define TOKEN_BYTES 16
#define MAX_SESSIONS 4
#define MAX_FAILS 5             // wrong PINs in a row before a lockout
#define LOCKOUT_FIRST_MS 30000  // the first lockout; each further round doubles it ...
#define LOCKOUT_MAX_MS 900000   // ... up to 15 min. A correct PIN resets it.
#define PIN_MIN_DIGITS 4
#define PIN_MAX_DIGITS 12

typedef struct {
    char token[TOKEN_BYTES * 2 + 1]; // "" = free slot
    int64_t expires_ms;
} session_t;

static SemaphoreHandle_t s_mutex;
static session_t s_sessions[MAX_SESSIONS];
static uint8_t s_salt[SALT_LEN];
static uint8_t s_hash[HASH_LEN];
static bool s_has_pin = false; // false: the default PIN is in effect
// The PIN can be switched off (owner's choice, PLAN D17): then every request has admin rights.
// NVS admin/pin_req (u8, 0/1). Missing: required only if a PIN of one's own was set before this
// switch existed, so a controller that was protected stays protected after the update.
static bool s_required = false;
#define REQUIRED_KEY "pin_req"
// Lockout state. Global (not per client): it only ever blocks admin unlocking, never normal
// control or STOP, and an attacker could change client addresses anyway.
static int s_fails = 0;           // wrong PINs since the last lockout
static int s_rounds = 0;          // lockouts since the last correct PIN
static int64_t s_locked_until_ms = 0;

static int64_t now_ms(void) {
    return esp_timer_get_time() / 1000;
}

static void hash_pin(const uint8_t salt[SALT_LEN], const char *pin, uint8_t out[HASH_LEN]) {
    uint8_t buf[SALT_LEN + 64];
    size_t n = strlen(pin);
    if (n > 64) {
        n = 64;
    }
    memcpy(buf, salt, SALT_LEN);
    memcpy(buf + SALT_LEN, pin, n);
    mbedtls_sha256(buf, SALT_LEN + n, out, 0);
    memset(buf, 0, sizeof(buf));
}

static bool ct_equal(const uint8_t *a, const uint8_t *b, size_t n) {
    uint8_t d = 0;
    for (size_t i = 0; i < n; i++) {
        d |= (uint8_t)(a[i] ^ b[i]);
    }
    return d == 0;
}

void admin_init(void) {
    s_mutex = xSemaphoreCreateMutex();
    uint8_t rec[SALT_LEN + HASH_LEN];
    size_t n = sizeof(rec);
    s_has_pin = store_get_blob(STORE_NS_ADMIN, "pin", rec, &n) && n == sizeof(rec);
    if (s_has_pin) {
        memcpy(s_salt, rec, SALT_LEN);
        memcpy(s_hash, rec + SALT_LEN, HASH_LEN);
    }
    s_required = store_get_u8(STORE_NS_ADMIN, REQUIRED_KEY, s_has_pin ? 1 : 0) != 0;
    if (!s_required) {
        ESP_LOGI(TAG, "admin PIN off: settings can be changed without it");
    } else if (!s_has_pin) {
        ESP_LOGW(TAG, "admin PIN is the default \"%s\" -- change it in the web UI",
                 ADMIN_DEFAULT_PIN);
    }
}

bool admin_pin_is_default(void) {
    return s_required && !s_has_pin;
}

bool admin_pin_required(void) {
    return s_required;
}

int admin_set_required(bool on, const char *new_pin, char *err, size_t err_len) {
    if (on) {
        // Always with a new PIN: whoever switches it on sets the PIN they will be asked for,
        // never the factory 1234 or one set long ago and forgotten.
        if (!admin_pin_valid(new_pin)) {
            snprintf(err, err_len, "The PIN has %d to %d digits.", PIN_MIN_DIGITS, PIN_MAX_DIGITS);
            return 422;
        }
        if (strcmp(new_pin, ADMIN_DEFAULT_PIN) == 0) {
            snprintf(err, err_len, "Choose a PIN other than %s.", ADMIN_DEFAULT_PIN);
            return 422;
        }
        if (!admin_set_pin(new_pin, NULL)) {
            snprintf(err, err_len, "The PIN could not be saved.");
            return 500;
        }
    }
    if (!store_set_u8(STORE_NS_ADMIN, REQUIRED_KEY, on ? 1 : 0)) {
        snprintf(err, err_len, "The setting could not be saved.");
        return 500;
    }
    s_required = on;
    ESP_LOGI(TAG, "admin PIN %s", on ? "on" : "off");
    return 200;
}

bool admin_verify_pin(const char *pin) {
    if (pin == NULL) {
        return false;
    }
    if (!s_has_pin) {
        return strcmp(pin, ADMIN_DEFAULT_PIN) == 0;
    }
    uint8_t h[HASH_LEN];
    hash_pin(s_salt, pin, h);
    return ct_equal(h, s_hash, HASH_LEN);
}

// Copies the cookie value of this request into out. False if absent.
static bool request_token(httpd_req_t *req, char *out, size_t len) {
    size_t n = len;
    return httpd_req_get_cookie_val(req, ADMIN_COOKIE, out, &n) == ESP_OK && out[0] != '\0';
}

// Caller holds the mutex. Returns the session index or -1.
static int find_session(const char *token) {
    int64_t now = now_ms();
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (s_sessions[i].token[0] == '\0') {
            continue;
        }
        if (s_sessions[i].expires_ms <= now) {
            s_sessions[i].token[0] = '\0'; // expired
            continue;
        }
        if (strlen(token) == TOKEN_BYTES * 2 &&
            ct_equal((const uint8_t *)s_sessions[i].token, (const uint8_t *)token,
                     TOKEN_BYTES * 2)) {
            return i;
        }
    }
    return -1;
}

int admin_unlock(const char *pin, char *set_cookie, size_t cookie_len, char *err, size_t err_len) {
    int64_t now = now_ms();
    if (now < s_locked_until_ms) {
        snprintf(err, err_len, "Too many wrong PINs. Try again in %d s.",
                 (int)((s_locked_until_ms - now + 999) / 1000));
        return 429;
    }
    if (!admin_verify_pin(pin)) {
        if (++s_fails >= MAX_FAILS) {
            int64_t lock_ms = LOCKOUT_FIRST_MS;
            for (int i = 0; i < s_rounds && lock_ms < LOCKOUT_MAX_MS; i++) {
                lock_ms *= 2;
            }
            if (lock_ms > LOCKOUT_MAX_MS) {
                lock_ms = LOCKOUT_MAX_MS;
            }
            s_fails = 0;
            s_rounds++;
            s_locked_until_ms = now + lock_ms;
            snprintf(err, err_len, "Wrong PIN. Too many wrong PINs: try again in %d s.", (int)(lock_ms / 1000));
            return 429;
        }
        snprintf(err, err_len, "Wrong PIN.");
        return 401;
    }
    s_fails = 0;
    s_rounds = 0;

    uint8_t raw[TOKEN_BYTES];
    esp_fill_random(raw, sizeof(raw));
    char token[TOKEN_BYTES * 2 + 1];
    for (int i = 0; i < TOKEN_BYTES; i++) {
        snprintf(token + i * 2, 3, "%02x", raw[i]);
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int slot = 0;
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (s_sessions[i].token[0] == '\0' || s_sessions[i].expires_ms <= now) {
            slot = i;
            break;
        }
        if (s_sessions[i].expires_ms < s_sessions[slot].expires_ms) {
            slot = i; // all in use: replace the one that ends first
        }
    }
    memcpy(s_sessions[slot].token, token, sizeof(token));
    s_sessions[slot].expires_ms = now + ADMIN_SESSION_S * 1000LL;
    xSemaphoreGive(s_mutex);

    snprintf(set_cookie, cookie_len, "%s=%s; Path=/; Max-Age=%d; HttpOnly; SameSite=Strict",
             ADMIN_COOKIE, token, ADMIN_SESSION_S);
    return 200;
}

bool admin_check(httpd_req_t *req) {
    return !s_required || admin_remaining_s(req) > 0;
}

int admin_remaining_s(httpd_req_t *req) {
    char token[TOKEN_BYTES * 2 + 8];
    if (s_mutex == NULL || !request_token(req, token, sizeof(token))) {
        return 0;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int i = find_session(token);
    int left = i >= 0 ? (int)((s_sessions[i].expires_ms - now_ms()) / 1000) : 0;
    xSemaphoreGive(s_mutex);
    return left > 0 ? left : (i >= 0 ? 1 : 0);
}

void admin_lock(httpd_req_t *req, char *set_cookie, size_t cookie_len) {
    char token[TOKEN_BYTES * 2 + 8];
    if (s_mutex != NULL && request_token(req, token, sizeof(token))) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        int i = find_session(token);
        if (i >= 0) {
            s_sessions[i].token[0] = '\0';
        }
        xSemaphoreGive(s_mutex);
    }
    snprintf(set_cookie, cookie_len, "%s=; Path=/; Max-Age=0; HttpOnly; SameSite=Strict",
             ADMIN_COOKIE);
}

bool admin_pin_valid(const char *pin) {
    size_t n = pin != NULL ? strlen(pin) : 0;
    if (n < PIN_MIN_DIGITS || n > PIN_MAX_DIGITS) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        if (pin[i] < '0' || pin[i] > '9') {
            return false;
        }
    }
    return true;
}

bool admin_set_pin(const char *pin, httpd_req_t *keep) {
    if (!admin_pin_valid(pin)) {
        return false;
    }
    uint8_t salt[SALT_LEN], hash[HASH_LEN];
    esp_fill_random(salt, sizeof(salt));
    hash_pin(salt, pin, hash);
    // Salt and hash in one blob, so a power cut never leaves a pair that does not match.
    uint8_t rec[SALT_LEN + HASH_LEN];
    memcpy(rec, salt, SALT_LEN);
    memcpy(rec + SALT_LEN, hash, HASH_LEN);
    if (!store_set_blob(STORE_NS_ADMIN, "pin", rec, sizeof(rec))) {
        return false;
    }
    memcpy(s_salt, salt, sizeof(salt));
    memcpy(s_hash, hash, sizeof(hash));
    s_has_pin = true;
    // Every other session ends: whoever knew the old PIN is out. The one that made the change
    // stays signed in.
    char token[TOKEN_BYTES * 2 + 8];
    bool have_keep = keep != NULL && request_token(keep, token, sizeof(token));
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int keep_slot = have_keep ? find_session(token) : -1;
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (i != keep_slot) {
            s_sessions[i].token[0] = '\0';
        }
    }
    xSemaphoreGive(s_mutex);
    ESP_LOGI(TAG, "admin PIN changed; other sessions ended");
    return true;
}
