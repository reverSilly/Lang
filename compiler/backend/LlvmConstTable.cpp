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

llvm::GlobalVariable* HybridLowerer::create_rodata_global(
    llvm::Constant* init, const llvm::Twine& name, uint64_t align,
    llvm::GlobalValue::LinkageTypes linkage, llvm::Comdat* cd) {
    auto* gv = new llvm::GlobalVariable(mod_, init->getType(), /*isConstant=*/true, linkage, init, name);
    if (align > 0) gv->setAlignment(llvm::Align(align));
    if (linkage != llvm::GlobalValue::AvailableExternallyLinkage) {
        gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    }
    if (cd) gv->setComdat(cd);
    return gv;
}

llvm::Value* HybridLowerer::emit_bytes_global(const uint8_t* data, size_t len, const char* prefix) {
    if (len == 0) {
        return llvm::ConstantPointerNull::get(ptr_ty_);
    }
    std::string key(reinterpret_cast<const char*>(data), len);
    if (auto it = bytes_global_cache_.find(key); it != bytes_global_cache_.end()) {
        return it->second;
    }
    auto* init = llvm::ConstantDataArray::get(ctx_, llvm::ArrayRef<uint8_t>(data, len));
    auto* gv = create_rodata_global(init, prefix);
    bytes_global_cache_.emplace(std::move(key), gv);
    return gv;
}

llvm::Value* HybridLowerer::emit_bytes_global(std::string_view text, const char* prefix) {
    return emit_bytes_global(reinterpret_cast<const uint8_t*>(text.data()), text.size(), prefix);
}

llvm::Value* HybridLowerer::emit_cstr_global(std::string_view text, const char* prefix) {
    std::string key(text);
    if (auto it = cstr_global_cache_.find(key); it != cstr_global_cache_.end()) {
        return it->second;
    }
    auto* init = llvm::ConstantDataArray::getString(
        ctx_, llvm::StringRef(text.data(), text.size()), /*AddNull=*/true);
    auto* gv = create_rodata_global(init, prefix);
    cstr_global_cache_.emplace(std::move(key), gv);
    return gv;
}

uint64_t HybridLowerer::align_up(uint64_t off, uint64_t align) {
    const uint64_t a = (align == 0) ? 1 : align;
    return (off + a - 1) & ~(a - 1);
}

llvm::Constant* HybridLowerer::make_const_ptr_layout(
    llvm::Constant* addr_i64, llvm::Constant* shape_i64, uint8_t mutability) {
    auto* pad7 = llvm::ConstantAggregateZero::get(llvm::ArrayType::get(i8_ty_, 7));
    return llvm::ConstantStruct::get(
        ptr_layout_ty_, {addr_i64, shape_i64, llvm::ConstantInt::get(i8_ty_, mutability), pad7});
}

llvm::Constant* HybridLowerer::make_const_field_entry(
    uint64_t sym_id, uint64_t offset, llvm::GlobalVariable* sub_gv, uint8_t mutability) {
    auto* pad7 = llvm::ConstantAggregateZero::get(llvm::ArrayType::get(i8_ty_, 7));
    llvm::Constant* ptr_val = make_const_ptr_layout(
        llvm::ConstantInt::get(i64_ty_, offset),
        llvm::ConstantExpr::getPtrToInt(sub_gv, i64_ty_),
        mutability);
    return llvm::ConstantStruct::get(
        field_entry_ty_,
        {llvm::ConstantInt::get(i64_ty_, sym_id),
         llvm::ConstantInt::get(i8_ty_, 1), // SlotState::Live
         pad7,
         ptr_val});
}

namespace {
struct BuiltinFieldDesc {
    std::string_view name;
    uint64_t offset;
    uint8_t sub_kind; // cast to HybridLowerer::BuiltinShapeKind
};
struct BuiltinShapeDesc {
    const char* sym_name;
    uint64_t size;
    uint64_t align;
    uint8_t field_count;
    BuiltinFieldDesc fields[5];
};
// Indexed by static_cast<size_t>(HybridLowerer::BuiltinShapeKind): Unit=0..Handle=11.
constexpr BuiltinShapeDesc kBuiltinShapeDescs[12] = {
    {"lang_builtin_shape_unit",        0, 1, 0, {}},
    {"lang_builtin_shape_raw1",        1, 1, 0, {}},
    {"lang_builtin_shape_raw2",        2, 2, 0, {}},
    {"lang_builtin_shape_raw4",        4, 4, 0, {}},
    {"lang_builtin_shape_raw8",        8, 8, 0, {}},
    {"lang_builtin_shape_field_map",  24, 8, 5, {
        {"entries_ptr", 0, 4}, {"count", 8, 3}, {"bucket_mask", 12, 3},
        {"buckets_ptr", 16, 4}, {"__field_map_tag", 24, 0}}},
    {"lang_builtin_shape_meta",       40, 8, 4, {
        {"size", 0, 4}, {"align", 8, 4}, {"fields", 16, 5}, {"__shape_tag", 40, 0}}},
    {"lang_builtin_shape_symbol",      8, 8, 2, {{"__raw", 0, 4}, {"__sym_tag", 8, 0}}},
    {"lang_builtin_shape_pointer",    24, 8, 4, {
        {"addr", 0, 4}, {"shape_ptr", 8, 4}, {"mutability", 16, 1}, {"__ptr_tag", 17, 0}}},
    {"lang_builtin_shape_field_entry", 40, 8, 3, {{"sym", 0, 7}, {"state", 8, 1}, {"ptr", 16, 8}}},
    {"lang_builtin_shape_prototype",   8, 8, 2, {{"__raw", 0, 4}, {"__proto_tag", 8, 0}}},
    {"lang_builtin_shape_handle",      8, 8, 2, {{"__raw", 0, 4}, {"__handle_tag", 8, 0}}},
};
} // namespace

llvm::GlobalVariable* HybridLowerer::get_builtin_shape_gv(BuiltinShapeKind kind) {
    const size_t idx = static_cast<size_t>(kind);
    if (idx >= builtin_shape_gvs_.size()) {
        throw std::runtime_error("LlvmBackend: invalid BuiltinShapeKind");
    }
    if (builtin_shape_gvs_[idx]) {
        return builtin_shape_gvs_[idx];
    }
    const BuiltinShapeDesc& desc = kBuiltinShapeDescs[idx];
    llvm::Constant* entries_ptr_i64 = llvm::ConstantInt::get(i64_ty_, 0);
    if (desc.field_count > 0) {
        std::vector<llvm::Constant*> entries;
        entries.reserve(desc.field_count);
        for (uint8_t i = 0; i < desc.field_count; ++i) {
            const auto& f = desc.fields[i];
            entries.push_back(make_const_field_entry(
                Utility::hash_symbol(f.name), f.offset,
                get_builtin_shape_gv(static_cast<BuiltinShapeKind>(f.sub_kind)), 0));
        }
        auto* arr_ty = llvm::ArrayType::get(field_entry_ty_, desc.field_count);
        auto* entries_gv = create_rodata_global(
            llvm::ConstantArray::get(arr_ty, entries), std::string(".") + desc.sym_name + ".entries", 8);
        entries_ptr_i64 = llvm::ConstantExpr::getPtrToInt(entries_gv, i64_ty_);
    }
    llvm::Constant* fm_init = llvm::ConstantStruct::get(
        field_map_ty_,
        {entries_ptr_i64, llvm::ConstantInt::get(i32_ty_, desc.field_count),
         llvm::ConstantInt::get(i32_ty_, 0), llvm::ConstantInt::get(i64_ty_, 0)});
    llvm::Constant* sh_init = llvm::ConstantStruct::get(
        shape_layout_ty_, {llvm::ConstantInt::get(i64_ty_, desc.size), llvm::ConstantInt::get(i64_ty_, desc.align), fm_init});
    // available_externally constant: visible to LLVM -O2 for constant folding, resolved to liblang_runtime at link time.
    auto* gv = create_rodata_global(sh_init, desc.sym_name, 8, llvm::GlobalValue::AvailableExternallyLinkage);
    builtin_shape_gvs_[idx] = gv;
    return gv;
}

llvm::Constant* HybridLowerer::emit_builtin_shape_addr_const(BuiltinShapeKind kind) {
    return llvm::ConstantExpr::getPtrToInt(get_builtin_shape_gv(kind), i64_ty_);
}

std::optional<HybridLowerer::BuiltinShapeKind> HybridLowerer::match_builtin_shape(const Ast::AstShape& s) const {
    for (size_t idx = 0; idx < 12; ++idx) {
        const BuiltinShapeDesc& desc = kBuiltinShapeDescs[idx];
        if (s.size != desc.size || s.align != desc.align || s.fields.size() != desc.field_count) continue;
        bool ok = true;
        for (uint8_t i = 0; i < desc.field_count; ++i) {
            const auto& f = s.fields[i];
            const auto& df = desc.fields[i];
            if (f.name != df.name || f.offset != df.offset || f.mutability != 0 ||
                match_builtin_shape(f.shape) != static_cast<BuiltinShapeKind>(df.sub_kind)) {
                ok = false;
                break;
            }
        }
        if (ok) return static_cast<BuiltinShapeKind>(idx);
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
        auto* entries_gv = create_rodata_global(
            llvm::ConstantArray::get(arr_ty, entries), shape_name + ".entries", 8,
            llvm::GlobalValue::LinkOnceODRLinkage, cd);
        entries_ptr_i64 = llvm::ConstantExpr::getPtrToInt(entries_gv, i64_ty_);

        if (n > kLinearThreshold) {
            const uint32_t cap = next_pow2(n * 2);
            bucket_mask = cap - 1;
            std::vector<uint32_t> buckets(cap, kEmptyBucket);
            for (uint32_t i = 0; i < n; ++i) {
                if (s.fields[i].name.empty()) continue;
                const uint64_t sym = Utility::hash_symbol(s.fields[i].name);
                uint32_t slot = hash_sym_bucket(sym) & bucket_mask;
                while (buckets[slot] != kEmptyBucket) slot = (slot + 1) & bucket_mask;
                buckets[slot] = i;
            }
            auto* buckets_gv = create_rodata_global(
                llvm::ConstantDataArray::get(ctx_, llvm::ArrayRef<uint32_t>(buckets)),
                shape_name + ".buckets", 4, llvm::GlobalValue::LinkOnceODRLinkage, cd);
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

    auto* shape_gv = create_rodata_global(
        sh_init, shape_name, 8, llvm::GlobalValue::LinkOnceODRLinkage, cd);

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
        ConstEntry{size, data_off, is_rodata, rodata_ptr, shape_const, std::move(spec)});
    if (value_id > 0) {
        const_id_by_value_id_.emplace(value_id, cid);
    }
    return cid;
}

llvm::Value* HybridLowerer::emit_const_entry_data_ptr(const ConstEntry& e) {
    return e.is_rodata
        ? e.rodata_ptr
        : builder_.CreateInBoundsGEP(i8_ty_, const_data_gv_, llvm::ConstantInt::get(i64_ty_, e.data_off));
}

llvm::Value* HybridLowerer::emit_load_const(uint32_t cid) {
    const ConstEntry& e = const_entries_[cid];
    if (e.size == 0) {
        return make_lang_val(e.shape_const, llvm::ConstantPointerNull::get(ptr_ty_));
    }
    return make_lang_val(e.shape_const, emit_const_entry_data_ptr(e));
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
                auto* gv = create_rodata_global(
                    llvm::ConstantInt::get(i64_ty_, Utility::hash_symbol(v.name)), ".sym_val", 8);
                return register_const_entry(
                    sid, 8, 8, true, gv, emit_builtin_shape_addr_const(BuiltinShapeKind::Symbol),
                    ConstRodataSpec{});
            },
            [&](const Ast::ShapeVal& v) -> uint32_t {
                llvm::Constant* init = make_const_ptr_layout(
                    emit_static_shape_addr(v.shape), emit_builtin_shape_addr_const(BuiltinShapeKind::Meta), 0);
                auto* gv = create_rodata_global(init, ".shape_val", 8);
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
    return create_rodata_global(llvm::ConstantDataArray::get(ctx_, vals), prefix, 8);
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
            builder_.CreateCall(
                sym_fn, {rt_ctx_arg(), emit_bytes_global(name, ".sym"), llvm::ConstantInt::get(i64_ty_, name.size())});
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
                    llvm::Value* lib_ptr = emit_bytes_global(sp.lib, ".flib");
                    llvm::Value* sym_ptr = emit_bytes_global(sp.sym, ".fsym");
                    llvm::Value* cc_ptr = emit_bytes_global(sp.cc, ".fcc");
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
                    llvm::Value* slot_ptr = emit_bytes_global(sp.fn_slot, ".fslot");
                    llvm::Value* cc_ptr = emit_bytes_global(sp.cc, ".fcc");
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
                            llvm::Value* src_ptr = emit_const_entry_data_ptr(child);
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
