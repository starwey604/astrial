/* SPDX-License-Identifier: ISC */

#if defined(CONSUME_astrial)
#include <astrial/astrial.hpp>
#elif defined(CONSUME_serial)
#include <astrial/serial.hpp>
#else
#include <astrial/usb.hpp>
#endif

int main()
{
#if !defined(CONSUME_usb)
    (void)astrial::Serial::list_ports();
#endif
#if !defined(CONSUME_serial)
    return astrial::usb::BufferPool::create(64, 1) ? 0 : 1;
#endif
}
