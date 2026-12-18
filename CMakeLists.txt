# ESP-IDF project file (PlatformIO runs ESP-IDF's CMake build through it).
cmake_minimum_required(VERSION 3.16)

# The app version in the image header (esp_app_desc_t, shown by esptool and used by OTA tools)
# comes from FIRMWARE_VERSION in src/version.h, so there is one place to bump it.
file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/src/version.h" _fw_version_line
     REGEX "^#define[ \t]+FIRMWARE_VERSION[ \t]+\"")
string(REGEX REPLACE "^.*\"([^\"]+)\".*$" "\\1" PROJECT_VER "${_fw_version_line}")
if(NOT PROJECT_VER)
    message(FATAL_ERROR "FIRMWARE_VERSION not found in src/version.h")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(rd6024-controller)
