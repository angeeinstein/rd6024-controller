#include "store.h"

#include <string.h>

#include "esp_log.h"
#include "nvs.h"

static const char *TAG = "store";

static bool open_ro(const char *ns, nvs_handle_t *h) {
    return nvs_open(ns, NVS_READONLY, h) == ESP_OK; // ESP_ERR_NVS_NOT_FOUND: namespace not created yet
}

static bool open_rw(const char *ns, nvs_handle_t *h) {
    esp_err_t err = nvs_open(ns, NVS_READWRITE, h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "open %s: %s", ns, esp_err_to_name(err));
        return false;
    }
    return true;
}

static bool commit_close(nvs_handle_t h, esp_err_t err, const char *ns, const char *key) {
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "write %s/%s: %s", ns, key, esp_err_to_name(err));
        return false;
    }
    return true;
}

uint8_t store_get_u8(const char *ns, const char *key, uint8_t def) {
    nvs_handle_t h;
    uint8_t v = def;
    if (open_ro(ns, &h)) {
        if (nvs_get_u8(h, key, &v) != ESP_OK) {
            v = def;
        }
        nvs_close(h);
    }
    return v;
}

uint32_t store_get_u32(const char *ns, const char *key, uint32_t def) {
    nvs_handle_t h;
    uint32_t v = def;
    if (open_ro(ns, &h)) {
        if (nvs_get_u32(h, key, &v) != ESP_OK) {
            v = def;
        }
        nvs_close(h);
    }
    return v;
}

int32_t store_get_i32(const char *ns, const char *key, int32_t def) {
    nvs_handle_t h;
    int32_t v = def;
    if (open_ro(ns, &h)) {
        if (nvs_get_i32(h, key, &v) != ESP_OK) {
            v = def;
        }
        nvs_close(h);
    }
    return v;
}

bool store_get_str(const char *ns, const char *key, char *out, size_t len, const char *def) {
    if (out == NULL || len == 0) {
        return false;
    }
    bool found = false;
    nvs_handle_t h;
    if (open_ro(ns, &h)) {
        size_t n = len;
        found = nvs_get_str(h, key, out, &n) == ESP_OK;
        nvs_close(h);
    }
    if (!found) {
        strncpy(out, def != NULL ? def : "", len - 1);
        out[len - 1] = '\0';
    }
    return found;
}

bool store_blob_size(const char *ns, const char *key, size_t *size) {
    bool found = false;
    nvs_handle_t h;
    if (size != NULL && open_ro(ns, &h)) {
        size_t n = 0;
        if (nvs_get_blob(h, key, NULL, &n) == ESP_OK) {
            *size = n;
            found = true;
        }
        nvs_close(h);
    }
    return found;
}

bool store_get_blob(const char *ns, const char *key, void *out, size_t *len) {
    if (out == NULL || len == NULL) {
        return false;
    }
    bool found = false;
    nvs_handle_t h;
    if (open_ro(ns, &h)) {
        size_t n = 0;
        if (nvs_get_blob(h, key, NULL, &n) == ESP_OK && n <= *len) {
            found = nvs_get_blob(h, key, out, &n) == ESP_OK;
            if (found) {
                *len = n;
            }
        }
        nvs_close(h);
    }
    return found;
}

bool store_set_u8(const char *ns, const char *key, uint8_t value) {
    nvs_handle_t h;
    if (!open_rw(ns, &h)) {
        return false;
    }
    return commit_close(h, nvs_set_u8(h, key, value), ns, key);
}

bool store_set_u32(const char *ns, const char *key, uint32_t value) {
    nvs_handle_t h;
    if (!open_rw(ns, &h)) {
        return false;
    }
    return commit_close(h, nvs_set_u32(h, key, value), ns, key);
}

bool store_set_i32(const char *ns, const char *key, int32_t value) {
    nvs_handle_t h;
    if (!open_rw(ns, &h)) {
        return false;
    }
    return commit_close(h, nvs_set_i32(h, key, value), ns, key);
}

bool store_set_str(const char *ns, const char *key, const char *value) {
    nvs_handle_t h;
    if (!open_rw(ns, &h)) {
        return false;
    }
    return commit_close(h, nvs_set_str(h, key, value != NULL ? value : ""), ns, key);
}

bool store_set_blob(const char *ns, const char *key, const void *data, size_t len) {
    nvs_handle_t h;
    if (!open_rw(ns, &h)) {
        return false;
    }
    return commit_close(h, nvs_set_blob(h, key, data, len), ns, key);
}

bool store_erase(const char *ns, const char *key) {
    nvs_handle_t h;
    if (!open_rw(ns, &h)) {
        return false;
    }
    esp_err_t err = nvs_erase_key(h, key);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }
    return commit_close(h, err, ns, key);
}
