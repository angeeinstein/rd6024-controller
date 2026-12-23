# The controller's Benchlink part (src/bench) built for a PC, on a simulated controller, and tested
# with Benchlink's own device test tool. No ESP32 and no supply needed.
#
#   cmake -S test_bench -B build/bench && cmake --build build/bench -j
#   python -m pip install websockets
#   python test_bench/test_bench.py
#
# The Benchlink library comes from its repository at the commit the firmware uses
# (src/idf_component.yml), or from -DBENCHLINK_DIR=<a checkout>.
cmake_minimum_required(VERSION 3.16)
project(rd6024_bench CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
add_link_options(-fsanitize=address,undefined)

set(SRC ${CMAKE_CURRENT_SOURCE_DIR}/../src)
set(BENCHLINK_DIR "" CACHE PATH "a checkout of the Benchlink repository")
if(NOT BENCHLINK_DIR)
  file(STRINGS ${SRC}/idf_component.yml line REGEX "^ *version: *[0-9a-f]+ *$")
  string(REGEX MATCH "[0-9a-f]+ *$" commit "${line}")
  string(STRIP "${commit}" commit)
  string(LENGTH "${commit}" n)
  if(NOT n EQUAL 40)
    message(FATAL_ERROR "src/idf_component.yml: the commit of the benchlink component was not found")
  endif()
  include(FetchContent)
  FetchContent_Declare(benchlink GIT_REPOSITORY https://github.com/angeeinstein/benchlink.git GIT_TAG ${commit}
                       SOURCE_SUBDIR firmware/none)
  FetchContent_MakeAvailable(benchlink)
  set(BENCHLINK_DIR ${benchlink_SOURCE_DIR})
endif()
# For test_bench.py: where the device test tool is.
file(WRITE ${CMAKE_BINARY_DIR}/benchlink_dir.txt "${BENCHLINK_DIR}")

add_subdirectory(${BENCHLINK_DIR}/firmware/host ${CMAKE_BINARY_DIR}/benchlink EXCLUDE_FROM_ALL)

file(GLOB CORE CONFIGURE_DEPENDS ${SRC}/core/*.cpp)
add_executable(sim_controller sim_controller.cpp ${SRC}/bench/bench_device.cpp ${CORE})
target_include_directories(sim_controller PRIVATE ${SRC}/bench ${SRC}/core)
target_link_libraries(sim_controller PRIVATE benchlink)
target_compile_options(sim_controller PRIVATE -Wall -Wextra -Werror -Wno-unused-parameter
                       -Wno-maybe-uninitialized)  # false alarms in ArduinoJson with the sanitizers
