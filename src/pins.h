#pragma once

// All GPIO assignments in one place (PLAN 2.4). Board: ESP32-S3-DevKitC-1 (N8R8 or N16R8).
// Change pins only here.
//
// Never use on this board:
//   GPIO35, 36, 37   octal PSRAM (N8R8/N16R8 modules)
//   GPIO19, 20       native USB (console and first flash)
//   GPIO3, 45, 46    strapping pins (GPIO0 is used only as the BOOT button input)
//   GPIO43, 44       UART0 (free, but wired to the board's USB-UART bridge)

#include "driver/gpio.h"
#include "driver/uart.h"

// --- Supply link: UART1 to the RD60xx's 8-pin communication module connector (D9) --------------
// TX/RX of the ESP32 to RX/TX of the supply, GND shared. 3.3 V logic (to verify in phase 0).
#define PSU_UART_NUM        UART_NUM_1
#define PIN_PSU_TX          GPIO_NUM_17
#define PIN_PSU_RX          GPIO_NUM_18
// EN line of the module connector ("TTL+EN" interface mode). Optional: GPIO_NUM_NC when unused.
#define PIN_PSU_EN          GPIO_NUM_16

// --- Status LED: the board's WS2812 --------------------------------------------------------------
// DevKitC-1 v1.0 has it on GPIO48, v1.1 on GPIO38. Set the one your board has.
#define PIN_STATUS_LED      GPIO_NUM_48

// --- STOP button (D8) -----------------------------------------------------------------------------
// Short press: STOP (output off, every engine stopped, latched). Hold 2 s: toggle Local mode.
// BOOT (GPIO0) works as STOP too; it has a pull-up on the board and is pressed = LOW.
#define PIN_BTN_BOOT        GPIO_NUM_0
// The external button on the case (required, D8), to GND, internal pull-up.
#define PIN_BTN_STOP        GPIO_NUM_4
// 0: the external button is normally open (pressed = LOW).
// 1: normally closed (pressed = HIGH): a broken wire then reads as a held STOP, which fails safe
//    (the output goes off) instead of silently disabling the button.
#define BTN_STOP_NORMALLY_CLOSED 0

// --- I2C expansion bus (D11): PD controller, cell monitor, sensors --------------------------------
#define PIN_I2C_SDA         GPIO_NUM_8
#define PIN_I2C_SCL         GPIO_NUM_9

// --- SD card (optional, PLAN 9.2) -----------------------------------------------------------------
// TODO: choose with the board in hand (SDMMC 4-bit or SPI), e.g.
//   SDMMC: CLK 12, CMD 11, D0 13, D1 14, D2 10, D3 21, card detect 47
// and add the defines here.

// --- Free for later ---------------------------------------------------------------------------------
// GPIO1, 2, 5, 6, 7, 10-15, 21, 38-42, 47 (38 only on v1.0 boards, where the LED is on 48).
