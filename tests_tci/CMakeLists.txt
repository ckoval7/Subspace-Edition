# Offline tests for the TCI connection code. No radio, no TCI server and
# none of the application is needed: the server is simulated on localhost.
#   ./build.sh
cmake_minimum_required(VERSION 3.20)
project(tci_tests LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

find_package(Qt6 6.4 REQUIRED COMPONENTS Core Network Test WebSockets)
enable_testing()

set(NET ${CMAKE_CURRENT_SOURCE_DIR}/../JS8_Network)

add_library(tci_net STATIC
  ${NET}/TCIClient.cpp
  ${NET}/TCISession.cpp
  ${NET}/TCIStreamFrame.cpp
  ${NET}/TciAudioPcm.cpp
  ${NET}/TciProtocolHandler.cpp
)
target_include_directories(tci_net PUBLIC ${NET})
target_link_libraries(tci_net PUBLIC Qt6::Core Qt6::Network Qt6::WebSockets)

add_executable(tci_stream_test tci_stream_test.cpp)
target_link_libraries(tci_stream_test PRIVATE tci_net Qt6::Test)
add_test(NAME tci_stream COMMAND tci_stream_test)

add_executable(tci_session_test tci_session_test.cpp TciSimServer.cpp TciSimServer.hpp)
target_link_libraries(tci_session_test PRIVATE tci_net Qt6::Test)
add_test(NAME tci_session COMMAND tci_session_test)

set_tests_properties(tci_stream tci_session PROPERTIES TIMEOUT 60)
