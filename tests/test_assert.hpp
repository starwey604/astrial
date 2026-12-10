/* SPDX-License-Identifier: ISC */

#pragma once

#include <cstdlib>
#include <iostream>
#include <string_view>

namespace astrial::test
{
[[noreturn]] inline void fail(const char* file, int line, const char* expression,
                              std::string_view message)
{
    std::cerr << file << ':' << line << ": requirement failed: " << expression;
    if (!message.empty())
        std::cerr << " (" << message << ')';
    std::cerr << '\n';
    std::abort();
}
} // namespace astrial::test

#define ASTRIAL_REQUIRE_MSG(expr, msg)                                                             \
    do                                                                                             \
    {                                                                                              \
        if (!(expr))                                                                               \
            ::astrial::test::fail(__FILE__, __LINE__, #expr, msg);                                 \
    } while (false)
#define ASTRIAL_REQUIRE(expr) ASTRIAL_REQUIRE_MSG(expr, "")
