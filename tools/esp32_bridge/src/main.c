// ESP32-S3 USB-to-UART bridge for phase 0, part B (docs/hardware/phase0.md).
//
// The native USB port is a CDC-ACM serial port on the PC. Bytes from the PC go out on UART1 to the
// supply's 8-pin communication module connector; bytes from the supply come back to the PC. The
// UART takes the baud rate, data bits, parity and stop bits the PC opens the port with, so
// tools/rd_probe.py works through it exactly as through a USB-TTL adapter.
//
// Wiring (the same pins as the controller firmware, src/pins.h):
//   GPIO17 (TX)  ->  the supply's RX
//   GPIO18 (RX)  <-  the supply's TX
//   GND          --  the supply's GND
// Never connect the board's 5 V or 3.3 V to the supply. The ESP32-S3's pins take 3.3 V at most:
// measure the supply's TX pin first (phase 0, B1). A TX that idles at 5 V needs a level shifter.
//
// To only listen (phase 0, B4, `rd_probe.py sniff`), connect GPIO18 and GND only.
//
// The board's log (baud changes, byte counts) is on its "UART" USB port at 115200 baud.

#include <string.h>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "tinyusb.h"
#include "tusb_cdc_acm.h"

#define BRIDGE_UART UART_NUM_1
#define PIN_TX 17
#define PIN_RX 18
#define DEFAULT_BAUD 9600
#define UART_BUF 2048

static const char *TAG = "bridge";
static QueueHandle_t s_uart_events;
static volatile uint32_t s_to_supply = 0;
static volatile uint32_t s_from_supply = 0;

// PC -> supply.
static void usb_rx(int itf, cdcacm_event_t *event) {
    (void)event;
    uint8_t buf[CONFIG_TINYUSB_CDC_RX_BUFSIZE];
    size_t n = 0;
    if (tinyusb_cdcacm_read(itf, buf, sizeof(buf), &n) == ESP_OK && n > 0) {
        uart_write_bytes(BRIDGE_UART, buf, n);
        s_to_supply += n;
    }
}

// The settings in force (0 bit rate: none set yet).
static cdc_line_coding_t s_line = {0};

// The PC opened the port or changed its settings: the UART follows. Windows sends the settings
// again whenever a program changes the port's read timeout (pyserial does that between the parts
// of one answer), so the same settings change nothing: above all the bytes still on their way
// from the supply are kept, as on a USB-TTL adapter.
static void usb_line_coding(int itf, cdcacm_event_t *event) {
    (void)itf;
    const cdc_line_coding_t *lc = event->line_coding_changed_data.p_line_coding;
    if (lc->bit_rate == 0) {
        return;
    }
    if (lc->bit_rate == s_line.bit_rate && lc->data_bits == s_line.data_bits && lc->parity == s_line.parity &&
        lc->stop_bits == s_line.stop_bits) {
        return;
    }
    s_line = *lc;
    uart_word_length_t bits = UART_DATA_8_BITS;
    switch (lc->data_bits) {
        case 5: bits = UART_DATA_5_BITS; break;
        case 6: bits = UART_DATA_6_BITS; break;
        case 7: bits = UART_DATA_7_BITS; break;
        default: bits = UART_DATA_8_BITS; break;
    }
    // CDC: parity 0 none, 1 odd, 2 even (mark and space are not offered by the UART).
    const uart_parity_t parity = lc->parity == 1 ? UART_PARITY_ODD : lc->parity == 2 ? UART_PARITY_EVEN : UART_PARITY_DISABLE;
    // CDC: stop bits 0 = 1, 1 = 1.5, 2 = 2.
    const uart_stop_bits_t stop = lc->stop_bits == 1 ? UART_STOP_BITS_1_5 : lc->stop_bits == 2 ? UART_STOP_BITS_2 : UART_STOP_BITS_1;
    uart_wait_tx_done(BRIDGE_UART, pdMS_TO_TICKS(100));
    uart_set_baudrate(BRIDGE_UART, lc->bit_rate);
    uart_set_word_length(BRIDGE_UART, bits);
    uart_set_parity(BRIDGE_UART, parity);
    uart_set_stop_bits(BRIDGE_UART, stop);
    uart_flush_input(BRIDGE_UART);
    xQueueReset(s_uart_events);
    ESP_LOGI(TAG, "UART1 now %lu baud, %d data bits, parity %d, stop bits code %d",
             (unsigned long)lc->bit_rate, lc->data_bits, lc->parity, lc->stop_bits);
}

// Supply -> PC, as soon as the UART has bytes (FIFO threshold or 2 quiet symbols).
static void uart_to_usb(void *arg) {
    (void)arg;
    uint8_t buf[256];
    uart_event_t ev;
    for (;;) {
        if (xQueueReceive(s_uart_events, &ev, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if (ev.type == UART_FIFO_OVF || ev.type == UART_BUFFER_FULL) {
            ESP_LOGW(TAG, "UART receive overflow: bytes from the supply were lost");
            uart_flush_input(BRIDGE_UART);
            xQueueReset(s_uart_events);
            continue;
        }
        if (ev.type != UART_DATA) {
            continue;
        }
        size_t avail = 0;
        uart_get_buffered_data_len(BRIDGE_UART, &avail);
        while (avail > 0) {
            const int n = uart_read_bytes(BRIDGE_UART, buf, avail < sizeof(buf) ? avail : sizeof(buf), 0);
            if (n <= 0) {
                break;
            }
            s_from_supply += (uint32_t)n;
            size_t off = 0;
            while (off < (size_t)n) {
                // Queues what fits; flush sends it. With no PC reading, the bytes are dropped
                // (as on a USB-TTL adapter), never blocking the UART.
                const size_t q = tinyusb_cdcacm_write_queue(TINYUSB_CDC_ACM_0, buf + off, (size_t)n - off);
                if (q == 0) {
                    if (tinyusb_cdcacm_write_flush(TINYUSB_CDC_ACM_0, pdMS_TO_TICKS(20)) != ESP_OK) {
                        break;
                    }
                    continue;
                }
                off += q;
            }
            avail -= (size_t)n;
        }
        tinyusb_cdcacm_write_flush(TINYUSB_CDC_ACM_0, 0);
    }
}

static void stats(void *arg) {
    (void)arg;
    uint32_t last_to = 0, last_from = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        if (s_to_supply != last_to || s_from_supply != last_from) {
            ESP_LOGI(TAG, "bytes: %lu to the supply, %lu from the supply",
                     (unsigned long)s_to_supply, (unsigned long)s_from_supply);
            last_to = s_to_supply;
            last_from = s_from_supply;
        }
    }
}

void app_main(void) {
    const uart_config_t cfg = {
        .baud_rate = DEFAULT_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_driver_install(BRIDGE_UART, UART_BUF, UART_BUF, 32, &s_uart_events, 0));
    ESP_ERROR_CHECK(uart_param_config(BRIDGE_UART, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(BRIDGE_UART, PIN_TX, PIN_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
    // A pull-up on RX, so a loose wire reads as an idle line and not as noise.
    gpio_pullup_en(PIN_RX);
    // Pass bytes on quickly: after 2 quiet symbols, or when 64 bytes have arrived.
    uart_set_rx_timeout(BRIDGE_UART, 2);
    uart_set_rx_full_threshold(BRIDGE_UART, 64);

    const tinyusb_config_t tusb_cfg = {0};
    ESP_ERROR_CHECK(tinyusb_driver_install(&tusb_cfg));
    const tinyusb_config_cdcacm_t acm = {
        .usb_dev = TINYUSB_USBDEV_0,
        .cdc_port = TINYUSB_CDC_ACM_0,
        .rx_unread_buf_sz = CONFIG_TINYUSB_CDC_RX_BUFSIZE,
        .callback_rx = &usb_rx,
        .callback_rx_wanted_char = NULL,
        .callback_line_state_changed = NULL,
        .callback_line_coding_changed = &usb_line_coding,
    };
    ESP_ERROR_CHECK(tusb_cdc_acm_init(&acm));

    xTaskCreate(uart_to_usb, "uart_to_usb", 4096, NULL, 12, NULL);
    xTaskCreate(stats, "stats", 2560, NULL, 1, NULL);
    ESP_LOGI(TAG, "Bridge ready: native USB <-> UART1 (TX GPIO%d, RX GPIO%d), %d baud until the PC sets one",
             PIN_TX, PIN_RX, DEFAULT_BAUD);
}
