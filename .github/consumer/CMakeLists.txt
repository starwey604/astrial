# SPDX-License-Identifier: ISC

cmake_minimum_required(VERSION 3.22)
project(astrial_consumer LANGUAGES CXX)
find_package(astrial CONFIG REQUIRED)

# Each target must provide its own include paths, C++ standard and link dependencies.
foreach(component astrial serial usb)
    add_executable(consume_${component} main.cpp)
    target_link_libraries(consume_${component} PRIVATE astrial::${component})
    target_compile_definitions(consume_${component} PRIVATE CONSUME_${component}=1)
endforeach()
