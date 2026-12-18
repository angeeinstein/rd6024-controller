#pragma once

// The ESP-IDF side of the core's bus interfaces (src/core/transport.h):
// - EspClock: rdc::Clock on esp_timer (µs) and vTaskDelay.
// - UartTransport: rdc::Transport on a UART (UART1 to the supply's module connector, D7/D9).
// C++ only; used by the psu service.

#include <cstddef>
#include <cstdint>

#include "driver/uart.h"
#include "transport.h"

namespace rdcapp {

class EspClock : public rdc::Clock {
 public:
  int64_t now_us() override;
  // Short waits (below 2 ms, e.g. the Modbus inter-frame gap) are busy waits; longer ones yield
  // with vTaskDelay, rounded up to whole RTOS ticks.
  void sleep_us(int64_t us) override;
};

class UartTransport : public rdc::Transport {
 public:
  // Installs the UART driver (8N1, no flow control). False on any driver error.
  bool begin(uart_port_t port, int tx_pin, int rx_pin, uint32_t baud);
  bool ready() const { return ready_; }

  bool write(const uint8_t* data, size_t len) override;
  size_t read(uint8_t* buf, size_t max, int64_t timeout_us) override;
  void flush_input() override;
  uint32_t baud() const override { return baud_; }

 private:
  uart_port_t port_ = UART_NUM_1;
  uint32_t baud_ = 0;
  bool ready_ = false;
};

// Whole RTOS ticks for a wait in µs, rounded up, at least 1.
TickType_t ticks_for_us(int64_t us);

}  // namespace rdcapp
