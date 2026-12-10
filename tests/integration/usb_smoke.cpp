/* SPDX-License-Identifier: ISC */

#include <astrial/usb.hpp>

#include "test_assert.hpp"

namespace usb = astrial::usb;

int main()
{
    const auto devices = usb::BulkDevice::list_devices();
    ASTRIAL_REQUIRE(devices.has_value());

    const auto bad_depth = usb::BulkDevice::builder().device(1, 1).read_queue_depth(0).open();
    ASTRIAL_REQUIRE(!bad_depth && bad_depth.error() == usb::Error::InvalidArgument);

    usb::BulkConfig invalid;
    const auto invalid_result = usb::BulkDevice::open(invalid);
    ASTRIAL_REQUIRE(!invalid_result);
    ASTRIAL_REQUIRE(invalid_result.error() == make_error_code(usb::Error::InvalidArgument));

    usb::BulkConfig invalid_endpoints;
    invalid_endpoints.device.vendor_id = 0xffff;
    invalid_endpoints.device.product_id = 0xffff;
    invalid_endpoints.bulk_interface.endpoint_in = 0x01;
    invalid_endpoints.bulk_interface.endpoint_out = 0x81;
    const auto invalid_endpoints_result = usb::BulkDevice::open(invalid_endpoints);
    ASTRIAL_REQUIRE(!invalid_endpoints_result);
    ASTRIAL_REQUIRE(invalid_endpoints_result.error() ==
                    make_error_code(usb::Error::InvalidArgument));

    usb::BulkConfig missing;
    missing.device.vendor_id = 0xffff;
    missing.device.product_id = 0xffff;
    missing.auto_reconnect = false;
    const auto missing_result = usb::BulkDevice::open(missing);
    ASTRIAL_REQUIRE(!missing_result);
    ASTRIAL_REQUIRE(missing_result.error() == make_error_code(usb::Error::DeviceNotFound));

    ASTRIAL_REQUIRE(make_error_code(usb::Error::TransferStalled).message() ==
                    "USB endpoint stalled");

    const auto invalid_pool = usb::BufferPool::create(0, 1);
    ASTRIAL_REQUIRE(!invalid_pool);
    ASTRIAL_REQUIRE(invalid_pool.error() == make_error_code(usb::Error::InvalidArgument));

    auto pool = usb::BufferPool::create(4096, 2);
    ASTRIAL_REQUIRE(pool.has_value());
    ASTRIAL_REQUIRE(pool->count() == 2);
    ASTRIAL_REQUIRE(pool->buffer_size() == 4096);
    ASTRIAL_REQUIRE(pool->alignment() >= 4096);
    for (std::size_t index = 0; index < pool->count(); ++index)
    {
        const auto bytes = pool->buffer(index);
        ASTRIAL_REQUIRE(bytes.size() == 4096);
        ASTRIAL_REQUIRE(reinterpret_cast<std::uintptr_t>(bytes.data()) % pool->alignment() == 0);
    }

    const auto first = pool->acquire();
    const auto second = pool->acquire();
    ASTRIAL_REQUIRE(!first.bytes.empty());
    ASTRIAL_REQUIRE(!second.bytes.empty());
    ASTRIAL_REQUIRE(first.bytes.data() != second.bytes.data());
    ASTRIAL_REQUIRE(pool->acquire().bytes.empty()); // exhausted

    pool->release(first);
    pool->release(first); // A duplicate return must not add a second free slot.
    const auto reused = pool->acquire();
    ASTRIAL_REQUIRE(reused.bytes.data() == first.bytes.data());
    ASTRIAL_REQUIRE(pool->acquire().bytes.empty());
    pool->release(reused);
    pool->release(second);
}
