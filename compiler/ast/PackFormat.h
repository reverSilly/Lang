#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace reverSilly::Lang::Ast {

// 32-byte packed executable trailer appended at EOF:
//   [0..7]   payload_size  : uint64_t little-endian (size of Ast::serialize blob)
//   [8..15]  frame_bytes   : uint64_t little-endian (root coroutine frame_stack reserve)
//   [16..23] scratch_bytes : uint64_t little-endian (root coroutine scratch_stack reserve)
//   [24..31] magic         : "LANGPK02"
inline constexpr std::array<uint8_t, 8> kPackTrailerMagic = {'L', 'A', 'N', 'G', 'P', 'K', '0', '2'};
inline constexpr size_t kPackTrailerSize = sizeof(uint64_t) * 3 + kPackTrailerMagic.size();

inline void encode_u64_le(uint64_t v, uint8_t* out) {
    for (size_t i = 0; i < 8; ++i) {
        out[i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFu);
    }
}

inline void encode_pack_trailer(
    uint64_t payload_size,
    uint64_t frame_bytes,
    uint64_t scratch_bytes,
    std::array<uint8_t, kPackTrailerSize>& out) {
    encode_u64_le(payload_size, out.data());
    encode_u64_le(frame_bytes, out.data() + 8);
    encode_u64_le(scratch_bytes, out.data() + 16);
    for (size_t i = 0; i < 8; ++i) {
        out[24 + i] = kPackTrailerMagic[i];
    }
}

inline uint64_t decode_u64_le(const uint8_t* p) {
    uint64_t v = 0;
    for (size_t i = 0; i < 8; ++i) {
        v |= static_cast<uint64_t>(p[i]) << (i * 8);
    }
    return v;
}

} // namespace reverSilly::Lang::Ast
