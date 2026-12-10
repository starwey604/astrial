/* SPDX-License-Identifier: ISC */

#pragma once

namespace astrial
{
enum class ConnectionState
{
    Disconnected,
    Connected,
    Reconnecting,
    Closed
};
} // namespace astrial
