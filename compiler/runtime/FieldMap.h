#pragma once

#include "CoreAbi.h"
#include "../utility/SymbolPool.h"

#include <memory>
#include <span>
#include <vector>

namespace reverSilly::Lang::Runtime {

// Builds a non-owning FieldMapInline view over caller-owned `entries` and `buckets_buf`.
FieldMapInline build_field_map_view(
    std::span<const FieldEntry> entries, std::vector<uint32_t>& buckets_buf);

// Owns immutable flat FieldEntry[] & open-addressing uint32_t[] buffers for closed .rodata Shapes.
class FieldMapArena {
private:
    struct Storage {
        std::unique_ptr<FieldEntry[]> entries;
        std::unique_ptr<uint32_t[]> buckets;
    };

    std::vector<Storage> blocks_;

public:
    FieldMapInline build(std::span<const FieldEntry> entries);
    FieldMapInline insert(const FieldMapInline& base, SymbolId sym, const PointerLayout& rel_ptr);
};

} // namespace reverSilly::Lang::Runtime
