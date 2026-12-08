# ntp_info: the plain C++ part of the component (info_core.cpp, next to its ESPHome glue) and its unit tests.
# Included from CMakeLists.txt; needs the ntp_core target (the client it reads).
set(NTP_INFO_DIR ${CMAKE_CURRENT_LIST_DIR}/../../components/ntp_info)
add_library(ntp_info_core STATIC ${NTP_INFO_DIR}/info_core.cpp)
target_include_directories(ntp_info_core PUBLIC ${NTP_INFO_DIR})
target_link_libraries(ntp_info_core PUBLIC ntp_core)

file(GLOB NTP_INFO_TEST_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_LIST_DIR}/*.cpp)
add_executable(ntp_info_tests ${NTP_INFO_TEST_SOURCES} ${CMAKE_CURRENT_LIST_DIR}/../core/test_main.cpp)
target_link_libraries(ntp_info_tests PRIVATE ntp_info_core ntp_core)
add_test(NAME ntp_info_tests COMMAND ntp_info_tests)
