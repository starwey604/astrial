/* SPDX-License-Identifier: ISC */

#include <astrial/usb/types.hpp>

namespace astrial::usb
{
namespace
{
class ErrorCategory final : public std::error_category
{
  public:
    const char* name() const noexcept override { return "astrial.usb"; }

    std::string message(int value) const override
    {
        switch (static_cast<Error>(value))
        {
        case Error::Success:
            return "success";
        case Error::DeviceNotFound:
            return "USB device not found";
        case Error::PermissionDenied:
            return "permission denied";
        case Error::InterfaceBusy:
            return "USB interface busy";
        case Error::InvalidArgument:
            return "invalid argument";
        case Error::DeviceDisconnected:
            return "USB device disconnected";
        case Error::TransferTimeout:
            return "USB transfer timed out";
        case Error::TransferCancelled:
            return "USB transfer cancelled";
        case Error::TransferStalled:
            return "USB endpoint stalled";
        case Error::TransferOverflow:
            return "USB transfer overflow";
        case Error::NotSupported:
            return "operation not supported";
        case Error::IoError:
            return "USB I/O error";
        }
        return "unknown USB error";
    }
};

} // namespace

const std::error_category& get_error_category()
{
    static ErrorCategory category;
    return category;
}

std::error_code make_error_code(Error error)
{
    return {static_cast<int>(error), get_error_category()};
}
} // namespace astrial::usb
