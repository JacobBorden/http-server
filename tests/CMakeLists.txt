file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/public/empty.txt" "")
add_executable(my_tests http_server_tests.cpp)
target_link_libraries(my_tests PRIVATE http_server GTest::gtest_main)
include(GoogleTest)
gtest_discover_tests(my_tests WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}" DISCOVERY_TIMEOUT 30)

if(NOT HTTP_SERVER_TRANSPORT_TEST STREQUAL "")
  add_executable(transport_test transport_test.cpp)
  target_compile_features(transport_test PRIVATE cxx_std_20)
  target_link_libraries(transport_test PRIVATE http_server GTest::gtest_main)
  if(HTTP_SERVER_TRANSPORT_TEST STREQUAL "installed")
    target_link_libraries(transport_test PRIVATE NetworkingLibrary::loopback)
    target_compile_definitions(transport_test PRIVATE TEST_LOOPBACK_TRANSPORT)
  elseif(HTTP_SERVER_TRANSPORT_TEST STREQUAL "loopback")
    target_link_libraries(transport_test PRIVATE networking_loopback)
    target_compile_definitions(transport_test PRIVATE TEST_LOOPBACK_TRANSPORT)
  else()
    # Legacy GetPort returns the requested port (zero), not the port assigned by Linux.
    target_link_options(transport_test PRIVATE "LINKER:--wrap=listen")
  endif()
  gtest_discover_tests(transport_test
    TEST_PREFIX "${HTTP_SERVER_TRANSPORT_TEST}."
    PROPERTIES TIMEOUT 15)
endif()
