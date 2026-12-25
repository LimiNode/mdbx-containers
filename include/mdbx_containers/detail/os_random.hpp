#pragma once
#ifndef MDBX_CONTAINERS_HEADER_DETAIL_OS_RANDOM_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_DETAIL_OS_RANDOM_HPP_INCLUDED

#include <cstddef>
#include <stdexcept>

#if defined(_WIN32)
#include <limits>
#include <windows.h>
#include <bcrypt.h>
#elif defined(__linux__)
#include <cerrno>
#include <sys/random.h>
#elif defined(__APPLE__)
#include <stdlib.h>
#endif

namespace mdbxc {
namespace detail {

    class OsRandomError : public std::runtime_error {
    public:
        explicit OsRandomError(const char* message) : std::runtime_error(message) {}
    };

    /// Fill a buffer from the operating system. On failure, discard its contents.
    inline void os_random_bytes(void* data, std::size_t size) {
        if (size == 0u) return;
#if defined(_WIN32)
        if (size > (std::numeric_limits<ULONG>::max)()) {
            throw OsRandomError("BCryptGenRandom buffer is too large");
        }
        if (::BCryptGenRandom(nullptr, static_cast<PUCHAR>(data), static_cast<ULONG>(size),
                              BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
            throw OsRandomError("BCryptGenRandom failed");
        }
#elif defined(__linux__)
        auto* next = static_cast<unsigned char*>(data);
        while (size != 0u) {
            const auto count = ::getrandom(next, size, 0u);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) throw OsRandomError("getrandom failed");
            next += count;
            size -= static_cast<std::size_t>(count);
        }
#elif defined(__APPLE__)
        ::arc4random_buf(data, size);
#else
        (void)data;
        throw OsRandomError("system random source is not supported on this platform");
#endif
    }

} // namespace detail
} // namespace mdbxc

#endif // MDBX_CONTAINERS_HEADER_DETAIL_OS_RANDOM_HPP_INCLUDED
