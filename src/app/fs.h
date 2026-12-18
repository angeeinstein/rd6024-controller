#pragma once

// The flash file system: LittleFS on the "littlefs" partition (partitions_ota.csv), mounted at
// /data. It holds the battery library and the charge sessions (docs/spec/api.md, "Battery
// charging").
//
// The mount warns and continues when it fails (CLAUDE.md: init warns and continues): charging
// then still works, but without the library, and the battery endpoints answer 503 with a
// sentence.

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FS_BASE "/data"

// Mounts /data. An unformatted partition is formatted once (a new device, or one flashed before
// the file system existed); a partition that cannot be mounted or formatted is left alone.
// Returns false (and logs why) when /data is not available.
bool fs_start(void);

// True when /data is mounted.
bool fs_ready(void);

// The sentence for the 503 answer when /data is not mounted.
const char *fs_unavailable_text(void);

// Writes a whole file atomically: into "<path>.tmp", then renamed over <path>, so a reset during
// the write leaves either the old or the new file, never half of one. Returns false on any error
// (the old file is then unchanged).
bool fs_write_atomic(const char *path, const void *data, size_t len);

typedef enum {
    FS_READ_OK = 0,
    FS_READ_MISSING, // the file does not exist
    FS_READ_ERROR,   // it exists but could not be read (or is larger than max_len, or no memory)
} fs_read_t;

// Reads a whole file into a NUL-terminated buffer from PSRAM (free() it). NULL when the file
// does not exist, is larger than max_len, or cannot be read; *result (if not NULL) says which.
// *len_out (if not NULL) gets the length without the NUL.
char *fs_read_all(const char *path, size_t max_len, size_t *len_out, fs_read_t *result);

// Removes a file. True when it is gone afterwards (also when it never existed).
bool fs_remove(const char *path);

// True when the path exists.
bool fs_exists(const char *path);

// Used and total bytes of /data; false when not mounted.
bool fs_usage(size_t *used, size_t *total);

#ifdef __cplusplus
}
#endif
