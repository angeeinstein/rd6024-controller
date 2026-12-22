#include "expansions/input_power.h"

#include <atomic>
#include <optional>

#include "driver/i2c_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "pd_sink.h"
#include "pins.h"
#include "psu_input.h"

namespace {

const char *TAG = "input";

constexpr uint32_t kPeriodMs = 200;   // a lower contract must lower the setpoints before the source trips
constexpr uint32_t kSearchMs = 1000;  // while no chip is found
constexpr int kLostReads = 5;         // then the chip is searched again
constexpr int kXferTimeoutMs = 20;
constexpr uint32_t kI2cHz = 100000;
constexpr uint32_t kTaskStack = 4096;
constexpr UBaseType_t kTaskPriority = 4;

std::atomic<TaskHandle_t> g_task{nullptr};

class IdfI2c : public rdc::I2cBus {
public:
    bool open() {
        if (bus_ != nullptr) {
            return true;
        }
        i2c_master_bus_config_t c = {};
        c.i2c_port = -1; // any free one
        c.sda_io_num = PIN_I2C_SDA;
        c.scl_io_num = PIN_I2C_SCL;
        c.clk_source = I2C_CLK_SRC_DEFAULT;
        c.glitch_ignore_cnt = 7;
        c.flags.enable_internal_pullup = true; // the boards have their own; this keeps an empty bus quiet
        return i2c_new_master_bus(&c, &bus_) == ESP_OK;
    }

    void close() {
        drop_device();
        if (bus_ != nullptr) {
            i2c_del_master_bus(bus_);
            bus_ = nullptr;
        }
    }

    bool read(uint8_t addr, uint8_t reg, uint8_t *out, size_t len) override {
        if (bus_ == nullptr) {
            return false;
        }
        if (dev_ == nullptr || addr != addr_) {
            drop_device();
            if (i2c_master_probe(bus_, addr, kXferTimeoutMs) != ESP_OK) {
                return false;
            }
            i2c_device_config_t d = {};
            d.dev_addr_length = I2C_ADDR_BIT_LEN_7;
            d.device_address = addr;
            d.scl_speed_hz = kI2cHz;
            if (i2c_master_bus_add_device(bus_, &d, &dev_) != ESP_OK) {
                dev_ = nullptr;
                return false;
            }
            addr_ = addr;
        }
        return i2c_master_transmit_receive(dev_, &reg, 1, out, len, kXferTimeoutMs) == ESP_OK;
    }

private:
    void drop_device() {
        if (dev_ != nullptr) {
            i2c_master_bus_rm_device(dev_);
            dev_ = nullptr;
        }
    }

    i2c_master_bus_handle_t bus_ = nullptr;
    i2c_master_dev_handle_t dev_ = nullptr;
    uint8_t addr_ = 0;
};

void task(void *) {
    // The driver logs every unanswered address as an error; a missing chip is normal here.
    esp_log_level_set("i2c.master", ESP_LOG_NONE);
    static IdfI2c bus;
    rdc::PdDevice dev;
    int lost = 0;
    for (;;) {
        if (!psu_service_input_uses_pd()) {
            bus.close();
            dev = rdc::PdDevice();
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        std::optional<rdc::PdContract> got;
        if (bus.open()) {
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
