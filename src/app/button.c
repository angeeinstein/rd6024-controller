#include "button.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led.h"
#include "pins.h"
#include "psu_service.h"

static const char *TAG = "button";

#define POLL_MS 10
#define DEBOUNCE_SAMPLES 3 // 30 ms
#define HOLD_LOCAL_MS 2000
// Above the httpd and Wi-Fi tasks: the safety path (PLAN 3.1). It only reads two pins and queues
// commands, so it never starves anything.
#define TASK_PRIORITY 12

typedef struct {
    gpio_num_t pin;
    bool active_high;
    int stable;     // debounced level: 1 = pressed
    int count;      // consecutive samples that differ from `stable`
    int64_t down_ms;
    bool hold_done;
} btn_t;

static btn_t s_btns[] = {
    {.pin = PIN_BTN_BOOT, .active_high = false},
    {.pin = PIN_BTN_STOP, .active_high = BTN_STOP_NORMALLY_CLOSED != 0},
};
#define BTN_COUNT (sizeof(s_btns) / sizeof(s_btns[0]))

static bool raw_pressed(const btn_t *b) {
    int level = gpio_get_level(b->pin);
    return b->active_high ? level != 0 : level == 0;
}

static void on_press(void) {
    psu_service_stop(PSU_SRC_BUTTON);
    led_event(LED_EV_STOP);
}

static void on_hold(void) {
    psu_brief_t st;
    psu_service_brief(&st);
    char err[96] = "";
    int status = psu_service_set_local(PSU_SRC_BUTTON, !st.local, err, sizeof(err));
    if (status == 200) {
        led_event(LED_EV_LOCAL_TOGGLED);
    } else {
        ESP_LOGW(TAG, "Local mode not changed: %s", err);
        led_event(LED_EV_ERROR);
    }
}

static void button_task(void *arg) {
    (void)arg;
    TickType_t last = xTaskGetTickCount();
    for (;;) {
        int64_t now = esp_timer_get_time() / 1000;
        for (size_t i = 0; i < BTN_COUNT; i++) {
            btn_t *b = &s_btns[i];
            if (b->pin == GPIO_NUM_NC) {
                continue;
            }
            int level = raw_pressed(b) ? 1 : 0;
            if (level != b->stable) {
                if (++b->count >= DEBOUNCE_SAMPLES) {
                    b->stable = level;
                    b->count = 0;
                    if (level) {
                        b->down_ms = now;
                        b->hold_done = false;
                        on_press();
                    }
                }
            } else {
                b->count = 0;
            }
            if (b->stable && !b->hold_done && now - b->down_ms >= HOLD_LOCAL_MS) {
                b->hold_done = true;
                on_hold();
            }
        }
        vTaskDelayUntil(&last, pdMS_TO_TICKS(POLL_MS));
    }
}

bool button_start(void) {
    for (size_t i = 0; i < BTN_COUNT; i++) {
        btn_t *b = &s_btns[i];
        if (b->pin == GPIO_NUM_NC) {
            continue;
        }
        gpio_config_t cfg = {
            .pin_bit_mask = 1ULL << b->pin,
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_DISABLE,
        };
        if (gpio_config(&cfg) != ESP_OK) {
            ESP_LOGW(TAG, "GPIO%d could not be set up", (int)b->pin);
            b->pin = GPIO_NUM_NC;
            continue;
        }
        // A button already "pressed" at boot (a normally-closed button with a broken wire, or a
        // stuck key) is taken as pressed: it latches STOP once the task runs. Safe, and visible.
        b->stable = 0;
    }
    // Calls into the psu service, which may write NVS (Local mode): internal-RAM stack.
    if (xTaskCreate(button_task, "button", 3072, NULL, TASK_PRIORITY, NULL) != pdPASS) {
        ESP_LOGW(TAG, "button task could not start");
        return false;
    }
    return true;
}
