# ntp_server: the plain C++ part of the component (server_core.cpp, next to its ESPHome glue) and its unit tests.
# Included from CMakeLists.txt; needs the ntp_core target (packets, seqlock, clocks).
set(NTP_SERVER_DIR ${CMAKE_CURRENT_LIST_DIR}/../../components/ntp_server)
add_library(ntp_server_core STATIC ${NTP_SERVER_DIR}/server_core.cpp)
target_include_directories(ntp_server_core PUBLIC ${NTP_SERVER_DIR})
target_link_libraries(ntp_server_core PUBLIC ntp_core)
# The system clock's step counter (the SystemClock's generation), which the tests read.
add_library(ntp_system_clock STATIC ${CMAKE_CURRENT_LIST_DIR}/../../components/ntp/system_clock.cpp)
target_compile_definitions(ntp_system_clock PRIVATE USE_HOST)
target_link_libraries(ntp_system_clock PUBLIC ntp_core)

file(GLOB NTP_SERVER_TEST_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_LIST_DIR}/*.cpp)
add_executable(ntp_server_tests ${NTP_SERVER_TEST_SOURCES} ${CMAKE_CURRENT_LIST_DIR}/../core/test_main.cpp)
target_link_libraries(ntp_server_tests PRIVATE ntp_server_core ntp_system_clock ntp_core Threads::Threads)
add_test(NAME ntp_server_tests COMMAND ntp_server_tests)
