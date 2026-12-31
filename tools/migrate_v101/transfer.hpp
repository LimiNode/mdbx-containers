#pragma once
#ifndef MDBX_CONTAINERS_HEADER_TOOLS_MIGRATE_V101_TRANSFER_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_TOOLS_MIGRATE_V101_TRANSFER_HPP_INCLUDED

// Private, bounded pipe between the two executables. Not a backup format.
// The processes agree on native fixed-width scalar representations; never
// transfer a C++ object graph, a physical key rank or an MDBX handle.
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

namespace migration {

inline void require(bool valid, const char* message) {
    if (!valid) throw std::runtime_error(message);
}

inline std::string local_abi() {
    const std::uint64_t endian = 0x0807060504030201ULL;
    const double one = 1;
    const std::uint64_t ieee_one = 0x3ff0000000000000ULL;
    const unsigned char expected[] = {1, 2, 3, 4, 5, 6, 7, 8};
    require(CHAR_BIT == 8 && sizeof(void*) == 8 && sizeof(std::size_t) == 8 && sizeof(int) == 4 &&
            (sizeof(long) == 4 || sizeof(long) == 8) &&
            std::memcmp(&endian, expected, sizeof(endian)) == 0 &&
            sizeof(one) == sizeof(ieee_one) && std::numeric_limits<double>::is_iec559 &&
            std::memcmp(&one, &ieee_one, sizeof(one)) == 0, "unsupported local representation");
    return sizeof(long) == 8 ? "LE-LP64" : "LE-LLP64";
}

struct Claim {
    std::string schema;
    std::string abi;
    std::string digest;
    std::size_t count;

    explicit Claim(char** args) : schema(args[0]), abi(args[1]), digest(args[2]) {
        require(abi == local_abi(), "source ABI does not match executable");
        require(digest.size() == 64 && digest.find_first_not_of("0123456789abcdef") == std::string::npos,
                "expected lowercase SHA-256");
        const auto size = std::stoull(args[3]);
        require(size <= 1000000 && std::to_string(size) == args[3], "invalid or excessive row count");
        count = static_cast<std::size_t>(size);
    }

    std::string header() const {
        return "v101-rows/1 " + schema + " " + abi + " " + digest + " " + std::to_string(count) + "\n";
    }

    template<class Operation>
    void dispatch(Operation op) const {
        if (schema == "i16-u32") op.template run<std::int16_t>(*this);
        else if (schema == "i32-u32") op.template run<std::int32_t>(*this);
        else if (schema == "i64-u32") op.template run<std::int64_t>(*this);
        else if (schema == "f64-u32") op.template run<double>(*this);
        else throw std::runtime_error("unsupported source schema");
    }
};

} // namespace migration

#endif // MDBX_CONTAINERS_HEADER_TOOLS_MIGRATE_V101_TRANSFER_HPP_INCLUDED
