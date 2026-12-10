# SPDX-License-Identifier: ISC

function(astrial_example transport name library)
    set(target ${transport}_${name})
    add_executable(${target} ${transport}/${name}.cpp)
    target_link_libraries(${target} PRIVATE ${library})
    astrial_enable_warnings(${target})
endfunction()

foreach(example 01_list_ports 02_connect 03_reconnect 04_async_write)
    astrial_example(serial ${example} astrial::serial)
endforeach()
if(TARGET astrial_usb)
    astrial_example(usb 01_list_devices astrial::astrial)
    astrial_example(usb 02_bulk_transfer astrial::usb)
    astrial_example(usb 03_borrowed_pool astrial::usb)
endif()
