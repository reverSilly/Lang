#include "Shape.h"
#include "../utility/SymbolHash.h"

#include <algorithm>
#include <functional>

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

static const FieldEntry kHandleEntries[2] = {
    make_static_fe("__raw", 0, &lang_builtin_shape_raw8),
    make_static_fe("__handle_tag", 8, &lang_builtin_shape_unit),
};
const reverSilly::Lang::Runtime::ShapeLayout lang_builtin_shape_handle{
    8, 8, FieldMapInline{reinterpret_cast<uint64_t>(kHandleEntries), 2, 0, 0},
};

} // extern "C"

namespace reverSilly::Lang::Runtime {

bool ShapeKey::operator==(const ShapeKey& o) const noexcept {
    if (size != o.size || align != o.align || entries.size() != o.entries.size()) {
        return false;
    }
    for (size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].sym != o.entries[i].sym ||
            entries[i].state != o.entries[i].state ||
            entries[i].offset() != o.entries[i].offset() ||
            entries[i].sub_shape_addr() != o.entries[i].sub_shape_addr() ||
            entries[i].mutability() != o.entries[i].mutability()) {
            return false;
        }
    }
    return true;
}

size_t ShapeKeyHash::operator()(const ShapeKey& k) const noexcept {
    size_t h = std::hash<uint64_t>{}(k.size) ^ (std::hash<uint64_t>{}(k.align) << 1);
    for (const auto& e : k.entries) {
        size_t eh = std::hash<SymbolId>{}(e.sym) ^
                    (std::hash<uint8_t>{}(e.state) << 1) ^
                    (std::hash<uint64_t>{}(e.offset()) << 2) ^
                    (std::hash<uint64_t>{}(e.sub_shape_addr()) << 3) ^
                    (std::hash<uint8_t>{}(e.mutability()) << 4);
        h ^= eh + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    }
    return h;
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
    ShapeKey key;
    key.size = layout->size;
    key.align = layout->align;
    if (layout->fields.count > 0) {
        const FieldEntry* arr = layout->fields.entries_begin();
        key.entries.assign(arr, arr + layout->fields.count);
    }
    auto [it, inserted] = intern_table_.emplace(std::move(key), addr);
    owned_addrs_.insert(addr);
    return it->second;
}

uint64_t ShapeArena::intern_leaf(uint64_t size, uint64_t align) {
    ShapeKey key{size, align, {}};
    auto it = intern_table_.find(key);
    if (it != intern_table_.end()) {
        return it->second;
    }
    auto s = std::make_unique<ShapeLayout>();
    s->size = size;
    s->align = align;
    s->fields = FieldMapArena::empty();
    uint64_t addr = reinterpret_cast<uint64_t>(s.get());
    shapes_.push_back(std::move(s));
    intern_table_.emplace(std::move(key), addr);
    owned_addrs_.insert(addr);
    return addr;
}

uint64_t ShapeArena::intern_struct(const std::vector<FieldEntry>& entries, uint64_t size, uint64_t align) {
    ShapeKey key{size, align, entries};
    auto it = intern_table_.find(key);
    if (it != intern_table_.end()) {
        return it->second;
    }
    auto s = std::make_unique<ShapeLayout>();
    s->size = size;
    s->align = align;
    s->fields = field_maps.build(entries);
    uint64_t addr = reinterpret_cast<uint64_t>(s.get());
    shapes_.push_back(std::move(s));
    intern_table_.emplace(std::move(key), addr);
    owned_addrs_.insert(addr);
    return addr;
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

PointerLayout ShapeArena::field_of(const PointerLayout& ptr, SymbolId sym) const noexcept {
    if (ptr.shape_ptr == 0) {
        return PointerLayout{};
    }
    const auto* s = reinterpret_cast<const ShapeLayout*>(ptr.shape_ptr);
    const FieldEntry* fe = s->fields.find(sym);
    if (!fe) {
        return PointerLayout{};
    }
    uint8_t eff_mut = (ptr.mutability && fe->mutability()) ? 1 : 0;
    return PointerLayout{ptr.addr + fe->offset(), fe->sub_shape_addr(), eff_mut};
}

void ShapeArena::bootstrap(SymbolPool& syms) {
    // Register builtin field symbol names in SymbolPool's cold-path reverse table.
    constexpr std::string_view kBuiltinNames[] = {
        "entries_ptr", "count", "bucket_mask", "buckets_ptr", "__field_map_tag",
        "size", "align", "fields", "__shape_tag",
        "__raw", "__sym_tag",
        "addr", "shape_ptr", "mutability", "__ptr_tag",
        "sym", "state", "ptr",
        "__proto_tag", "__handle_tag",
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
    handle_shape      = register_static_shape(&lang_builtin_shape_handle);
}

} // namespace reverSilly::Lang::Runtime
