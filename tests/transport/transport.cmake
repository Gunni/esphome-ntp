# The host transports' helpers that need no sockets (rx_stamp.h, header only) and their unit tests.
# Included from CMakeLists.txt.
file(GLOB TRANSPORT_TEST_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_LIST_DIR}/*.cpp)
add_executable(transport_tests ${TRANSPORT_TEST_SOURCES} ${CMAKE_CURRENT_LIST_DIR}/../core/test_main.cpp)
target_include_directories(transport_tests PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../../components/ntp)
add_test(NAME transport_tests COMMAND transport_tests)
