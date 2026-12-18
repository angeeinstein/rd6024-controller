#include "timeutil.h"

#include <stdio.h>
#include <sys/time.h>
#include <time.h>

#include "esp_timer.h"

#define VALID_AFTER_UNIX_S 1609459200LL // 2021-01-01T00:00:00Z; the RTC starts at 1970

int64_t time_ms_since_boot(void) {
    return esp_timer_get_time() / 1000;
}

bool time_is_valid(void) {
    return (int64_t)time(NULL) > VALID_AFTER_UNIX_S;
}

int64_t time_unix_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    if ((int64_t)tv.tv_sec <= VALID_AFTER_UNIX_S) {
        return 0;
    }
    return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

bool time_format_iso(int64_t unix_ms, char *out, size_t len) {
    if (len == 0) {
        return false;
    }
    out[0] = '\0';
    if (unix_ms == 0) {
        unix_ms = time_unix_ms();
    }
    if (unix_ms <= VALID_AFTER_UNIX_S * 1000) {
        return false;
    }
    time_t secs = (time_t)(unix_ms / 1000);
    struct tm tm;
    gmtime_r(&secs, &tm);
    return strftime(out, len, "%Y-%m-%dT%H:%M:%SZ", &tm) > 0;
}
