// rd6024-controller: ESP32-S3 firmware that controls Riden RD60xx bench supplies (docs/PLAN.md).
//
// Boot order (each stage prints its heap; see /api/health "boot_stages_ms"):
//   1. nvs_flash_init      the only step allowed to stop the boot (CLAUDE.md)
//   2. health              boot counter, reset reason, last crash from the core dump
//   3. LED                 shows the state from here on
//   4. file system      /data (LittleFS): the battery library, charge sessions and saved programs;
//                          the store worker (NVS saves of a running charge, a run's marker and the
//                          armed auto-off; session histories)
//   5. psu service         the supply side; never touches the output at boot (PLAN 9.1: a reboot
//                          never switches a running supply on or off)
//   6. buttons             STOP works from here on
//   7. admin               PIN
//   8. Wi-Fi               AP always on, saved networks, mDNS, SNTP
//   9. web server          UI, REST API, /ws
//   9b. instruments        SCPI, VXI-11, Modbus TCP, the RTU bridge (all off unless switched on)
//   9c. MQTT, notifications the broker and Home Assistant, ntfy and webhooks (off unless set up)
//  10. ota_mark_valid()    LAST: reaching it is the "this firmware works" signal for rollback.
// Every step from 2 on warns and continues when its hardware is missing (no supply, no LED, no
// Wi-Fi): a missing peripheral must never look like a bad update and roll a good image back.

#include <stdio.h>

#include "app/admin.h"
#include "app/api.h"
#include "app/battery_lib.h"
#include "app/button.h"
#include "app/charge_store.h"
#include "app/device_id.h"
#include "app/expansions/input_power.h"
#include "app/fs.h"
#include "app/health.h"
#include "app/instruments.h"
#include "app/led.h"
#include "app/mem.h"
#include "app/benchlink_service.h"
#include "app/mqtt_service.h"
#include "app/notifier.h"
#include "app/ota.h"
#include "app/program_lib.h"
#include "app/recorder.h"
#include "app/psu_service.h"
#include "app/web_server.h"
#include "app/wifi_manager.h"
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "nvs_flash.h"
#include "version.h"

namespace {

void *json_malloc(size_t size) {
    return mem_alloc_ext(size);
}

void json_free(void *p) {
    free(p);
}

void print_banner() {
    char devid[16];
    device_id_str(devid, sizeof(devid));
    const esp_app_desc_t *app = esp_app_get_description();
    printf("\n=============================================================\n");
    printf(" %s v%s\n", FIRMWARE_NAME, FIRMWARE_VERSION);
    printf("   device %s, built %s %s, ESP-IDF %s\n", devid, app->date, app->time,
           app->idf_ver);
    printf("=============================================================\n");
}

// Wi-Fi events -> LED and the event ring.
void on_wifi_event(wifi_mgr_event_t ev, const char *detail) {
    char text[96];
    switch (ev) {
        case WIFI_MGR_EV_CONNECTED:
            snprintf(text, sizeof(text), "Connected to the Wi-Fi network \"%s\".", detail);
            psu_service_event(PSU_EV_INFO, "wifi_connected", text);
            led_event(LED_EV_WIFI_CONNECTED);
            break;
        case WIFI_MGR_EV_DISCONNECTED:
            snprintf(text, sizeof(text), "Wi-Fi disconnected: %s", detail);
            psu_service_event(PSU_EV_WARNING, "wifi_disconnected", text);
            break;
        case WIFI_MGR_EV_TIME_SYNCED:
            psu_service_event(PSU_EV_INFO, "time_synced", "The clock was set from the internet.");
            break;
    }
}

// "Device in use": the Wi-Fi reconnect backoff grows so the access point stays smooth.
bool device_busy() {
    psu_brief_t b;
    psu_service_brief(&b);
    return b.output_on || b.engine_active;
}

} // namespace

extern "C" void app_main(void) {
    print_banner();

    // 1. NVS: the only init that may stop the boot. A full or newer-format partition is erased
    //    (settings are lost, but the device comes up).
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        printf("main: NVS unusable (%s), erasing it\n", esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    // cJSON (API bodies and answers) allocates from PSRAM when there is PSRAM.
    cJSON_Hooks hooks = {json_malloc, json_free};
    cJSON_InitHooks(&hooks);

    ota_init();

    // 2. Health
    health_init();
    health_mark("nvs");

    // 3. LED
    if (!led_start()) {
        printf("main: status LED not available -- continuing\n");
    }
    health_mark("led");

    // 4. File system: without it charging still works, only the battery library is off.
    if (!fs_start()) {
        printf("main: /data not mounted -- continuing without the battery library\n");
        psu_service_event(PSU_EV_WARNING, "fs_failed",
                          "The file system could not be mounted: the battery library is not available.");
    }
    if (!battery_lib_start()) {
        printf("main: battery library not available -- continuing\n");
    }
    if (!program_lib_start()) {
        printf("main: saved programs not available -- continuing with the built-in ones\n");
    }
    // The recorder's list and its reading ring (before the psu service, which feeds the ring).
    if (!recorder_init()) {
        printf("main: recording not available -- continuing without it\n");
    }
    if (!charge_store_start()) {
        printf("main: charge store not available -- a charge is not kept over a reboot\n");
    }
    health_mark("fs");

    // 5. Supply side
    if (!psu_service_start()) {
        printf("main: supply not set up -- continuing without it\n");
    }
    ota_set_blocker(psu_service_owns_output_engine);
    input_power_update(); // the USB-C chip, only when it is chosen as the input source
    health_mark("psu");

    // 5b. The recorder task: recordings and the long history (a recording left running goes on).
    if (!recorder_start()) {
        printf("main: recorder not started -- continuing without recording\n");
    }
    if (!api_rec_start()) {
        printf("main: recording API workers not started -- continuing\n");
    }
    health_mark("recorder"); // the heap after the recorder task and its API workers

    // 6. STOP buttons
    if (!button_start()) {
        printf("main: buttons not available -- continuing\n");
    }
    health_mark("buttons");

    // 7. Admin PIN
    admin_init();
    health_mark("admin");

    // 8. Wi-Fi
    wifi_manager_set_event_cb(on_wifi_event);
    wifi_manager_set_busy_fn(device_busy);
    if (!wifi_manager_start()) {
        printf("main: Wi-Fi failed to start -- continuing without it\n");
        psu_service_event(PSU_EV_ALARM, "wifi_failed", "Wi-Fi could not start.");
    }
    health_mark("wifi");

    // 9. Web server
    if (!web_server_start()) {
        printf("main: web server failed to start -- continuing\n");
    }
    health_mark("web");

    // 9b. Instrument interfaces: they open only the ports switched on in Settings › Interfaces.
    if (!instruments_start()) {
        printf("main: instrument interfaces not started -- continuing without them\n");
    }
    health_mark("instruments");

    // 9c. MQTT (connects only when switched on in Settings › MQTT) and notifications (sends only
    //     through a channel switched on in Settings › Notifications).
    if (!mqtt_start()) {
        printf("main: MQTT not started -- continuing without it\n");
    }
    health_mark("mqtt");
    if (!notifier_start()) {
        printf("main: notifications not started -- continuing without them\n");
    }
    health_mark("notify");

    // 9d. Benchlink (connects only when switched on in Settings › Benchlink).
    if (!benchlink_start()) {
        printf("main: Benchlink not started -- continuing without it\n");
    }
    health_mark("benchlink");

    char text[96];
    snprintf(text, sizeof(text), "Controller started (v%s, reset reason: %s, boot %lu).",
             FIRMWARE_VERSION, health_reset_reason(), (unsigned long)health_boot_count());
    psu_service_event(PSU_EV_INFO, "boot", text);
    // Names only what is still on its factory default (the PIN counts only while it is asked for).
    const bool pin_default = admin_pin_is_default();
    const bool ap_default = wifi_manager_ap_password_is_default();
    if (pin_default || ap_default) {
        psu_service_event(PSU_EV_WARNING, "default_credentials",
                          pin_default && ap_default ? "The admin PIN and the Wi-Fi access point password are still the defaults."
                          : pin_default             ? "The admin PIN is still the default 1234."
                                                    : "The Wi-Fi access point password is still the default.");
    }
    led_event(LED_EV_READY);
    health_mark("ready");

    // 10. LAST LINE: boot ran to completion, so this image is good. Keep every init above
    //    warn-and-continue, or a missing peripheral rolls back a good update.
    ota_mark_valid();
}
