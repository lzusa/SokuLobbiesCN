cmake_minimum_required(VERSION 3.15)
project(SokuSpectatorCore LANGUAGES CXX)
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "The spectator core requires Linux epoll/recvmmsg")
endif()
find_package(ZLIB REQUIRED)
add_executable(SokuSpectatorCore main.cpp)
target_compile_features(SokuSpectatorCore PRIVATE cxx_std_17)
target_compile_definitions(SokuSpectatorCore PRIVATE _GNU_SOURCE)
target_compile_options(SokuSpectatorCore PRIVATE -Wall -Wextra -Wconversion -Wshadow)
target_link_libraries(SokuSpectatorCore PRIVATE ZLIB::ZLIB)
option(SPECTATOR_SANITIZE "Enable address/undefined behaviour sanitizers" OFF)
if(SPECTATOR_SANITIZE)
  target_compile_options(SokuSpectatorCore PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
  target_link_options(SokuSpectatorCore PRIVATE -fsanitize=address,undefined)
endif()
include(CTest)
find_package(Python3 COMPONENTS Interpreter QUIET)
if(BUILD_TESTING AND Python3_Interpreter_FOUND)
  add_test(NAME NativeSpectatorProtocol
    COMMAND ${CMAKE_COMMAND} -E env SOKU_NATIVE_CORE=$<TARGET_FILE:SokuSpectatorCore>
      ${Python3_EXECUTABLE} -m unittest discover -s ${CMAKE_CURRENT_SOURCE_DIR}/../../tests
      -p test_spectator_native_core.py)
  set_tests_properties(NativeSpectatorProtocol PROPERTIES TIMEOUT 120)
  add_test(NAME NativeReplayArchive
    COMMAND ${CMAKE_COMMAND} -E env SOKU_NATIVE_CORE=$<TARGET_FILE:SokuSpectatorCore>
      ${Python3_EXECUTABLE} -m unittest discover -s ${CMAKE_CURRENT_SOURCE_DIR}/../../tests
      -p test_spectator_replay_archive.py)
  set_tests_properties(NativeReplayArchive PROPERTIES TIMEOUT 30)
endif()
