#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace reverSilly::Lang::Utility {

using SymbolId = uint64_t;

// Deterministic 64-bit content hash (FNV-1a 64-bit + Murmur3 fmix64 avalanche).
// 0 is strictly reserved as the invalid/unbound sentinel; hash == 0 maps to 1.
constexpr SymbolId hash_symbol(std::string_view text) noexcept {
    uint64_t h = 14695981039346656037ULL;
    for (char ch : text) {
        h ^= static_cast<uint64_t>(static_cast<uint8_t>(ch));
        h *= 1099511628211ULL;
    }
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33;
    return h == 0 ? 1ULL : h;
}

} // namespace reverSilly::Lang::Utility
