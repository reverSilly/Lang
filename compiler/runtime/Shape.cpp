#include "Shape.h"
#include "../utility/SymbolHash.h"

#include <algorithm>
#include <tuple>

namespace {

using namespace reverSilly::Lang::Runtime;
using reverSilly::Lang::Utility::hash_symbol;

FieldEntry make_static_fe(std::string_view name, uint64_t offset, const ShapeLayout* sub, uint8_t mut = 0) noexcept {
    return FieldEntry{
        hash_symbol(name),
        static_cast<uint8_t>(SlotState::Live),
        {},
        PointerLayout{offset, reinterpret_cast<uint64_t>(sub), mut},
    };
}

inline uint64_t splitmix64(uint64_t x) noexcept {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

inline uint64_t hash_field_entry(const FieldEntry& e) noexcept {
    uint64_t h = splitmix64(e.offset());
    h ^= splitmix64(e.sym ^ 0x517cc1b727220a95ULL);
    h ^= splitmix64(e.sub_shape_addr() ^ 0x2545f4914f6cdd1dULL);
    h ^= splitmix64((static_cast<uint64_t>(e.state) << 8) | static_cast<uint64_t>(e.mutability()));
    return splitmix64(h);
}

inline bool entry_eq(const FieldEntry& a, const FieldEntry& b) noexcept {
    return a.sym == b.sym &&
           a.state == b.state &&
           a.offset() == b.offset() &&
           a.sub_shape_addr() == b.sub_shape_addr() &&
           a.mutability() == b.mutability();
}

inline auto entry_key_tuple(const FieldEntry& e) noexcept {
    return std::tuple<uint64_t, SymbolId, uint8_t, uint64_t, uint8_t>(
        e.offset(), e.sym, e.state, e.sub_shape_addr(), e.mutability());
}

} // namespace

extern "C" {

const reverSilly::Lang::Runtime::ShapeLayout lang_builtin_shape_unit{0, 1, FieldMapInline{}};
const reverSilly::Lang::Runtime::ShapeLayout lang_builtin_shape_raw1{1, 1, FieldMapInline{}};
const reverSilly::Lang::Runtime::ShapeLayout lang_builtin_shape_raw2{2, 2, FieldMapInline{}};
const reverSilly::Lang::Runtime::ShapeLayout lang_builtin_shape_raw4{4, 4, FieldMapInline{}};
const reverSilly::Lang::Runtime::ShapeLayout lang_builtin_shape_raw8{8, 8, FieldMapInline{}};

static const FieldEntry kFieldMapEntries[5] = {
    make_static_fe("entries_ptr", 0, &lang_builtin_shape_raw8),
    make_static_fe("count", 8, &lang_builtin_shape_raw4),
    make_static_fe("bucket_mask", 12, &lang_builtin_shape_raw4),
    make_static_fe("buckets_ptr", 16, &lang_builtin_shape_raw8),
    make_static_fe("__field_map_tag", 24, &lang_builtin_shape_unit),
};
const reverSilly::Lang::Runtime::ShapeLayout lang_builtin_shape_field_map{
    24, 8, FieldMapInline{reinterpret_cast<uint64_t>(kFieldMapEntries), 5, 0, 0},
};

static const FieldEntry kShapeMetaEntries[4] = {
    make_static_fe("size", 0, &lang_builtin_shape_raw8),
    make_static_fe("align", 8, &lang_builtin_shape_raw8),
    make_static_fe("fields", 16, &lang_builtin_shape_field_map),
    make_static_fe("__shape_tag", 40, &lang_builtin_shape_unit),
};
const reverSilly::Lang::Runtime::ShapeLayout lang_builtin_shape_meta{
    40, 8, FieldMapInline{reinterpret_cast<uint64_t>(kShapeMetaEntries), 4, 0, 0},
};

static const FieldEntry kSymbolEntries[2] = {
    make_static_fe("__raw", 0, &lang_builtin_shape_raw8),
    make_static_fe("__sym_tag", 8, &lang_builtin_shape_unit),
};
const reverSilly::Lang::Runtime::ShapeLayout lang_builtin_shape_symbol{
    8, 8, FieldMapInline{reinterpret_cast<uint64_t>(kSymbolEntries), 2, 0, 0},
};

static const FieldEntry kPointerEntries[4] = {
    make_static_fe("addr", 0, &lang_builtin_shape_raw8),
    make_static_fe("shape_ptr", 8, &lang_builtin_shape_raw8),
    make_static_fe("mutability", 16, &lang_builtin_shape_raw1),
    make_static_fe("__ptr_tag", 17, &lang_builtin_shape_unit),
};
const reverSilly::Lang::Runtime::ShapeLayout lang_builtin_shape_pointer{
    24, 8, FieldMapInline{reinterpret_cast<uint64_t>(kPointerEntries), 4, 0, 0},
};

static const FieldEntry kFieldEntryEntries[3] = {
    make_static_fe("sym", 0, &lang_builtin_shape_symbol),
    make_static_fe("state", 8, &lang_builtin_shape_raw1),
    make_static_fe("ptr", 16, &lang_builtin_shape_pointer),
};
const reverSilly::Lang::Runtime::ShapeLayout lang_builtin_shape_field_entry{
    40, 8, FieldMapInline{reinterpret_cast<uint64_t>(kFieldEntryEntries), 3, 0, 0},
};

static const FieldEntry kPrototypeEntries[2] = {
    make_static_fe("__raw", 0, &lang_builtin_shape_raw8),
    make_static_fe("__proto_tag", 8, &lang_builtin_shape_unit),
};
const reverSilly::Lang::Runtime::ShapeLayout lang_builtin_shape_prototype{
    8, 8, FieldMapInline{reinterpret_cast<uint64_t>(kPrototypeEntries), 2, 0, 0},
};

static const FieldEntry kProtoDescEntries[2] = {
    make_static_fe("__raw", 0, &lang_builtin_shape_raw8),
    make_static_fe("__proto_desc_tag", 8, &lang_builtin_shape_unit),
};
const reverSilly::Lang::Runtime::ShapeLayout lang_builtin_shape_proto_desc{
    8, 8, FieldMapInline{reinterpret_cast<uint64_t>(kProtoDescEntries), 2, 0, 0},
};

static const FieldEntry kHandleEntries[2] = {
    make_static_fe("__raw", 0, &lang_builtin_shape_raw8),
    make_static_fe("__handle_tag", 8, &lang_builtin_shape_unit),
};
const reverSilly::Lang::Runtime::ShapeLayout lang_builtin_shape_handle{
    8, 8, FieldMapInline{reinterpret_cast<uint64_t>(kHandleEntries), 2, 0, 0},
};

} // extern "C"

namespace reverSilly::Lang::Runtime {

size_t ShapeLayoutHash::hash_layout(const ShapeLayout& sl) noexcept {
    uint64_t h = splitmix64(sl.size) ^ splitmix64(sl.align ^ 0x9e3779b97f4a7c15ULL);
    h ^= splitmix64(sl.fields.count);
    uint64_t sum = 0;
    uint64_t xor_acc = 0;
    const FieldEntry* arr = sl.fields.entries_begin();
    for (uint32_t i = 0; i < sl.fields.count; ++i) {
        const uint64_t eh = hash_field_entry(arr[i]);
        sum += eh;
        xor_acc ^= eh;
    }
    h ^= splitmix64(sum);
    h ^= splitmix64(xor_acc ^ 0xd6e8feb86659fd93ULL);
    return static_cast<size_t>(h);
}

bool ShapeLayoutEq::layout_eq(const ShapeLayout& a, const ShapeLayout& b) noexcept {
    if (a.size != b.size || a.align != b.align || a.fields.count != b.fields.count) {
        return false;
    }
    const uint32_t n = a.fields.count;
    if (n == 0) return true;

    const FieldEntry* ea = a.fields.entries_begin();
    const FieldEntry* eb = b.fields.entries_begin();

    // Fast path: in-order equality (0 allocations).
    uint32_t first_diff = 0;
    while (first_diff < n && entry_eq(ea[first_diff], eb[first_diff])) {
        ++first_diff;
    }
    if (first_diff == n) return true;

    const uint32_t m = n - first_diff;
    auto cmp = [](const FieldEntry* x, const FieldEntry* y) noexcept {
        return entry_key_tuple(*x) < entry_key_tuple(*y);
    };
    constexpr uint32_t kStackCap = 64;
    if (m <= kStackCap) {
        const FieldEntry* sa[kStackCap];
        const FieldEntry* sb[kStackCap];
        for (uint32_t k = 0; k < m; ++k) { sa[k] = &ea[first_diff + k]; sb[k] = &eb[first_diff + k]; }
        std::sort(sa, sa + m, cmp);
        std::sort(sb, sb + m, cmp);
        for (uint32_t k = 0; k < m; ++k) if (!entry_eq(*sa[k], *sb[k])) return false;
        return true;
    }
    std::vector<const FieldEntry*> sa(m), sb(m);
    for (uint32_t k = 0; k < m; ++k) { sa[k] = &ea[first_diff + k]; sb[k] = &eb[first_diff + k]; }
    std::sort(sa.begin(), sa.end(), cmp);
    std::sort(sb.begin(), sb.end(), cmp);
    for (uint32_t k = 0; k < m; ++k) if (!entry_eq(*sa[k], *sb[k])) return false;
    return true;
}

uint64_t align_up(uint64_t value, uint64_t alignment) noexcept {
    if (alignment <= 1) return value;
    return (value + alignment - 1) & ~(alignment - 1);
}

ShapeArena::ShapeArena(SymbolPool& syms) {
    bootstrap(syms);
}

uint64_t ShapeArena::register_static_shape(const ShapeLayout* layout) {
    if (!layout) {
        return 0;
    }
    const uint64_t addr = reinterpret_cast<uint64_t>(layout);
    if (owned_addrs_.contains(addr)) {
        return addr;
    }
    auto [it, inserted] = intern_table_.insert(layout);
    owned_addrs_.insert(addr);
    return reinterpret_cast<uint64_t>(*it);
}

uint64_t ShapeArena::intern_shape(const ShapeLayout& sl) {
    if (auto it = intern_table_.find(sl); it != intern_table_.end()) {
        return reinterpret_cast<uint64_t>(*it);
    }
    auto s = std::make_unique<ShapeLayout>();
    s->size = sl.size;
    s->align = sl.align;
    if (sl.fields.count > 0) {
        s->fields = field_maps.build(std::span<const FieldEntry>(sl.fields.entries_begin(), sl.fields.count));
    }
    const ShapeLayout* raw = s.get();
    const uint64_t addr = reinterpret_cast<uint64_t>(raw);
    shapes_.push_back(std::move(s));
    intern_table_.insert(raw);
    owned_addrs_.insert(addr);
    return addr;
}

uint64_t ShapeArena::intern_leaf(uint64_t size, uint64_t align) {
    return intern_shape(ShapeLayout{size, align, FieldMapInline{}});
}

uint64_t ShapeArena::intern_struct(std::span<const FieldEntry> entries, uint64_t size, uint64_t align) {
    const FieldMapInline fm{
        entries.empty() ? 0ULL : reinterpret_cast<uint64_t>(entries.data()),
        static_cast<uint32_t>(entries.size()),
        0,
        0,
    };
    return intern_shape(ShapeLayout{size, align, fm});
}

uint64_t ShapeArena::intern_struct_auto(const std::vector<FieldSpec>& specs) {
    uint64_t max_align = 1;
    uint64_t offset = 0;
    std::vector<FieldEntry> entries;
    entries.reserve(specs.size());

    for (const auto& sp : specs) {
        const auto* sub = reinterpret_cast<const ShapeLayout*>(sp.sub_shape_addr);
        uint64_t f_align = std::max<uint64_t>(1, sub->align);
        max_align = std::max(max_align, f_align);
        offset = align_up(offset, f_align);
        entries.push_back(FieldEntry{
            sp.sym,
            static_cast<uint8_t>(SlotState::Live),
            {},
            PointerLayout{offset, sp.sub_shape_addr, sp.mutability}
        });
        offset += sub->size;
    }
    uint64_t total_size = align_up(offset, max_align);
    return intern_struct(entries, total_size, max_align);
}

void ShapeArena::bootstrap(SymbolPool& syms) {
    // Register builtin field symbol names in SymbolPool's cold-path reverse table.
    constexpr std::string_view kBuiltinNames[] = {
        "entries_ptr", "count", "bucket_mask", "buckets_ptr", "__field_map_tag",
        "size", "align", "fields", "__shape_tag",
        "__raw", "__sym_tag",
        "addr", "shape_ptr", "mutability", "__ptr_tag",
        "sym", "state", "ptr",
        "__proto_tag", "__proto_desc_tag", "__handle_tag",
    };
    for (std::string_view name : kBuiltinNames) {
        syms.intern(name);
    }

    unit_shape = register_static_shape(&lang_builtin_shape_unit);
    raw1_shape = register_static_shape(&lang_builtin_shape_raw1);
    raw2_shape = register_static_shape(&lang_builtin_shape_raw2);
    raw4_shape = register_static_shape(&lang_builtin_shape_raw4);
    raw8_shape = register_static_shape(&lang_builtin_shape_raw8);

    field_map_shape   = register_static_shape(&lang_builtin_shape_field_map);
    shape_meta        = register_static_shape(&lang_builtin_shape_meta);
    symbol_shape      = register_static_shape(&lang_builtin_shape_symbol);
    pointer_shape     = register_static_shape(&lang_builtin_shape_pointer);
    field_entry_shape = register_static_shape(&lang_builtin_shape_field_entry);
    prototype_shape   = register_static_shape(&lang_builtin_shape_prototype);
    proto_desc_shape  = register_static_shape(&lang_builtin_shape_proto_desc);
    handle_shape      = register_static_shape(&lang_builtin_shape_handle);
}

} // namespace reverSilly::Lang::Runtime
