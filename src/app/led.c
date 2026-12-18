#include "led.h"

#include <math.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "led_strip.h"
#include "ota.h"
#include "ota_github.h"
#include "pins.h"
#include "psu_service.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static const char *TAG = "led";

// --- palette (full scale; MAX_BRIGHTNESS scales everything, a bare WS2812 at 255 is glaring) ---
typedef struct {
    uint8_t r, g, b;
} rgb_t;

static const rgb_t COL_OFF = {0, 0, 0};
static const rgb_t COL_WHITE = {255, 255, 255};
static const rgb_t COL_RED = {255, 0, 0};
static const rgb_t COL_GREEN = {0, 255, 0};
static const rgb_t COL_BLUE = {0, 0, 255};
static const rgb_t COL_CYAN = {0, 255, 255};
static const rgb_t COL_AMBER = {255, 110, 0};
static const rgb_t COL_VIOLET = {140, 0, 255};

#define MAX_BRIGHTNESS 0.25f
#define READY_BRIGHTNESS 0.15f // the "all good" green stays dim
#define TICK_MS 50

#define EV_GAP_MS 130
#define EV_QUEUE_LEN 6

static led_strip_handle_t s_strip = NULL;
static QueueHandle_t s_queue = NULL;
static rgb_t s_last = {1, 2, 3}; // forces the first write

static int64_t now_ms(void) {
    return esp_timer_get_time() / 1000;
}

static void emit(rgb_t c, float bri) {
    if (bri < 0) {
        bri = 0;
    }
    if (bri > 1) {
        bri = 1;
    }
    bri *= MAX_BRIGHTNESS;
    rgb_t out = {(uint8_t)(c.r * bri), (uint8_t)(c.g * bri), (uint8_t)(c.b * bri)};
    if (memcmp(&out, &s_last, sizeof(out)) == 0) {
        return; // no RMT traffic for an unchanged colour
    }
    s_last = out;
    led_strip_set_pixel(s_strip, 0, out.r, out.g, out.b);
    led_strip_refresh(s_strip);
}

static float breathe(int period_ms, float min_bri) {
    float ph = (float)(now_ms() % period_ms) / (float)period_ms;
    float s = 0.5f - 0.5f * cosf(2.0f * (float)M_PI * ph);
    return min_bri + (1.0f - min_bri) * s;
}

static bool blink(int period_ms, int on_ms) {
    return (now_ms() % period_ms) < on_ms;
}

// --- one-shot flashes -----------------------------------------------------------------------------
typedef struct {
    rgb_t col;
    int count;
    int on_ms;
} flash_t;

static flash_t flash_for(led_event_t ev) {
    switch (ev) {
        case LED_EV_READY: return (flash_t){COL_GREEN, 2, 120};
        case LED_EV_WIFI_CONNECTED: return (flash_t){COL_CYAN, 1, 450};
        case LED_EV_STOP: return (flash_t){COL_RED, 3, 80};
        case LED_EV_LOCAL_TOGGLED: return (flash_t){COL_BLUE, 2, 150};
        case LED_EV_OTA_DONE: return (flash_t){COL_WHITE, 3, 120};
        default: return (flash_t){COL_RED, 2, 400};
    }
}

static struct {
    bool active;
    flash_t f;
    int64_t start_ms;
} s_flash;

// True while a flash owns the LED.
static bool flash_render(void) {
    if (!s_flash.active) {
        led_event_t ev;
        if (xQueueReceive(s_queue, &ev, 0) != pdTRUE) {
            return false;
        }
        s_flash.active = true;
        s_flash.f = flash_for(ev);
        s_flash.start_ms = now_ms();
    }
    int elapsed = (int)(now_ms() - s_flash.start_ms);
    int cycle = s_flash.f.on_ms + EV_GAP_MS;
    if (elapsed >= s_flash.f.count * cycle) {
        s_flash.active = false;
        return false;
    }
    emit((elapsed % cycle) < s_flash.f.on_ms ? s_flash.f.col : COL_OFF, 1.0f);
    return true;
}

// --- base layer -------------------------------------------------------------------------------------
static void base_render(void) {
    psu_brief_t b;
    psu_service_brief(&b);
    ota_github_phase_t gh;
    ota_github_get_status(&gh, NULL, 0);

    if (b.stop_latched) {
        emit(COL_RED, blink(1000, 500) ? 1.0f : 0.0f);
    } else if (ota_busy() || gh == OTA_GH_DOWNLOADING) {
        emit(COL_VIOLET, breathe(1500, 0.1f));
    } else if (b.local) {
        emit(COL_BLUE, 0.6f);
    } else if (b.link == PSU_LINK_LOST || b.link == PSU_LINK_STALE) {
        emit(COL_AMBER, blink(600, 300) ? 1.0f : 0.0f);
    } else if (b.link == PSU_LINK_NONE) {
        emit(COL_AMBER, blink(3000, 120) ? 0.8f : 0.0f);
    } else {
        emit(COL_GREEN, READY_BRIGHTNESS);
    }
}

static void led_task(void *arg) {
    (void)arg;
    for (;;) {
        if (!flash_render()) {
            base_render();
        }
        vTaskDelay(pdMS_TO_TICKS(TICK_MS));
    }
}

bool led_start(void) {
    s_queue = xQueueCreate(EV_QUEUE_LEN, sizeof(led_event_t));
    if (s_queue == NULL) {
        return false;
    }
    led_strip_config_t strip_cfg = {
        .strip_gpio_num = PIN_STATUS_LED,
        .max_leds = 1,
        .led_pixel_format = LED_PIXEL_FORMAT_GRB,
        .led_model = LED_MODEL_WS2812,
        .flags.invert_out = false,
    };
    led_strip_rmt_config_t rmt_cfg = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000,
        .mem_block_symbols = 0, // driver default
        .flags.with_dma = false,
    };
    esp_err_t err = led_strip_new_rmt_device(&strip_cfg, &rmt_cfg, &s_strip);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "status LED not available: %s", esp_err_to_name(err));
        s_strip = NULL;
        return false;
    }
    led_strip_clear(s_strip);
    // Never writes flash, so the stack can live in PSRAM (internal RAM is the scarce one).
    if (xTaskCreateWithCaps(led_task, "led", 3072, NULL, 2, NULL, MALLOC_CAP_SPIRAM) != pdPASS &&
        xTaskCreate(led_task, "led", 3072, NULL, 2, NULL) != pdPASS) {
        return false;
    }
    return true;
}

void led_event(led_event_t ev) {
    if (s_queue != NULL) {
        xQueueSend(s_queue, &ev, 0);
    }
}
