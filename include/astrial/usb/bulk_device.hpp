/* SPDX-License-Identifier: ISC */

#pragma once

#include "types.hpp"
#include <memory>
#include <tl/expected.hpp>
#include <functional>

namespace astrial::usb
{
class BulkDeviceBuilder;

class BulkDevice
{
  public:
    using ReadBufferProvider = std::function<BorrowedBuffer()>;
    using ReadCallback = std::function<void(const std::error_code&, BorrowedBuffer, std::size_t)>;
    using OwnedReadCallback = std::function<void(const std::error_code&, std::span<const uint8_t>)>;
    using WriteCallback = std::function<void(const std::error_code&, std::size_t)>;

    static BulkDeviceBuilder builder();
    static tl::expected<std::vector<DeviceInfo>, std::error_code> list_devices();
    static tl::expected<BulkDevice, std::error_code> open(const BulkConfig& config);
    static tl::expected<BulkDevice, std::error_code> open(const DeviceInfo& device,
                                                          BulkConfig config = {});

    ~BulkDevice();
    BulkDevice(const BulkDevice&) = delete;
    BulkDevice& operator=(const BulkDevice&) = delete;
    BulkDevice(BulkDevice&&) noexcept;
    BulkDevice& operator=(BulkDevice&&) noexcept;

    // Starts reads into library-owned, page-aligned buffers. `data` is only
    // valid until the callback returns; copy it to retain. No provider and no
    // backpressure bookkeeping are needed.
    tl::expected<void, std::error_code> start_reads(const ReadBufferConfig& config,
                                                    OwnedReadCallback callback);
    // Starts reads into caller-owned buffers supplied by `provider`. The
    // provider must return a distinct, live buffer for every free slot.
    tl::expected<void, std::error_code> start_reads_borrowed(ReadBufferProvider provider,
                                                             ReadCallback callback);
    // Stops new reads and synchronously returns every submitted borrowed
    // buffer. Do not call from a USB callback.
    tl::expected<void, std::error_code> stop_reads();
    // Wake the event thread after a provider previously returned an empty
    // buffer. Providers and callbacks run on that event thread.
    void resume_reads();

    // The caller owns data until callback completion. Only one write may be
    // active; InterfaceBusy means the request was not accepted. USB bulk does
    // not define message boundaries; choose ZLP behavior for the device's
    // protocol rather than relying on the payload contents.
    tl::expected<void, std::error_code> async_write_borrowed(std::span<const uint8_t> data,
                                                             WriteCallback callback,
                                                             WriteOptions options = {});

    // Copies the payload before returning; uses the same single write slot.
    tl::expected<void, std::error_code>
    async_write(std::span<const uint8_t> data, WriteCallback callback, WriteOptions options = {});
    // A timeout cancels and drains the transfer before releasing the caller's buffer.
    // Blocking writes from this device's event callbacks are rejected.
    tl::expected<void, std::error_code>
    write(std::span<const uint8_t> data,
          std::chrono::milliseconds timeout = std::chrono::milliseconds{5000},
          WriteOptions options = {});

    // EP0: data.size() supplies wLength. IN requires writable storage.
    // Returns the data-stage byte count, excluding the setup packet.
    tl::expected<std::size_t, std::error_code>
    control_transfer(const ControlSetup& setup, std::span<uint8_t> data,
                     std::chrono::milliseconds timeout = std::chrono::milliseconds{1000});
    tl::expected<std::size_t, std::error_code>
    control_transfer(const ControlSetup& setup, std::span<const uint8_t> data,
                     std::chrono::milliseconds timeout = std::chrono::milliseconds{1000});

    // Mutable arrays, vectors and fixed-extent spans convert to both overloads.
    template <typename Buffer>
        requires std::is_convertible_v<Buffer, std::span<uint8_t>>
    tl::expected<std::size_t, std::error_code>
    control_transfer(const ControlSetup& setup, Buffer&& data,
                     std::chrono::milliseconds timeout = std::chrono::milliseconds{1000})
    {
        return control_transfer(setup, std::span<uint8_t>(data), timeout);
    }

    void on_disconnect(std::function<void(const std::error_code&)> callback);
    void on_reconnect(std::function<void()> callback);
    [[nodiscard]] bool is_open() const noexcept;
    [[nodiscard]] ConnectionState state() const noexcept;
    [[nodiscard]] EndpointInfo endpoint_info() const noexcept;
    [[nodiscard]] ReadBufferInfo read_buffer_info() const noexcept;
    // Counters are zero when the library was built without ASTRIAL_USB_STATS.
    [[nodiscard]] Stats stats() const noexcept;
    // May be called from a callback. The object itself must be destroyed from
    // another thread so its event thread can be joined safely.
    void close();

    // Drive libusb event handling on the caller thread when
    // `BulkConfig::run_event_thread` is false. Returns true if any transfer
    // completed, false on timeout/idle, or NotSupported when an internal event
    // thread is running.
    tl::expected<bool, std::error_code> poll_events(std::chrono::microseconds timeout);

  private:
    friend class ControlDevice;
    static tl::expected<BulkDevice, std::error_code> open_session(const BulkConfig& config,
                                                                  bool control_only);
    class Impl;
    explicit BulkDevice(std::unique_ptr<Impl> implementation);
    std::unique_ptr<Impl> m_impl;
};

class BulkDeviceBuilder
{
  public:
    BulkDeviceBuilder& vendor_id(uint16_t vid);
    BulkDeviceBuilder& product_id(uint16_t pid);
    BulkDeviceBuilder& device(uint16_t vid, uint16_t pid);
    BulkDeviceBuilder& serial_number(std::string serial);
    BulkDeviceBuilder& port_path(std::vector<uint8_t> path);
    BulkDeviceBuilder& interface_number(uint8_t number);
    BulkDeviceBuilder& extra_interface(uint8_t number);
    BulkDeviceBuilder& extra_interfaces(std::vector<uint8_t> numbers);
    BulkDeviceBuilder& endpoints(uint8_t in, uint8_t out);
    BulkDeviceBuilder& read_queue_depth(std::size_t depth);
    BulkDeviceBuilder& auto_detach_kernel_driver(bool enable);
    BulkDeviceBuilder&
    auto_reconnect(bool enable,
                   std::chrono::milliseconds interval = std::chrono::milliseconds{500});
    BulkDeviceBuilder& run_event_thread(bool enable);

    tl::expected<BulkDevice, std::error_code> open() const;
    tl::expected<BulkDevice, std::error_code> open(const DeviceInfo& device) const;

  private:
    BulkConfig m_config{};
};
} // namespace astrial::usb
