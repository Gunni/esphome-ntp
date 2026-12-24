# gps_pps: the plain C++ part of the component (pps_*.cpp, next to its ESPHome glue) and its unit tests.
# Included from CMakeLists.txt; needs the ntp_core target (the clock model, regression and discipline).
set(GPS_PPS_DIR ${CMAKE_CURRENT_LIST_DIR}/../../components/gps_pps)
add_library(gps_pps_core STATIC ${GPS_PPS_DIR}/pps_labeler.cpp ${GPS_PPS_DIR}/pps_clock.cpp)
target_include_directories(gps_pps_core PUBLIC ${GPS_PPS_DIR})
target_link_libraries(gps_pps_core PUBLIC ntp_core)

file(GLOB GPS_PPS_TEST_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_LIST_DIR}/*.cpp)
add_executable(gps_pps_tests ${GPS_PPS_TEST_SOURCES} ${CMAKE_CURRENT_LIST_DIR}/../core/test_main.cpp)
target_link_libraries(gps_pps_tests PRIVATE gps_pps_core Threads::Threads)
add_test(NAME gps_pps_tests COMMAND gps_pps_tests)
