cmake_minimum_required(VERSION 3.10)
project(fix-trading VERSION 0.1.0 LANGUAGES CXX)

# standart C++14
set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# find QuickFIX
find_library(QUICKFIX_LIB quickfix REQUIRED)

# Общие include-пути
include_directories(${CMAKE_SOURCE_DIR}/src)

# === exchange sim ===
add_executable(simulator src/simulator/simulator.cpp)
target_link_libraries(simulator ${QUICKFIX_LIB} pthread)

# === trade client ===
add_executable(client_bot src/client/client_bot.cpp)
target_link_libraries(client_bot ${QUICKFIX_LIB} pthread)

# output info
message(STATUS "QuickFIX library: ${QUICKFIX_LIB}")
