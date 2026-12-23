# Host tests of src/core: the pure C++ logic, built and run on the PC.
#
#   cmake -S test_host -B build/host && cmake --build build/host -j && ctest --test-dir build/host --output-on-failure
#
# Built with the firmware's constraints (C++17, no exceptions, no RTTI) and with
# AddressSanitizer and UndefinedBehaviorSanitizer (turn them off with -DRDC_SANITIZE=OFF, e.g.
# on a compiler without them).
cmake_minimum_required(VERSION 3.16)
project(rdc_host_tests CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Debug)
endif()

option(RDC_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer" ON)

set(CORE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../src/core)
file(GLOB CORE_SOURCES CONFIGURE_DEPENDS ${CORE_DIR}/*.cpp)

# The firmware constraints: no exceptions, no RTTI. Warnings are errors.
add_compile_options(-Wall -Wextra -Werror -pedantic -Wshadow -fno-exceptions -fno-rtti)

if(RDC_SANITIZE)
  # vptr checks need RTTI, which the firmware does not have.
  set(SANITIZE_FLAGS -fsanitize=address,undefined -fno-sanitize=vptr -fno-sanitize-recover=all
                     -fno-omit-frame-pointer)
  add_compile_options(${SANITIZE_FLAGS})
  add_link_options(${SANITIZE_FLAGS})
endif()

add_library(rdc_core STATIC ${CORE_SOURCES})
target_include_directories(rdc_core PUBLIC ${CORE_DIR})

enable_testing()

set(TESTS modbus_rtu rd_models sim_rd60xx modbus_master poll_scheduler guard pending history events
          integration charge_profile battery_model charger all_profiles charge_link charge_session
          json program sequencer regulator auto_off automation_session
          rec_format rec_writer rec_reader long_history rec_csv rec_session query lfs_layout
          scpi modbus_view modbus_framing oncrpc netmask rx_spill
          sha256 mqtt_topics mqtt_payloads mqtt_commands ha_discovery notify tz_rule input_source soft_i2c bench_rules)
foreach(t IN LISTS TESTS)
  add_executable(test_${t} test_${t}.cpp test_main.cpp)
  target_include_directories(test_${t} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(test_${t} PRIVATE rdc_core)
  # The example programs (programs/*.json), read by test_program.
  target_compile_definitions(test_${t} PRIVATE RDC_PROGRAMS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../programs")
  # The golden recordings (tools/tests/data/*.rec, *.csv), written by the rec tests with
  # RDC_UPDATE_GOLDEN=1 and read by tools/tests/test_rec2csv.py.
  target_compile_definitions(test_${t} PRIVATE RDC_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../tools/tests/data")
  # Time zone rules and their offsets, written by web/test/zone.test.ts and read by test_tz_rule.
  target_compile_definitions(test_${t} PRIVATE RDC_ZONES_FILE="${CMAKE_CURRENT_SOURCE_DIR}/data/zones.txt")
  add_test(NAME ${t} COMMAND test_${t})
endforeach()

# The engines once more as the firmware runs them on the real supply: wide reads, about 105 ms for
# every answer (bench_config.h).
foreach(t sequencer regulator auto_off automation_session charge_session)
  add_test(NAME ${t}_wide COMMAND test_${t})
  set_tests_properties(${t}_wide PROPERTIES ENVIRONMENT "RDC_WIDE=1")
endforeach()
