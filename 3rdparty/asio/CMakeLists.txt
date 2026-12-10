# SPDX-License-Identifier: ISC

add_library(asio_standalone INTERFACE)
target_include_directories(asio_standalone SYSTEM INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/include")
