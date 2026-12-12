# SPDX-License-Identifier: ISC

function(astrial_test_tool name source)
    add_executable(${name} ${source})
    target_link_libraries(${name} PRIVATE ${ARGN})
    target_include_directories(${name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_features(${name} PRIVATE cxx_std_20)
    astrial_enable_warnings(${name})
endfunction()

function(astrial_test name source)
    astrial_test_tool(${name} ${source} ${ARGN})
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES TIMEOUT 15)
endfunction()

if(ASTRIAL_BUILD_HIL)
    astrial_test(astrial_serial_hil hil/serial_hil.cpp astrial::serial)
    set_tests_properties(astrial_serial_hil PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
    if(TARGET astrial_usb)
        astrial_test_tool(astrial_usb_lifecycle_hil hil/usb_lifecycle_hil.cpp astrial::usb)
        astrial_test_tool(astrial_usb_latency_hil hil/usb_perf_hil.cpp astrial::usb)
        target_compile_definitions(astrial_usb_latency_hil PRIVATE ASTRIAL_USB_LATENCY_TEST=1)
        astrial_test_tool(astrial_usb_throughput_hil hil/usb_perf_hil.cpp astrial::usb)
        astrial_test_tool(astrial_usb_latency_raw_hil hil/usb_latency_raw_hil.cpp LibUSB::LibUSB)
    endif()
endif()

if(NOT ASTRIAL_BUILD_TESTS)
    return()
endif()

astrial_test(astrial_list_ports_smoke integration/list_ports_smoke.cpp astrial::serial)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR APPLE)
    astrial_test(astrial_virtual_serial integration/virtual_serial.cpp astrial::serial)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_link_libraries(astrial_virtual_serial PRIVATE util)
    endif()
endif()

# Linker wrapping only intercepts calls from a statically linked transport.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT BUILD_SHARED_LIBS)
    astrial_test(astrial_serial_controls unit/serial_controls.cpp astrial::serial util)
    target_link_options(astrial_serial_controls PRIVATE
        "LINKER:--wrap=ioctl" "LINKER:--wrap=tcgetattr" "LINKER:--wrap=tcsetattr")
endif()

if(TARGET astrial_usb)
    astrial_test(astrial_usb_smoke integration/usb_smoke.cpp astrial::usb)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT BUILD_SHARED_LIBS)
        astrial_test(astrial_usb_hotpath unit/usb_hotpath.cpp astrial::usb LibUSB::LibUSB)
        foreach(fn init exit get_device_list free_device_list get_device_descriptor open close
                get_bus_number get_device_address get_port_numbers set_auto_detach_kernel_driver
                get_active_config_descriptor free_config_descriptor claim_interface release_interface
                dev_mem_alloc submit_transfer cancel_transfer interrupt_event_handler
                handle_events_timeout_completed)
            target_link_options(astrial_usb_hotpath PRIVATE "LINKER:--wrap=libusb_${fn}")
        endforeach()
        if(ASTRIAL_USB_STATS OR ASTRIAL_BUILD_HIL)
            target_compile_definitions(astrial_usb_hotpath PRIVATE ASTRIAL_TEST_EXPECT_STATS=1)
        endif()
    endif()
endif()
