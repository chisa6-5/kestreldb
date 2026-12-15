cmake_minimum_required(VERSION 3.16)
project(KestrelTraceExample LANGUAGES CXX)

find_package(KestrelDB CONFIG REQUIRED)
add_executable(trace main.cc)
target_link_libraries(trace PRIVATE KestrelDB::kestreldb)
