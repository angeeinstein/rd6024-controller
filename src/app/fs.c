// /data: LittleFS on the "littlefs" partition (fs.h).

#include "fs.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "mem.h"

static const char *TAG = "fs";
static const char *PARTITION = "littlefs";

static bool s_ready = false;

// LittleFS writes the text "littlefs" into its superblock, which is in block 0 or block 1 (it
// alternates). A partition without it in either block was never formatted: formatting it loses
// nothing. A partition with it is a file system that failed to mount, and is left alone, so a
// passing fault never wipes the battery library.
static bool looks_formatted(const esp_partition_t *part) {
    static const size_t kBlock = 4096;
    static const size_t kScan = 64; // the superblock entry is near the start of its block
    char buf[64 + 1];
    for (size_t b = 0; b < 2; b++) {
        if (esp_partition_read(part, b * kBlock, buf, kScan) != ESP_OK) {
            return true; // cannot tell: do not format
        }
        buf[kScan] = '\0';
        for (size_t k = 0; k + 8 <= kScan; k++) {
            if (memcmp(buf + k, "littlefs", 8) == 0) {
                return true;
            }
        }
    }
    return false;
}

bool fs_start(void) {
    const esp_partition_t *part =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, PARTITION);
    if (part == NULL) {
        ESP_LOGW(TAG, "no \"%s\" partition: /data not available", PARTITION);
        return false;
    }
    esp_vfs_littlefs_conf_t conf = {
        .base_path = FS_BASE,
        .partition_label = PARTITION,
        .format_if_mount_failed = false,
        .dont_mount = false,
    };
    esp_err_t err = esp_vfs_littlefs_register(&conf);
    if (err != ESP_OK && !looks_formatted(part)) {
        ESP_LOGW(TAG, "the partition was never formatted: formatting it (%u KB)",
                 (unsigned)(part->size / 1024));
        esp_vfs_littlefs_unregister(PARTITION);
        if (esp_littlefs_format(PARTITION) == ESP_OK) {
            err = esp_vfs_littlefs_register(&conf);
        }
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mount failed (%s): /data not available, the battery library is off",
                 esp_err_to_name(err));
        esp_vfs_littlefs_unregister(PARTITION);
        return false;
    }
    s_ready = true;
    size_t used = 0, total = 0;
    fs_usage(&used, &total);
    ESP_LOGI(TAG, "/data mounted: %u of %u KB used", (unsigned)(used / 1024), (unsigned)(total / 1024));
    return true;
}

bool fs_ready(void) {
    return s_ready;
}

const char *fs_unavailable_text(void) {
    return "The controller's file system is not available, so the battery library cannot be read or "
           "changed. Charging still works.";
}

// On failure errno holds the reason of the first step that failed (ENOSPC, EIO, ...), for
// callers that report it.
bool fs_write_atomic(const char *path, const void *data, size_t len) {
    if (!s_ready) {
        errno = ENODEV;
        return false;
    }
    char tmp[96];
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp)) {
        errno = ENAMETOOLONG;
        return false;
    }
    FILE *f = fopen(tmp, "wb");
    if (f == NULL) {
        const int e = errno;
        ESP_LOGW(TAG, "cannot write %s (errno %d)", tmp, e);
        errno = e;
        return false;
    }
    int e = 0;
    bool ok = fwrite(data, 1, len, f) == len;
    if (!ok) {
        e = errno;
    }
    if (fflush(f) != 0 && ok) {
        ok = false;
        e = errno;
    }
    if (fsync(fileno(f)) != 0 && ok) {
        ok = false;
        e = errno;
    }
    if (fclose(f) != 0 && ok) {
        ok = false;
        e = errno;
    }
    // LittleFS's rename replaces the target atomically.
    if (ok && rename(tmp, path) != 0) {
        ok = false;
        e = errno;
    }
    if (!ok) {
        if (e == 0) {
            e = EIO;
        }
        ESP_LOGW(TAG, "writing %s failed (errno %d)", path, e);
        unlink(tmp);
        errno = e;
        return false;
    }
    return true;
}

char *fs_read_all(const char *path, size_t max_len, size_t *len_out, fs_read_t *result) {
    fs_read_t dummy;
    if (result == NULL) {
        result = &dummy;
    }
    *result = FS_READ_ERROR;
    if (len_out != NULL) {
        *len_out = 0;
    }
    if (!s_ready) {
        return NULL;
    }
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        struct stat st;
        if (errno == ENOENT || stat(path, &st) != 0) {
            *result = FS_READ_MISSING;
        }
        return NULL;
    }
    struct stat st;
    if (fstat(fileno(f), &st) != 0 || st.st_size < 0 || (size_t)st.st_size > max_len) {
        fclose(f);
        return NULL;
    }
    const size_t n = (size_t)st.st_size;
    char *buf = mem_alloc_ext(n + 1);
    if (buf == NULL) {
        fclose(f);
        return NULL;
    }
    const bool ok = fread(buf, 1, n, f) == n;
    fclose(f);
    if (!ok) {
        free(buf);
        return NULL;
    }
    buf[n] = '\0';
    if (len_out != NULL) {
        *len_out = n;
    }
    *result = FS_READ_OK;
    return buf;
}

bool fs_remove(const char *path) {
    if (!s_ready) {
        return false;
    }
    if (unlink(path) == 0) {
        return true;
    }
    struct stat st;
    return stat(path, &st) != 0; // gone (or never there)
}

bool fs_exists(const char *path) {
    struct stat st;
    return s_ready && stat(path, &st) == 0;
}

bool fs_usage(size_t *used, size_t *total) {
    if (!s_ready) {
        return false;
    }
    return esp_littlefs_info(PARTITION, total, used) == ESP_OK;
}
