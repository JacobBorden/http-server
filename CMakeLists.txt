cmake_minimum_required(VERSION 3.14)
project(http_server LANGUAGES CXX)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
include(FetchContent)
include(CTest)
find_package(Threads REQUIRED)
set(HTTP_SERVER_NETWORKING_REVISION 928837c83c3a72d8102ee8f3ffd0703a0cd44018)
set(HTTP_SERVER_TRANSPORT_TEST "" CACHE STRING "Linux transport comparison in a dedicated test build (legacy, loopback or installed)")
if(NOT HTTP_SERVER_TRANSPORT_TEST STREQUAL "")
  if(NOT BUILD_TESTING OR NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "Transport comparison requires BUILD_TESTING on Linux")
  endif()
  if(HTTP_SERVER_TRANSPORT_TEST STREQUAL "loopback")
    set(HTTP_SERVER_NETWORKING_REVISION e11d6c4b58aa7e4900fe895f66e5cd5ee415a513)
    set(NETWORKINGLIBRARY_ENABLE_LOOPBACK ON)
  elseif(HTTP_SERVER_TRANSPORT_TEST STREQUAL "installed")
    # Only the fixture uses the relocated package. SERVER stays at the legacy pin.
    if(NOT IS_ABSOLUTE "${HTTP_SERVER_LOOPBACK_PREFIX}")
      message(FATAL_ERROR "Set HTTP_SERVER_LOOPBACK_PREFIX to the absolute installation prefix")
    endif()
    # Ignore any cached package location from a previous configure.
    set(NetworkingLibrary_DIR "NetworkingLibrary_DIR-NOTFOUND")
    find_package(NetworkingLibrary CONFIG REQUIRED
      PATHS "${HTTP_SERVER_LOOPBACK_PREFIX}" NO_DEFAULT_PATH)
    message(STATUS "Installed loopback config: ${NetworkingLibrary_CONFIG}")
  elseif(NOT HTTP_SERVER_TRANSPORT_TEST STREQUAL "legacy")
    message(FATAL_ERROR "HTTP_SERVER_TRANSPORT_TEST must be empty, legacy, loopback or installed")
  endif()
  set(HTTP_SERVER_VERIFY_NETWORKING_PIN ON)
endif()
FetchContent_Declare(SERVER
  GIT_REPOSITORY https://github.com/JacobBorden/NetworkingLibrary.git
  GIT_TAG "${HTTP_SERVER_NETWORKING_REVISION}")
FetchContent_MakeAvailable(SERVER)

option(HTTP_SERVER_VERIFY_NETWORKING_PIN "Check the NetworkingLibrary Git revision during configuration" OFF)
if(HTTP_SERVER_VERIFY_NETWORKING_PIN)
  find_package(Git REQUIRED)
  if(NOT EXISTS "${server_SOURCE_DIR}/.git")
    message(FATAL_ERROR "NetworkingLibrary pin verification requires a Git checkout")
  endif()
  execute_process(
    COMMAND "${GIT_EXECUTABLE}" rev-parse --verify HEAD
    WORKING_DIRECTORY "${server_SOURCE_DIR}"
    RESULT_VARIABLE git_result
    OUTPUT_VARIABLE networking_head
    OUTPUT_STRIP_TRAILING_WHITESPACE)
  if(NOT git_result STREQUAL "0" OR NOT networking_head STREQUAL HTTP_SERVER_NETWORKING_REVISION)
    message(FATAL_ERROR "Expected NetworkingLibrary ${HTTP_SERVER_NETWORKING_REVISION}, got '${networking_head}'")
  endif()
  message(STATUS "Verified NetworkingLibrary revision: ${networking_head}")
endif()

add_library(http_server src/http.cpp)
target_compile_features(http_server PRIVATE cxx_std_20)
target_include_directories(http_server PUBLIC src "${server_SOURCE_DIR}/src/server")
target_link_libraries(http_server PUBLIC SERVER Threads::Threads)
add_executable(server.exe src/main.cpp)
target_link_libraries(server.exe PRIVATE http_server)
if(BUILD_TESTING)
  FetchContent_Declare(googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG b514bdc898e2951020cbdca1304b75f5950d1f59)
  FetchContent_MakeAvailable(googletest)
  configure_file(tests/test_resources/index.html tests/public/index.html COPYONLY)
  configure_file(tests/test_resources/binary.txt tests/public/binary.txt COPYONLY)
  add_subdirectory(tests)
endif()
