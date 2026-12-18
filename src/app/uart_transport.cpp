#include "uart_transport.h"

#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

namespace rdcapp {

namespace {
const char *TAG = "psu_uart";
constexpr int kRxBuffer = 1024; // > the 128-byte hardware FIFO; the longest answer is 255 bytes
constexpr int64_t kBusyWaitBelowUs = 2000;
}  // namespace

TickType_t ticks_for_us(int64_t us) {
    const int64_t tick_us = 1000000LL / configTICK_RATE_HZ;
    int64_t t = (us + tick_us - 1) / tick_us;
    if (t < 1) {
        t = 1;
    }
    return static_cast<TickType_t>(t);
}

int64_t EspClock::now_us() {
    return esp_timer_get_time();
}

void EspClock::sleep_us(int64_t us) {
    if (us <= 0) {
        return;
    }
    if (us < kBusyWaitBelowUs) {
        esp_rom_delay_us(static_cast<uint32_t>(us));
        return;
    }
    vTaskDelay(ticks_for_us(us));
}

bool UartTransport::begin(uart_port_t port, int tx_pin, int rx_pin, uint32_t baud) {
    port_ = port;
    baud_ = baud;
    uart_config_t cfg = {};
    cfg.baud_rate = static_cast<int>(baud);
    cfg.data_bits = UART_DATA_8_BITS;
    cfg.parity = UART_PARITY_DISABLE;
    cfg.stop_bits = UART_STOP_BITS_1;
    cfg.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    cfg.source_clk = UART_SCLK_DEFAULT;
    esp_err_t err = ESP_OK;
    if (!uart_is_driver_installed(port)) {
        err = uart_driver_install(port, kRxBuffer, 0, 0, nullptr, 0);
    }
    if (err == ESP_OK) {
        err = uart_param_config(port, &cfg);
    }
    if (err == ESP_OK) {
        err = uart_set_pin(port, tx_pin, rx_pin, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "UART%d could not be set up: %s", static_cast<int>(port), esp_err_to_name(err));
        ready_ = false;
        return false;
    }
    ready_ = true;
    ESP_LOGI(TAG, "UART%d at %lu baud (TX GPIO%d, RX GPIO%d)", static_cast<int>(port),
             static_cast<unsigned long>(baud), tx_pin, rx_pin);
    return true;
}

bool UartTransport::write(const uint8_t* data, size_t len) {
    if (!ready_) {
        return false;
    }
    const int n = uart_write_bytes(port_, data, len);
    if (n != static_cast<int>(len)) {
        return false;
    }
    // Return when the last bit has left, so the master's answer timeout starts at the right time.
    return uart_wait_tx_done(port_, ticks_for_us(100000)) == ESP_OK;
}

size_t UartTransport::read(uint8_t* buf, size_t max, int64_t timeout_us) {
    if (!ready_ || max == 0) {
        return 0;
    }
    size_t got = 0;
    size_t avail = 0;
    uart_get_buffered_data_len(port_, &avail);
    if (avail == 0) {
        // Wait for the first byte (the driver hands bytes over on its RX timeout, ~1 ms after
        // the line goes quiet, or when its FIFO fills).
        const int n = uart_read_bytes(port_, buf, 1, ticks_for_us(timeout_us));
        if (n <= 0) {
            return 0;
        }
        got = 1;
        uart_get_buffered_data_len(port_, &avail);
    }
    if (avail > max - got) {
        avail = max - got;
    }
    if (avail > 0) {
        const int n = uart_read_bytes(port_, buf + got, static_cast<uint32_t>(avail), 0);
        if (n > 0) {
            got += static_cast<size_t>(n);
        }
    }
    return got;
}

void UartTransport::flush_input() {
    if (ready_) {
        uart_flush_input(port_);
    }
}

}  // namespace rdcapp
