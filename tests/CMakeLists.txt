# Host build of the platform-independent core, its unit tests and the simulator.
# Usually run through tests/run.py; plain CMake works too:
#   cmake -S tests -B build && cmake --build build && ctest --test-dir build
cmake_minimum_required(VERSION 3.16)
project(esphome_ntp_core CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

set(NTP_SANITIZE "" CACHE STRING "Sanitizers: '', 'address' (ASan+UBSan) or 'thread'")
# Address families built in: dual, v4 or v6. As ESPHome's codegen does for the real build, USE_NETWORK_IPV4 /
# USE_NETWORK_IPV6 are the network: component's, and NTP_DISABLE_IPV4 / NTP_DISABLE_IPV6 are our gate on top.
# v6 is IPv6 only the way a device can have it today: both on in "ESPHome", IPv4 disabled by us.
set(NTP_FAMILIES "dual" CACHE STRING "Address families: dual, v4 or v6")
add_compile_definitions(USE_NETWORK_IPV4=1 USE_NETWORK_IPV6=1)
if(NTP_FAMILIES STREQUAL "v4")
  add_compile_definitions(NTP_DISABLE_IPV6=1)
elseif(NTP_FAMILIES STREQUAL "v6")
  add_compile_definitions(NTP_DISABLE_IPV4=1)
endif()
add_compile_options(-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion -Werror)
# Clang's thread-safety analysis (components/ntp/thread_safety.h): unguarded access is an error. GCC has no such
# analysis; the annotations are empty there. tests/lint.py builds this with clang++.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  add_compile_options(-Wthread-safety)
endif()
if(NTP_SANITIZE STREQUAL "address")
  # UBSan findings are fatal: without -fno-sanitize-recover they print and the run still passes.
  # tests/run.py runs ubsan_must_fail, built with these options, and expects it to abort.
  add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
  add_executable(ubsan_must_fail ubsan_must_fail.cpp)
elseif(NTP_SANITIZE STREQUAL "thread")
  add_compile_options(-fsanitize=thread)
  add_link_options(-fsanitize=thread)
endif()

# The platform-independent core only (the ESPHome glue next to it needs ESPHome headers). ESPHome compiles an
# external component's top folder only, not subfolders, so core and glue share components/ntp/.
set(CORE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../components/ntp)
set(CORE_SOURCES
  ${CORE_DIR}/ntp_packet.cpp
  ${CORE_DIR}/table_format.cpp
  ${CORE_DIR}/ip_address.cpp
  ${CORE_DIR}/statistics.cpp
  ${CORE_DIR}/regression.cpp
  ${CORE_DIR}/sample_filter.cpp
  ${CORE_DIR}/estimator.cpp
  ${CORE_DIR}/poller.cpp
  ${CORE_DIR}/source.cpp
  ${CORE_DIR}/refclock.cpp
  ${CORE_DIR}/selection.cpp
  ${CORE_DIR}/discipline.cpp
  ${CORE_DIR}/client_core.cpp
  ${CORE_DIR}/server_names.cpp)
add_library(ntp_core STATIC ${CORE_SOURCES})
# Components include each other as ESPHome's do ("esphome/components/ntp/clock.h"): the build gets an include
# root whose esphome/components is this repo's components/.
set(INCLUDE_ROOT ${CMAKE_CURRENT_BINARY_DIR}/include_root)
file(MAKE_DIRECTORY ${INCLUDE_ROOT}/esphome)
file(CREATE_LINK ${CMAKE_CURRENT_SOURCE_DIR}/../components ${INCLUDE_ROOT}/esphome/components SYMBOLIC)
target_include_directories(ntp_core PUBLIC ${CORE_DIR} ${INCLUDE_ROOT})

find_package(Threads REQUIRED)
file(GLOB TEST_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/core/*.cpp)
add_executable(core_tests ${TEST_SOURCES})
target_link_libraries(core_tests PRIVATE ntp_core Threads::Threads)

# The same tests on the core as a device with the ntp client alone builds it (core_config.h): no reference clock
# slots and no loop detection. Tests of those parts are guarded in their files.
add_executable(core_tests_client_only ${TEST_SOURCES} ${CORE_SOURCES})
target_compile_definitions(core_tests_client_only PRIVATE NTP_MAX_REFCLOCKS=0 NTP_HAS_SERVED=0)
target_include_directories(core_tests_client_only PRIVATE ${CORE_DIR} ${INCLUDE_ROOT})
target_link_libraries(core_tests_client_only PRIVATE Threads::Threads)

enable_testing()
add_test(NAME core_tests COMMAND core_tests)
add_test(NAME core_tests_client_only COMMAND core_tests_client_only)

if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/sim/sim_main.cpp)
  file(GLOB SIM_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/sim/*.cpp)
  add_executable(ntp_sim ${SIM_SOURCES})
  target_link_libraries(ntp_sim PRIVATE ntp_core)
  add_test(NAME ntp_sim COMMAND ntp_sim)
  # The simulator on the core as a device with the ntp client alone builds it (core_config.h): no reference clock
  # slots (no gps_pps), no loop detection (no ntp_server). Its scenarios have servers only and serve nobody, so
  # it must print what ntp_sim prints (run.py compares them).
  add_executable(ntp_sim_client_only ${SIM_SOURCES} ${CORE_SOURCES})
  target_compile_definitions(ntp_sim_client_only PRIVATE NTP_MAX_REFCLOCKS=0 NTP_HAS_SERVED=0)
  target_include_directories(ntp_sim_client_only PRIVATE ${CORE_DIR} ${INCLUDE_ROOT})
endif()
# ... and with one slot, as a node with one GPS: compiled only (the warnings are errors).
add_library(ntp_core_one_refclock OBJECT ${CORE_SOURCES})
target_compile_definitions(ntp_core_one_refclock PRIVATE NTP_MAX_REFCLOCKS=1)
target_include_directories(ntp_core_one_refclock PRIVATE ${CORE_DIR} ${INCLUDE_ROOT})

include(${CMAKE_CURRENT_SOURCE_DIR}/gps_pps/gps_pps.cmake)
include(${CMAKE_CURRENT_SOURCE_DIR}/ntp_server/ntp_server.cmake)
include(${CMAKE_CURRENT_SOURCE_DIR}/ntp_info/ntp_info.cmake)
include(${CMAKE_CURRENT_SOURCE_DIR}/transport/transport.cmake)
include(${CMAKE_CURRENT_SOURCE_DIR}/platform/platform.cmake)

# Stack frames. On the device the core and the components' plain C++ run on ESPHome's loop task, 8 KB of stack in
# all: every function's frame stays under NTP_MAX_FRAME bytes (the warnings are errors). Built at -O0 as well, where
# no compiler leaves out a temporary: GCC at -O2 on the host drops the copy in `*this = T{}`, GCC 14 for the ESP32
# doesn't, and a 7.5 KB frame in Source::start crashed the device at boot (components/ntp/reset.h). Not under the
# sanitizers, whose frames are larger by design.
if(NTP_SANITIZE STREQUAL "")
  set(NTP_MAX_FRAME 2048)
  set(FRAME_TARGETS ntp_core ntp_core_one_refclock gps_pps_core ntp_server_core ntp_info_core ntp_system_clock)
  foreach(target ${FRAME_TARGETS})
    target_compile_options(${target} PRIVATE -Wframe-larger-than=${NTP_MAX_FRAME})
  endforeach()
  add_library(ntp_frames_O0 OBJECT ${CORE_SOURCES} ${GPS_PPS_DIR}/pps_labeler.cpp ${GPS_PPS_DIR}/pps_clock.cpp
                                   ${NTP_SERVER_DIR}/server_core.cpp ${NTP_INFO_DIR}/info_core.cpp)
  target_compile_options(ntp_frames_O0 PRIVATE -O0 -Wframe-larger-than=${NTP_MAX_FRAME})
  target_include_directories(ntp_frames_O0 PRIVATE ${CORE_DIR} ${GPS_PPS_DIR} ${NTP_SERVER_DIR} ${NTP_INFO_DIR}
                                                   ${INCLUDE_ROOT})
endif()
