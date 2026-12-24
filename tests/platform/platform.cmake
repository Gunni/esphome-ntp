# Two platform files run on the host: the flash hook (flash_ops.cpp, ESP-IDF header fakes) and the BSD transport
# (transport_bsd.cpp over loopback sockets, a log header fake). Included from CMakeLists.txt.
set(PLATFORM_DIR ${CMAKE_CURRENT_LIST_DIR})
set(NTP_COMPONENT_DIR ${CMAKE_CURRENT_LIST_DIR}/../../components/ntp)

add_executable(flash_ops_tests ${PLATFORM_DIR}/test_flash_ops.cpp ${NTP_COMPONENT_DIR}/flash_ops.cpp
                               ${PLATFORM_DIR}/../core/test_main.cpp)
target_compile_definitions(flash_ops_tests PRIVATE USE_ESP32)
target_include_directories(flash_ops_tests PRIVATE ${PLATFORM_DIR}/fake_idf ${NTP_COMPONENT_DIR})
target_link_libraries(flash_ops_tests PRIVATE Threads::Threads)
add_test(NAME flash_ops_tests COMMAND flash_ops_tests)

add_executable(bsd_transport_tests ${PLATFORM_DIR}/test_bsd_transport.cpp ${NTP_COMPONENT_DIR}/transport_bsd.cpp
                                   ${PLATFORM_DIR}/../core/test_main.cpp)
target_compile_definitions(bsd_transport_tests PRIVATE USE_HOST)
target_include_directories(bsd_transport_tests PRIVATE ${PLATFORM_DIR}/fake ${NTP_COMPONENT_DIR})
target_link_libraries(bsd_transport_tests PRIVATE ntp_system_clock ntp_core Threads::Threads)
add_test(NAME bsd_transport_tests COMMAND bsd_transport_tests)
