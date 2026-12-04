#include "LlvmLowerer.h"

#if defined(LANG_HAS_LLVM)

#include "../utility/SymbolHash.h"

#include <llvm/TargetParser/Triple.h>

#include <cstdio>
#include <stdexcept>
#include <vector>

namespace reverSilly::Lang::Backend::Detail {

namespace {

constexpr uint32_t kEmptyBucket = 0xFFFFFFFFu;
constexpr uint32_t kLinearThreshold = 8;

uint32_t next_pow2(uint32_t n) noexcept {
    uint32_t p = 1;
    while (p < n) p <<= 1;
    return p;
}

uint32_t hash_sym_bucket(uint64_t sym) noexcept {
    return static_cast<uint32_t>(sym ^ (sym >> 32));
}

uint64_t mix_u64(uint64_t h, uint64_t x) noexcept {
    h ^= x;
    h *= 1099511628211ULL;
    return h;
}

uint64_t finalize_hash(uint64_t h) noexcept {
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33;
    return h == 0 ? 1ULL : h;
}

uint64_t hash_ast_shape(const Ast::AstShape& s) noexcept {
    uint64_t h = 14695981039346656037ULL;
    h = mix_u64(h, s.size);
    h = mix_u64(h, s.align);
    h = mix_u64(h, s.fields.size());
    for (const auto& f : s.fields) {
        h = mix_u64(h, f.name.empty() ? 0ULL : Utility::hash_symbol(f.name));
        h = mix_u64(h, f.offset);
        h = mix_u64(h, f.mutability);
        h = mix_u64(h, hash_ast_shape(f.shape));
    }
    return finalize_hash(h);
}

std::string hex16(uint64_t v) {
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(v));
    return std::string(buf, 16);
}

} // namespace

llvm::Value* HybridLowerer::emit_bytes_global(const uint8_t* data, size_t len, const char* prefix) {
    if (len == 0) {
        return llvm::ConstantPointerNull::get(ptr_ty_);
    }
    std::string key(reinterpret_cast<const char*>(data), len);
    if (auto it = bytes_global_cache_.find(key); it != bytes_global_cache_.end()) {
        return it->second;
    }
    llvm::ArrayRef<uint8_t> arr(data, len);
    auto* init = llvm::ConstantDataArray::get(ctx_, arr);
    auto* gv = new llvm::GlobalVariable(
        mod_, init->getType(), true, llvm::GlobalValue::PrivateLinkage, init, prefix);
    gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    bytes_global_cache_.emplace(std::move(key), gv);
    return gv;
}

llvm::Value* HybridLowerer::emit_cstr_global(std::string_view text, const char* prefix) {
    std::string key(text);
    if (auto it = cstr_global_cache_.find(key); it != cstr_global_cache_.end()) {
        return it->second;
    }
    auto* init = llvm::ConstantDataArray::getString(
        ctx_, llvm::StringRef(text.data(), text.size()), /*AddNull=*/true);
    auto* gv = new llvm::GlobalVariable(
        mod_, init->getType(), true, llvm::GlobalValue::PrivateLinkage, init, prefix);
    gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    cstr_global_cache_.emplace(std::move(key), gv);
    return gv;
}

uint64_t HybridLowerer::align_up(uint64_t off, uint64_t align) {
    const uint64_t a = (align == 0) ? 1 : align;
    return (off + a - 1) & ~(a - 1);
}

llvm::Constant* HybridLowerer::make_const_field_entry(
    uint64_t sym_id, uint64_t offset, llvm::GlobalVariable* sub_gv, uint8_t mutability) {
    auto* pad7 = llvm::ConstantAggregateZero::get(llvm::ArrayType::get(i8_ty_, 7));
    llvm::Constant* ptr_val = llvm::ConstantStruct::get(
        ptr_layout_ty_,
        {llvm::ConstantInt::get(i64_ty_, offset),
         llvm::ConstantExpr::getPtrToInt(sub_gv, i64_ty_),
         llvm::ConstantInt::get(i8_ty_, mutability),
         pad7});
    return llvm::ConstantStruct::get(
        field_entry_ty_,
        {llvm::ConstantInt::get(i64_ty_, sym_id),
         llvm::ConstantInt::get(i8_ty_, 1), // SlotState::Live
         pad7,
         ptr_val});
}

llvm::GlobalVariable* HybridLowerer::get_builtin_shape_gv(BuiltinShapeKind kind) {
    const size_t idx = static_cast<size_t>(kind);
    if (builtin_shape_gvs_[idx]) {
        return builtin_shape_gvs_[idx];
    }

    auto emit_builtin = [&](const char* sym_name, uint64_t size, uint64_t align,
                            std::initializer_list<std::tuple<std::string_view, uint64_t, BuiltinShapeKind>> fields)
        -> llvm::GlobalVariable* {
        llvm::Constant* entries_ptr_i64 = llvm::ConstantInt::get(i64_ty_, 0);
        const uint32_t count = static_cast<uint32_t>(fields.size());
        if (count > 0) {
            std::vector<llvm::Constant*> entries;
            entries.reserve(count);
            for (const auto& [fname, foff, sub_kind] : fields) {
                entries.push_back(make_const_field_entry(
                    Utility::hash_symbol(fname), foff, get_builtin_shape_gv(sub_kind), 0));
            }
            auto* arr_ty = llvm::ArrayType::get(field_entry_ty_, count);
            auto* arr_init = llvm::ConstantArray::get(arr_ty, entries);
            auto* entries_gv = new llvm::GlobalVariable(
                mod_, arr_ty, /*isConstant=*/true, llvm::GlobalValue::PrivateLinkage,
                arr_init, std::string(".") + sym_name + ".entries");
            entries_gv->setAlignment(llvm::Align(8));
            entries_gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
            entries_ptr_i64 = llvm::ConstantExpr::getPtrToInt(entries_gv, i64_ty_);
        }
        llvm::Constant* fm_init = llvm::ConstantStruct::get(
            field_map_ty_,
            {entries_ptr_i64,
             llvm::ConstantInt::get(i32_ty_, count),
             llvm::ConstantInt::get(i32_ty_, 0),
             llvm::ConstantInt::get(i64_ty_, 0)});
        llvm::Constant* sh_init = llvm::ConstantStruct::get(
            shape_layout_ty_,
            {llvm::ConstantInt::get(i64_ty_, size),
             llvm::ConstantInt::get(i64_ty_, align),
             fm_init});
        // available_externally constant: visible to LLVM -O2 for constant folding, resolved to liblang_runtime at link time.
        auto* gv = new llvm::GlobalVariable(
            mod_, shape_layout_ty_, /*isConstant=*/true,
            llvm::GlobalValue::AvailableExternallyLinkage, sh_init, sym_name);
        gv->setAlignment(llvm::Align(8));
        builtin_shape_gvs_[idx] = gv;
        return gv;
    };

    switch (kind) {
        case BuiltinShapeKind::Unit:
            return emit_builtin("lang_builtin_shape_unit", 0, 1, {});
        case BuiltinShapeKind::Raw1:
            return emit_builtin("lang_builtin_shape_raw1", 1, 1, {});
        case BuiltinShapeKind::Raw2:
            return emit_builtin("lang_builtin_shape_raw2", 2, 2, {});
        case BuiltinShapeKind::Raw4:
            return emit_builtin("lang_builtin_shape_raw4", 4, 4, {});
        case BuiltinShapeKind::Raw8:
            return emit_builtin("lang_builtin_shape_raw8", 8, 8, {});
        case BuiltinShapeKind::FieldMap:
            return emit_builtin("lang_builtin_shape_field_map", 24, 8, {
                {"entries_ptr", 0, BuiltinShapeKind::Raw8},
                {"count", 8, BuiltinShapeKind::Raw4},
                {"bucket_mask", 12, BuiltinShapeKind::Raw4},
                {"buckets_ptr", 16, BuiltinShapeKind::Raw8},
                {"__field_map_tag", 24, BuiltinShapeKind::Unit},
            });
        case BuiltinShapeKind::Meta:
            return emit_builtin("lang_builtin_shape_meta", 40, 8, {
                {"size", 0, BuiltinShapeKind::Raw8},
                {"align", 8, BuiltinShapeKind::Raw8},
                {"fields", 16, BuiltinShapeKind::FieldMap},
                {"__shape_tag", 40, BuiltinShapeKind::Unit},
            });
        case BuiltinShapeKind::Symbol:
            return emit_builtin("lang_builtin_shape_symbol", 8, 8, {
                {"__raw", 0, BuiltinShapeKind::Raw8},
                {"__sym_tag", 8, BuiltinShapeKind::Unit},
            });
        case BuiltinShapeKind::Pointer:
            return emit_builtin("lang_builtin_shape_pointer", 24, 8, {
                {"addr", 0, BuiltinShapeKind::Raw8},
                {"shape_ptr", 8, BuiltinShapeKind::Raw8},
                {"mutability", 16, BuiltinShapeKind::Raw1},
                {"__ptr_tag", 17, BuiltinShapeKind::Unit},
            });
        case BuiltinShapeKind::FieldEntry:
            return emit_builtin("lang_builtin_shape_field_entry", 40, 8, {
                {"sym", 0, BuiltinShapeKind::Symbol},
                {"state", 8, BuiltinShapeKind::Raw1},
                {"ptr", 16, BuiltinShapeKind::Pointer},
            });
        case BuiltinShapeKind::Prototype:
            return emit_builtin("lang_builtin_shape_prototype", 8, 8, {
                {"__raw", 0, BuiltinShapeKind::Raw8},
                {"__proto_tag", 8, BuiltinShapeKind::Unit},
            });
        case BuiltinShapeKind::Handle:
            return emit_builtin("lang_builtin_shape_handle", 8, 8, {
                {"__raw", 0, BuiltinShapeKind::Raw8},
                {"__handle_tag", 8, BuiltinShapeKind::Unit},
            });
    }
    throw std::runtime_error("LlvmBackend: invalid BuiltinShapeKind");
}

llvm::Constant* HybridLowerer::emit_builtin_shape_addr_const(BuiltinShapeKind kind) {
    return llvm::ConstantExpr::getPtrToInt(get_builtin_shape_gv(kind), i64_ty_);
}

std::optional<HybridLowerer::BuiltinShapeKind> HybridLowerer::match_builtin_shape(const Ast::AstShape& s) const {
    if (s.fields.empty()) {
        if (s.size == 0 && s.align == 1) return BuiltinShapeKind::Unit;
        if (s.size == 1 && s.align == 1) return BuiltinShapeKind::Raw1;
        if (s.size == 2 && s.align == 2) return BuiltinShapeKind::Raw2;
        if (s.size == 4 && s.align == 4) return BuiltinShapeKind::Raw4;
        if (s.size == 8 && s.align == 8) return BuiltinShapeKind::Raw8;
        return std::nullopt;
    }
    auto field_is = [&](size_t i, std::string_view name, uint64_t off, BuiltinShapeKind sub) -> bool {
        const auto& f = s.fields[i];
        return f.name == name && f.offset == off && f.mutability == 0 && match_builtin_shape(f.shape) == sub;
    };
    if (s.size == 8 && s.align == 8 && s.fields.size() == 2 &&
        field_is(0, "__raw", 0, BuiltinShapeKind::Raw8)) {
        if (field_is(1, "__sym_tag", 8, BuiltinShapeKind::Unit)) return BuiltinShapeKind::Symbol;
        if (field_is(1, "__proto_tag", 8, BuiltinShapeKind::Unit)) return BuiltinShapeKind::Prototype;
        if (field_is(1, "__handle_tag", 8, BuiltinShapeKind::Unit)) return BuiltinShapeKind::Handle;
    }
    if (s.size == 24 && s.align == 8 && s.fields.size() == 4 &&
        field_is(0, "addr", 0, BuiltinShapeKind::Raw8) &&
        field_is(1, "shape_ptr", 8, BuiltinShapeKind::Raw8) &&
        field_is(2, "mutability", 16, BuiltinShapeKind::Raw1) &&
        field_is(3, "__ptr_tag", 17, BuiltinShapeKind::Unit)) {
        return BuiltinShapeKind::Pointer;
    }
    if (s.size == 24 && s.align == 8 && s.fields.size() == 5 &&
        field_is(0, "entries_ptr", 0, BuiltinShapeKind::Raw8) &&
        field_is(1, "count", 8, BuiltinShapeKind::Raw4) &&
        field_is(2, "bucket_mask", 12, BuiltinShapeKind::Raw4) &&
        field_is(3, "buckets_ptr", 16, BuiltinShapeKind::Raw8) &&
        field_is(4, "__field_map_tag", 24, BuiltinShapeKind::Unit)) {
        return BuiltinShapeKind::FieldMap;
    }
    if (s.size == 40 && s.align == 8 && s.fields.size() == 4 &&
        field_is(0, "size", 0, BuiltinShapeKind::Raw8) &&
        field_is(1, "align", 8, BuiltinShapeKind::Raw8) &&
        field_is(2, "fields", 16, BuiltinShapeKind::FieldMap) &&
        field_is(3, "__shape_tag", 40, BuiltinShapeKind::Unit)) {
        return BuiltinShapeKind::Meta;
    }
    if (s.size == 40 && s.align == 8 && s.fields.size() == 3 &&
        field_is(0, "sym", 0, BuiltinShapeKind::Symbol) &&
        field_is(1, "state", 8, BuiltinShapeKind::Raw1) &&
        field_is(2, "ptr", 16, BuiltinShapeKind::Pointer)) {
        return BuiltinShapeKind::FieldEntry;
    }
    return std::nullopt;
}

llvm::GlobalVariable* HybridLowerer::emit_static_shape_gv(const Ast::AstShape& s) {
    if (auto builtin = match_builtin_shape(s)) {
        return get_builtin_shape_gv(*builtin);
    }

    const uint64_t h = hash_ast_shape(s);
    const std::string shape_name = ".lang.shape." + hex16(h);
    if (auto it = static_shape_gv_cache_.find(shape_name); it != static_shape_gv_cache_.end()) {
        return it->second;
    }

    // Emit child shapes first so topological registration order holds.
    const uint32_t n = static_cast<uint32_t>(s.fields.size());
    std::vector<llvm::GlobalVariable*> sub_gvs;
    sub_gvs.reserve(n);
    for (const auto& f : s.fields) {
        sub_gvs.push_back(emit_static_shape_gv(f.shape));
        if (!f.name.empty()) {
            static_sym_names_to_register_.insert(f.name);
        }
    }

    const bool use_comdat = !llvm::Triple(mod_.getTargetTriple()).isOSBinFormatMachO();
    llvm::Comdat* cd = nullptr;
    if (use_comdat) {
        cd = mod_.getOrInsertComdat(shape_name);
        cd->setSelectionKind(llvm::Comdat::Any);
    }

    llvm::Constant* entries_ptr_i64 = llvm::ConstantInt::get(i64_ty_, 0);
    uint32_t bucket_mask = 0;
    llvm::Constant* buckets_ptr_i64 = llvm::ConstantInt::get(i64_ty_, 0);

    if (n > 0) {
        std::vector<llvm::Constant*> entries;
        entries.reserve(n);
        for (uint32_t i = 0; i < n; ++i) {
            const auto& f = s.fields[i];
            entries.push_back(make_const_field_entry(
                f.name.empty() ? 0ULL : Utility::hash_symbol(f.name), f.offset, sub_gvs[i], f.mutability));
        }
        auto* arr_ty = llvm::ArrayType::get(field_entry_ty_, n);
        auto* arr_init = llvm::ConstantArray::get(arr_ty, entries);
        auto* entries_gv = new llvm::GlobalVariable(
            mod_, arr_ty, /*isConstant=*/true, llvm::GlobalValue::LinkOnceODRLinkage,
            arr_init, shape_name + ".entries");
        entries_gv->setAlignment(llvm::Align(8));
        entries_gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
        if (cd) entries_gv->setComdat(cd);
        entries_ptr_i64 = llvm::ConstantExpr::getPtrToInt(entries_gv, i64_ty_);

        if (n > kLinearThreshold) {
            const uint32_t cap = next_pow2(n * 2);
            bucket_mask = cap - 1;
            std::vector<uint32_t> buckets(cap, kEmptyBucket);
            for (uint32_t i = 0; i < n; ++i) {
                if (s.fields[i].name.empty()) continue;
                const uint64_t sym = Utility::hash_symbol(s.fields[i].name);
                uint32_t slot = hash_sym_bucket(sym) & bucket_mask;
                while (buckets[slot] != kEmptyBucket) {
                    slot = (slot + 1) & bucket_mask;
                }
                buckets[slot] = i;
            }
            auto* b_init = llvm::ConstantDataArray::get(ctx_, llvm::ArrayRef<uint32_t>(buckets));
            auto* buckets_gv = new llvm::GlobalVariable(
                mod_, b_init->getType(), /*isConstant=*/true, llvm::GlobalValue::LinkOnceODRLinkage,
                b_init, shape_name + ".buckets");
            buckets_gv->setAlignment(llvm::Align(4));
            buckets_gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
            if (cd) buckets_gv->setComdat(cd);
            buckets_ptr_i64 = llvm::ConstantExpr::getPtrToInt(buckets_gv, i64_ty_);
        }
    }

    llvm::Constant* fm_init = llvm::ConstantStruct::get(
        field_map_ty_,
        {entries_ptr_i64,
         llvm::ConstantInt::get(i32_ty_, n),
         llvm::ConstantInt::get(i32_ty_, bucket_mask),
         buckets_ptr_i64});
    llvm::Constant* sh_init = llvm::ConstantStruct::get(
        shape_layout_ty_,
        {llvm::ConstantInt::get(i64_ty_, s.size),
         llvm::ConstantInt::get(i64_ty_, s.align),
         fm_init});

    auto* shape_gv = new llvm::GlobalVariable(
        mod_, shape_layout_ty_, /*isConstant=*/true, llvm::GlobalValue::LinkOnceODRLinkage,
        sh_init, shape_name);
    shape_gv->setAlignment(llvm::Align(8));
    shape_gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    if (cd) shape_gv->setComdat(cd);

    static_shape_gv_cache_.emplace(shape_name, shape_gv);
    static_shapes_to_register_.push_back(shape_gv);
    return shape_gv;
}

llvm::Constant* HybridLowerer::emit_static_shape_addr(const Ast::AstShape& s) {
    return llvm::ConstantExpr::getPtrToInt(emit_static_shape_gv(s), i64_ty_);
}

Ast::AstShape HybridLowerer::shape_of_ast_value(const Ast::AstValue& av) const {
    return std::visit(
        Utility::Overloaded{
            [&](const Ast::RawBytes& v) -> Ast::AstShape {
                return Ast::AstShape{v.bytes.size(), v.align, {}};
            },
            [&](const Ast::SymbolVal&) -> Ast::AstShape {
                return *analysis_.shape_layout(Analysis::SH_SYMBOL);
            },
            [&](const Ast::ShapeVal&) -> Ast::AstShape {
                return *analysis_.shape_layout(Analysis::SH_POINTER);
            },
            [&](const Ast::AstProtoVal&) -> Ast::AstShape {
                return *analysis_.shape_layout(Analysis::SH_PROTOTYPE);
            },
            [&](const Ast::IntrinsicVal&) -> Ast::AstShape {
                return *analysis_.shape_layout(Analysis::SH_PROTOTYPE);
            },
            [&](const Ast::FfiExternVal&) -> Ast::AstShape {
                return *analysis_.shape_layout(Analysis::SH_PROTOTYPE);
            },
            [&](const Ast::FfiBindPtrVal&) -> Ast::AstShape {
                return *analysis_.shape_layout(Analysis::SH_PROTOTYPE);
            },
            [&](const Ast::StructVal& v) -> Ast::AstShape {
                Ast::AstShape sh;
                sh.size = v.size;
                sh.align = v.align;
                sh.fields.reserve(v.fields.size());
                for (const auto& f : v.fields) {
                    sh.fields.push_back(Ast::AstField{
                        f.name, f.offset, shape_of_ast_value(f.value), f.mutability});
                }
                return sh;
            },
        },
        av.data);
}

uint32_t HybridLowerer::register_const_entry(
    int32_t value_id,
    uint64_t size,
    uint64_t align,
    bool is_rodata,
    llvm::Value* rodata_ptr,
    llvm::Constant* shape_const,
    ConstSpec spec) {
    const uint32_t cid = static_cast<uint32_t>(const_entries_.size());
    const uint64_t eff_align = (align == 0) ? 1 : align;
    uint64_t data_off = 0;
    if (!is_rodata && size > 0) {
        const_data_size_ = align_up(const_data_size_, eff_align);
        data_off = const_data_size_;
        const_data_size_ += size;
        if (eff_align > const_data_max_align_) {
            const_data_max_align_ = eff_align;
        }
    }
    const_entries_.push_back(
        ConstEntry{cid, size, eff_align, data_off, is_rodata, rodata_ptr, shape_const, std::move(spec)});
    if (value_id > 0) {
        const_id_by_value_id_.emplace(value_id, cid);
    }
    return cid;
}

llvm::Value* HybridLowerer::emit_load_const(uint32_t cid) {
    const ConstEntry& e = const_entries_[cid];
    if (e.size == 0) {
        return make_lang_val(e.shape_const, llvm::ConstantPointerNull::get(ptr_ty_));
    }
    llvm::Value* src_ptr = e.is_rodata
        ? e.rodata_ptr
        : builder_.CreateInBoundsGEP(i8_ty_, const_data_gv_, llvm::ConstantInt::get(i64_ty_, e.data_off));
    return make_lang_val(e.shape_const, src_ptr);
}

uint32_t HybridLowerer::intern_const_sym(std::string_view text) {
    std::string key(text);
    if (auto it = synth_sym_const_id_.find(key); it != synth_sym_const_id_.end()) {
        return it->second;
    }
    Ast::AstValue sv(Ast::SymbolVal{key});
    uint32_t cid = intern_const_value(sv);
    synth_sym_const_id_.emplace(std::move(key), cid);
    return cid;
}

llvm::Value* HybridLowerer::emit_make_sym(std::string_view text) {
    return emit_load_const(intern_const_sym(text));
}

uint32_t HybridLowerer::intern_const_value(const Ast::AstValue& av) {
    const int32_t sid = analysis_.index ? analysis_.index->value_id(av).value_or(0) : 0;
    if (sid > 0) {
        if (auto it = const_id_by_value_id_.find(sid); it != const_id_by_value_id_.end()) {
            return it->second;
        }
    }
    return std::visit(
        Utility::Overloaded{
            [&](const Ast::RawBytes& v) -> uint32_t {
                const size_t n = v.bytes.size();
                llvm::Value* ro_ptr = (n > 0) ? emit_bytes_global(v.bytes.data(), n, ".raw") : nullptr;
                llvm::Constant* sh = emit_static_shape_addr(Ast::AstShape{n, v.align, {}});
                return register_const_entry(sid, n, v.align, true, ro_ptr, sh, ConstRodataSpec{});
            },
            [&](const Ast::SymbolVal& v) -> uint32_t {
                static_sym_names_to_register_.insert(v.name);
                const uint64_t sym_id = Utility::hash_symbol(v.name);
                auto* gv = new llvm::GlobalVariable(
                    mod_, i64_ty_, /*isConstant=*/true, llvm::GlobalValue::PrivateLinkage,
                    llvm::ConstantInt::get(i64_ty_, sym_id), ".sym_val");
                gv->setAlignment(llvm::Align(8));
                gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
                return register_const_entry(
                    sid, 8, 8, true, gv, emit_builtin_shape_addr_const(BuiltinShapeKind::Symbol),
                    ConstRodataSpec{});
            },
            [&](const Ast::ShapeVal& v) -> uint32_t {
                llvm::Constant* target_sh = emit_static_shape_addr(v.shape);
                auto* pad7 = llvm::ConstantAggregateZero::get(llvm::ArrayType::get(i8_ty_, 7));
                llvm::Constant* init = llvm::ConstantStruct::get(
                    ptr_layout_ty_,
                    {target_sh,
                     emit_builtin_shape_addr_const(BuiltinShapeKind::Meta),
                     llvm::ConstantInt::get(i8_ty_, 0),
                     pad7});
                auto* gv = new llvm::GlobalVariable(
                    mod_, ptr_layout_ty_, /*isConstant=*/true, llvm::GlobalValue::PrivateLinkage,
                    init, ".shape_val");
                gv->setAlignment(llvm::Align(8));
                gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
                return register_const_entry(
                    sid, 24, 8, true, gv, emit_builtin_shape_addr_const(BuiltinShapeKind::Pointer),
                    ConstRodataSpec{});
            },
            [&](const Ast::AstProtoVal& v) -> uint32_t {
                llvm::Function* pfn = get_or_emit_ast_proto_fn(v.ast);
                return register_const_entry(
                    sid, 8, 8, false, nullptr, emit_builtin_shape_addr_const(BuiltinShapeKind::Prototype),
                    ConstProtoSpec{pfn});
            },
            [&](const Ast::IntrinsicVal& v) -> uint32_t {
                llvm::Constant* proto_sh = emit_builtin_shape_addr_const(BuiltinShapeKind::Prototype);
                llvm::Function* ifn = get_or_emit_intrinsic_fn(v);
                return register_const_entry(sid, 8, 8, false, nullptr, proto_sh, ConstProtoSpec{ifn});
            },
            [&](const Ast::FfiExternVal& v) -> uint32_t {
                return register_const_entry(
                    sid, 8, 8, false, nullptr, emit_builtin_shape_addr_const(BuiltinShapeKind::Prototype),
                    ConstFfiExternSpec{
                        v.lib_name, v.symbol_name, v.cc,
                        emit_static_shape_addr(v.args), emit_static_shape_addr(v.ret)});
            },
            [&](const Ast::FfiBindPtrVal& v) -> uint32_t {
                return register_const_entry(
                    sid, 8, 8, false, nullptr, emit_builtin_shape_addr_const(BuiltinShapeKind::Prototype),
                    ConstFfiBindPtrSpec{
                        v.fn_slot, v.cc,
                        emit_static_shape_addr(v.args), emit_static_shape_addr(v.ret)});
            },
            [&](const Ast::StructVal& v) -> uint32_t {
                // Intern all child fields first so topological order (child_id < parent_id) holds.
                ConstStructSpec spec;
                spec.size = v.size;
                spec.align = v.align;
                spec.fields.reserve(v.fields.size());
                for (const auto& f : v.fields) {
                    uint32_t cid = intern_const_value(f.value);
                    spec.fields.push_back(ConstStructFieldRef{f.offset, cid});
                }
                llvm::Constant* sh = emit_static_shape_addr(shape_of_ast_value(av));
                return register_const_entry(sid, v.size, v.align, false, nullptr, sh, std::move(spec));
            },
        },
        av.data);
}

llvm::GlobalVariable* HybridLowerer::emit_sf_shape_gv(int32_t frame_id) {
    const StaticFrameLayout& layout = get_or_create_static_frame_layout(frame_id);
    Ast::AstShape sh;
    sh.size = layout.body_size;
    sh.align = layout.max_align;
    sh.fields.reserve(layout.slots.size());
    for (const auto& sl : layout.slots) {
        const Ast::AstShape* fsh = analysis_.shape_layout(sl.shape_id);
        sh.fields.push_back(Ast::AstField{
            sl.name, sl.offset, fsh ? *fsh : Ast::AstShape{}, sl.mutability});
    }
    return emit_static_shape_gv(sh);
}

llvm::Value* HybridLowerer::emit_sf_shape_addr(int32_t frame_id) {
    return llvm::ConstantExpr::getPtrToInt(emit_sf_shape_gv(frame_id), i64_ty_);
}

llvm::Value* HybridLowerer::emit_u64_array_global(llvm::ArrayRef<uint64_t> vals, const char* prefix) {
    if (vals.empty()) {
        return llvm::ConstantPointerNull::get(ptr_ty_);
    }
    auto* init = llvm::ConstantDataArray::get(ctx_, vals);
    auto* gv = new llvm::GlobalVariable(
        mod_, init->getType(), /*isConstant=*/true, llvm::GlobalValue::PrivateLinkage, init, prefix);
    gv->setAlignment(llvm::Align(8));
    gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    return gv;
}

void HybridLowerer::finalize_const_table_and_emit_init() {
    const uint64_t data_len = const_data_size_ > 0 ? const_data_size_ : 1;
    auto* data_arr_ty = llvm::ArrayType::get(i8_ty_, data_len);
    auto* final_data = new llvm::GlobalVariable(
        mod_, data_arr_ty, false, llvm::GlobalValue::InternalLinkage,
        llvm::Constant::getNullValue(data_arr_ty), ".lang_const_data");
    final_data->setAlignment(llvm::Align(const_data_max_align_));
    const_data_gv_->replaceAllUsesWith(final_data);
    const_data_gv_->eraseFromParent();
    const_data_gv_ = final_data;

    FnScopeGuard guard(*this, const_init_fn_, false);

    // 1. Register all module-emitted .rodata static ShapeLayouts with ShapeArena (non-owning).
    if (!static_shapes_to_register_.empty()) {
        auto reg_fn = rt_fn("lang_rt_register_static_shape", void_ty_, {ptr_ty_, ptr_ty_});
        for (llvm::GlobalVariable* gv : static_shapes_to_register_) {
            builder_.CreateCall(reg_fn, {rt_ctx_arg(), gv});
        }
    }

    // 2. Register static symbol strings into SymbolPool's cold-path reverse table.
    if (!static_sym_names_to_register_.empty()) {
        auto sym_fn = rt_fn("lang_rt_intern_sym", i64_ty_, {ptr_ty_, ptr_ty_, i64_ty_});
        for (const std::string& name : static_sym_names_to_register_) {
            llvm::Value* str_ptr = emit_bytes_global(
                reinterpret_cast<const uint8_t*>(name.data()), name.size(), ".sym");
            builder_.CreateCall(sym_fn, {rt_ctx_arg(), str_ptr, llvm::ConstantInt::get(i64_ty_, name.size())});
        }
    }

    auto data_slot_ptr = [&](uint64_t off) -> llvm::Value* {
        return builder_.CreateInBoundsGEP(
            i8_ty_, const_data_gv_, llvm::ConstantInt::get(i64_ty_, off));
    };

    // 3. Populate runtime-only constant values (Prototypes, FFI bindings, and Structs containing them).
    for (const ConstEntry& e : const_entries_) {
        std::visit(
            Utility::Overloaded{
                [&](const ConstRodataSpec&) {},
                [&](const ConstProtoSpec& sp) {
                    llvm::Value* name_ptr = emit_cstr_global(
                        std::string_view(sp.fn->getName().data(), sp.fn->getName().size()), ".pname");
                    llvm::Value* paddr = builder_.CreateCall(
                        rt_fn("lang_rt_register_aot_proto", i64_ty_, {ptr_ty_, ptr_ty_, ptr_ty_}),
                        {rt_ctx_arg(), name_ptr, sp.fn});
                    builder_.CreateStore(paddr, data_slot_ptr(e.data_off));
                },
                [&](const ConstFfiExternSpec& sp) {
                    llvm::Value* lib_ptr = emit_bytes_global(
                        reinterpret_cast<const uint8_t*>(sp.lib.data()), sp.lib.size(), ".flib");
                    llvm::Value* sym_ptr = emit_bytes_global(
                        reinterpret_cast<const uint8_t*>(sp.sym.data()), sp.sym.size(), ".fsym");
                    llvm::Value* cc_ptr = emit_bytes_global(
                        reinterpret_cast<const uint8_t*>(sp.cc.data()), sp.cc.size(), ".fcc");
                    llvm::Value* paddr = builder_.CreateCall(
                        rt_fn(
                            "lang_rt_make_ffi_extern",
                            i64_ty_,
                            {ptr_ty_, ptr_ty_, i64_ty_, ptr_ty_, i64_ty_, i64_ty_, i64_ty_, ptr_ty_, i64_ty_}),
                        {rt_ctx_arg(),
                         lib_ptr, llvm::ConstantInt::get(i64_ty_, sp.lib.size()),
                         sym_ptr, llvm::ConstantInt::get(i64_ty_, sp.sym.size()),
                         sp.args_sh, sp.ret_sh,
                         cc_ptr, llvm::ConstantInt::get(i64_ty_, sp.cc.size())});
                    builder_.CreateStore(paddr, data_slot_ptr(e.data_off));
                },
                [&](const ConstFfiBindPtrSpec& sp) {
                    llvm::Value* slot_ptr = emit_bytes_global(
                        reinterpret_cast<const uint8_t*>(sp.fn_slot.data()), sp.fn_slot.size(), ".fslot");
                    llvm::Value* cc_ptr = emit_bytes_global(
                        reinterpret_cast<const uint8_t*>(sp.cc.data()), sp.cc.size(), ".fcc");
                    llvm::Value* paddr = builder_.CreateCall(
                        rt_fn(
                            "lang_rt_make_ffi_bind_ptr",
                            i64_ty_,
                            {ptr_ty_, ptr_ty_, i64_ty_, i64_ty_, i64_ty_, ptr_ty_, i64_ty_}),
                        {rt_ctx_arg(),
                         slot_ptr, llvm::ConstantInt::get(i64_ty_, sp.fn_slot.size()),
                         sp.args_sh, sp.ret_sh,
                         cc_ptr, llvm::ConstantInt::get(i64_ty_, sp.cc.size())});
                    builder_.CreateStore(paddr, data_slot_ptr(e.data_off));
                },
                [&](const ConstStructSpec& sp) {
                    if (sp.size > 0) {
                        builder_.CreateMemSet(
                            data_slot_ptr(e.data_off),
                            llvm::ConstantInt::get(i8_ty_, 0),
                            llvm::ConstantInt::get(i64_ty_, sp.size),
                            llvm::MaybeAlign(static_cast<unsigned>(sp.align ? sp.align : 1)));
                    }
                    for (const auto& f : sp.fields) {
                        const ConstEntry& child = const_entries_[f.child_id];
                        if (child.size > 0) {
                            llvm::Value* dst_ptr = data_slot_ptr(e.data_off + f.offset);
                            llvm::Value* src_ptr = child.is_rodata
                                ? child.rodata_ptr
                                : data_slot_ptr(child.data_off);
                            builder_.CreateMemCpy(
                                dst_ptr, llvm::MaybeAlign(1), src_ptr, llvm::MaybeAlign(1),
                                llvm::ConstantInt::get(i64_ty_, child.size));
                        }
                    }
                },
            },
            e.spec);
    }

    builder_.CreateRetVoid();
}

} // namespace reverSilly::Lang::Backend::Detail

#endif // defined(LANG_HAS_LLVM)
