# The firmware's main component: everything under src/.
#   main.cpp        boot sequence
#   app/            ESP-IDF glue: Wi-Fi, OTA, web server, API, store, health, admin, LED, button
#   core/           portable C++ (Modbus, model table, guard, ...), also built on the PC (test_host/)
#   generated/      web_assets.{h,c}, written by tools/embed_web.py before the build
# Sources are collected recursively so a new file needs no edit here (CONFIGURE_DEPENDS is not
# allowed: ESP-IDF also runs this file in CMake script mode). After adding a file, a clean
# reconfigure picks it up (PlatformIO does this when the file list changes).
file(GLOB_RECURSE fw_srcs
    "${CMAKE_CURRENT_SOURCE_DIR}/*.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/*.cpp")

# Headers are included by path from src/ ("app/store.h", "core/...", "generated/web_assets.h").
# ESP-IDF refuses include directories that do not exist, so optional ones are added only if present.
set(fw_includes ".")
foreach(dir app core)
    if(IS_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/${dir}")
        list(APPEND fw_includes "${dir}")
    endif()
endforeach()

idf_component_register(
    SRCS ${fw_srcs}
    INCLUDE_DIRS ${fw_includes}
    REQUIRES
        app_update      # esp_ota_ops: OTA slots, rollback (app/ota.c)
        driver          # gpio (buttons), uart (supply link), RMT via led_strip
        esp_app_format  # esp_app_get_description (version, build date)
        esp_event
        esp_http_client # GitHub release check and download (app/ota_github.c)
        esp_http_server # web UI, REST API, WebSocket (app/web_server.c)
        esp_netif
        esp_partition
        esp_psram
        esp_timer
        esp_wifi
        espcoredump     # last crash summary for /api/health (app/health.c)
        heap
        json            # cJSON: request bodies and API answers
        lwip
        mbedtls         # CA bundle for TLS, SHA-256 for the admin PIN
        mqtt            # esp-mqtt: the MQTT client (app/mqtt_service.cpp)
        nvs_flash
        spi_flash       # flash size for /api/info
        wpa_supplicant  # WPA2/WPA3-Enterprise (esp_eap_client.h); only a PRIV_REQUIRES of esp_wifi
        benchlink       # managed component (idf_component.yml): the Benchlink device library
        mdns            # managed component (idf_component.yml)
        led_strip       # managed component (idf_component.yml)
        littlefs        # managed component (idf_component.yml): /data (app/fs.c)
)

# C++ (core/ and the psu service) builds as gnu++2b, ESP-IDF 5.2's default. C++ exceptions and
# RTTI are off (ESP-IDF defaults), so code here must not throw or use dynamic_cast/typeid.

# No function in our code may need more than 3 KB of stack for itself. The smallest task stacks are
# 3-8 KB (the start-up task has 8 KB), and on the PC, where the tests run, the stack is 8 MB, so a
# large local or a temporary copy of a big struct (a whole Program is about 19 KB) is caught only
# here. It crashed the first boot on a real board. Raise the limit only together with the stack of
# every task that calls the function.
# Every warning in our code fails the build (CLAUDE.md: 0 warnings). A route table with one entry
# more than its declared size, for example, is only a warning, and that route would answer 404.
target_compile_options(${COMPONENT_LIB} PRIVATE -Werror -Werror=stack-usage=3072)
