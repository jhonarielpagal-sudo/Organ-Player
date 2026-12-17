cmake_minimum_required(VERSION 3.22.1)
project(organ)

find_package(oboe REQUIRED CONFIG)

add_library(organ SHARED engine.cpp)

# Always optimize the audio engine, even in debug builds.
set(CMAKE_CXX_FLAGS_DEBUG "-O2 -g0")
set(CMAKE_CXX_FLAGS_RELEASE "-O3 -DNDEBUG")
target_compile_options(organ PRIVATE -O3)

target_link_libraries(organ oboe::oboe amidi log android)
