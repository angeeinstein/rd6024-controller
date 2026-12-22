#include "expansions/input_power.h"

#include <atomic>
#include <optional>

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "pd_sink.h"
#include "pins.h"
#include "psu_input.h"
#include "soft_i2c.h"

namespace {

const char *TAG = "input";

constexpr uint32_t kPeriodMs = 200;   // a lower contract must lower the setpoints before the source trips
constexpr uint32_t kSearchMs = 1000;  // while no chip is found
constexpr int kLostReads = 5;         // then the chip is searched again
constexpr uint32_t kTaskStack = 4096;
// Low: a read busy-waits about 1 ms (5 ms for each address on a shorted bus), and everything else may interrupt it.
constexpr UBaseType_t kTaskPriority = 1;

std::atomic<TaskHandle_t> g_task{nullptr};

class Pins : public rdc::I2cPins {
public:
    void open() {
        if (open_) {
            return;
        }
        gpio_config_t c = {};
        c.pin_bit_mask = (1ULL << PIN_I2C_SDA) | (1ULL << PIN_I2C_SCL);
        c.mode = GPIO_MODE_INPUT_OUTPUT_OD;
        c.pull_up_en = GPIO_PULLUP_ENABLE; // the boards have their own; this keeps an empty bus quiet
        gpio_set_level(PIN_I2C_SDA, 1);
        gpio_set_level(PIN_I2C_SCL, 1);
        open_ = gpio_config(&c) == ESP_OK;
    }
    void close() {
        if (open_) {
            gpio_reset_pin(PIN_I2C_SDA);
            gpio_reset_pin(PIN_I2C_SCL);
            open_ = false;
        }
    }
    bool is_open() const { return open_; }

    void scl(bool high) override { gpio_set_level(PIN_I2C_SCL, high ? 1 : 0); }
    void sda(bool high) override { gpio_set_level(PIN_I2C_SDA, high ? 1 : 0); }
    bool scl_in() override { return gpio_get_level(PIN_I2C_SCL) != 0; }
    bool sda_in() override { return gpio_get_level(PIN_I2C_SDA) != 0; }
    void wait() override { esp_rom_delay_us(5); }

private:
    bool open_ = false;
};

void task(void *) {
    static Pins pins;
    static rdc::SoftI2c bus(pins);
    rdc::PdDevice dev;
    int lost = 0;
    for (;;) {
        if (!psu_service_input_uses_pd()) {
            pins.close();
            dev = rdc::PdDevice();
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        std::optional<rdc::PdContract> got;
        pins.open();
        if (pins.is_open()) {
            if (dev.chip == rdc::PdChip::none) {
                dev = rdc::pd_detect(bus);
                lost = 0;
                if (dev.chip != rdc::PdChip::none) {
                    ESP_LOGI(TAG, "%s at 0x%02x", rdc::pd_chip_name(dev.chip), dev.addr);
                }
            }
            rdc::PdContract c;
            if (dev.chip != rdc::PdChip::none && rdc::pd_read_contract(bus, dev, c)) {
                got = c;
                lost = 0;
            } else if (dev.chip != rdc::PdChip::none && ++lost >= kLostReads) {
                ESP_LOGW(TAG, "%s does not answer any more", rdc::pd_chip_name(dev.chip));
                dev = rdc::PdDevice();
            }
        }
        psu_service_input_report(dev, got);
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(dev.chip == rdc::PdChip::none ? kSearchMs : kPeriodMs));
    }
}

}  // namespace

extern "C" void input_power_update(void) {
    TaskHandle_t t = g_task.load();
    if (t != nullptr) {
        xTaskNotifyGive(t);
        return;
    }
    if (!psu_service_input_uses_pd()) {
        return;
    }
    // It never writes flash: PSRAM stack.
    if (xTaskCreateWithCaps(task, "input", kTaskStack, nullptr, kTaskPriority, &t, MALLOC_CAP_SPIRAM) != pdPASS &&
        xTaskCreate(task, "input", kTaskStack, nullptr, kTaskPriority, &t) != pdPASS) {
        ESP_LOGW(TAG, "the USB-C reader could not start");
        return;
    }
    g_task = t;
}
