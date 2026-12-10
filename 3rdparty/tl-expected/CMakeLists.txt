# SPDX-License-Identifier: ISC

add_library(tl-expected INTERFACE)
target_include_directories(tl-expected SYSTEM INTERFACE
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
