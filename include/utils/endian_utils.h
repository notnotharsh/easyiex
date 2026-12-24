#pragma once
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <type_traits>

template <typename T>
static constexpr T ReadLittleEndian(std::span<const std::byte> p) {
    static_assert(std::is_integral_v<T>);
    if !consteval {
        if constexpr (std::endian::native == std::endian::little) {
            T result;
            std::memcpy(&result, p.data(), sizeof(T));
            return result;
        }
    }
    using U = std::make_unsigned_t<T>;
    U result = 0;
    for (size_t i = 0; i < sizeof(T); i++)
        result |= (static_cast<U>(std::to_integer<uint8_t>(p[i])) << (8 * i));
    return static_cast<T>(result);
}

template <typename T>
static constexpr T ReadLittleEndian(std::span<const std::byte> p, int offset) {
    return ReadLittleEndian<T>(p.subspan(offset, sizeof(T)));
}

std::string Int64ToTicker(int64_t value);