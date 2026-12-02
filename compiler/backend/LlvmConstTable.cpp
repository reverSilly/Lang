#include "LlvmLowerer.h"

#if defined(LANG_HAS_LLVM)

#include <stdexcept>

namespace reverSilly::Lang::Backend::Detail {

uint64_t HybridLowerer::intern_struct_key(const std::string& key) {
    auto [it, inserted] = intern_key_id_.emplace(key, next_struct_id_);
    if (inserted) {
        ++next_struct_id_;
    }
    return it->second;
}

uint64_t HybridLowerer::value_struct_id(const Ast::AstValue& av) {
    std::string key = Ast::ast_value_key(
        av,
        analysis_.symbols,
        analysis_.shapes,
        [this](const Ast::ExprPtr& ast) -> uint64_t {
            return expr_struct_id(ast);
        },
        [this](const Ast::AstValue& child) -> uint64_t {
            return value_struct_id(child);
        });
    return intern_struct_key(key);
}

uint64_t HybridLowerer::expr_struct_id(const Ast::ExprPtr& expr) {
    if (!expr) {
        return 0;
    }
    if (auto it = expr_ptr_id_.find(expr.get()); it != expr_ptr_id_.end()) {
        return it->second;
    }
    std::string key = std::visit(
        Utility::Overloaded{
            [&](const Ast::ValueExpr& node) -> std::string {
                return "EV:" + std::to_string(value_struct_id(node.value));
            },
            [&](const Ast::BuiltinExpr& node) -> std::string {
                std::string k = "EB:" + std::to_string(static_cast<uint8_t>(node.kind)) + ":" +
                                std::to_string(node.args.size()) + ":";
                for (const auto& a : node.args) {
                    k += std::to_string(expr_struct_id(a));
                    k.push_back(',');
                }
                return k;
            },
            [&](const Ast::SequenceExpr& node) -> std::string {
                std::string k = "ES:" + std::to_string(node.items.size()) + ":";
                for (const auto& it : node.items) {
                    k += std::to_string(expr_struct_id(it));
                    k.push_back(',');
                }
                return k;
            },
        },
        expr->node);
    uint64_t id = intern_struct_key(key);
    expr_ptr_id_.emplace(expr.get(), id);
    return id;
}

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

uint32_t HybridLowerer::register_const_entry(
    uint64_t struct_id,
    uint64_t size,
    uint64_t align,
    bool is_rodata,
    llvm::Value* rodata_ptr,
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
    const_entries_.push_back(ConstEntry{cid, size, eff_align, data_off, is_rodata, rodata_ptr, std::move(spec)});
    const_id_by_struct_id_.emplace(struct_id, cid);
    return cid;
}

llvm::Value* HybridLowerer::emit_load_const(uint32_t cid) {
    const ConstEntry& e = const_entries_[cid];
    llvm::Value* sh_ptr = builder_.CreateInBoundsGEP(
        i64_ty_, const_shapes_gv_, llvm::ConstantInt::get(i64_ty_, cid));
    llvm::Value* sh = builder_.CreateLoad(i64_ty_, sh_ptr, "const.sh");
    if (e.size == 0) {
        return make_lang_val(sh, llvm::ConstantInt::get(i64_ty_, 0));
    }
    llvm::Value* src_ptr = e.is_rodata
        ? e.rodata_ptr
        : builder_.CreateInBoundsGEP(i8_ty_, const_data_gv_, llvm::ConstantInt::get(i64_ty_, e.data_off));
    return emit_push_bytes(sh, src_ptr, e.size, e.align);
}

uint32_t HybridLowerer::intern_const_unit() {
    return intern_const_value(unit_ast_val_);
}

uint32_t HybridLowerer::intern_const_sym(std::string_view text) {
    Ast::AstValue sv(Ast::SymbolVal{std::string(text)});
    return intern_const_value(sv);
}

llvm::Value* HybridLowerer::emit_make_unit() {
    return emit_load_const(intern_const_unit());
}

llvm::Value* HybridLowerer::emit_make_sym(std::string_view text) {
    return emit_load_const(intern_const_sym(text));
}

llvm::Value* HybridLowerer::emit_make_raw1(uint8_t v) {
    Ast::RawBytes rb;
    rb.align = 1;
    rb.bytes = {v};
    return emit_load_const(intern_const_value(Ast::AstValue(std::move(rb))));
}

llvm::Value* HybridLowerer::emit_make_shape_struct(
    uint64_t size,
    uint64_t align,
    llvm::ArrayRef<ShapeStructFieldArg> fields,
    const char* prefix) {
    const uint64_t n = static_cast<uint64_t>(fields.size());
    auto* names_ty = llvm::ArrayType::get(ptr_ty_, n);
    auto* u64s_ty = llvm::ArrayType::get(i64_ty_, n);
    auto* muts_ty = llvm::ArrayType::get(i8_ty_, n);

    llvm::AllocaInst* names_arr = create_entry_alloca(names_ty, (std::string(prefix) + ".names").c_str());
    llvm::AllocaInst* lens_arr = create_entry_alloca(u64s_ty, (std::string(prefix) + ".lens").c_str());
    llvm::AllocaInst* offs_arr = create_entry_alloca(u64s_ty, (std::string(prefix) + ".offs").c_str());
    llvm::AllocaInst* muts_arr = create_entry_alloca(muts_ty, (std::string(prefix) + ".muts").c_str());
    llvm::AllocaInst* subs_arr = create_entry_alloca(u64s_ty, (std::string(prefix) + ".subs").c_str());

    llvm::Value* zero = llvm::ConstantInt::get(i64_ty_, 0);
    for (uint64_t i = 0; i < n; ++i) {
        const auto& f = fields[static_cast<size_t>(i)];
        llvm::Value* idx = llvm::ConstantInt::get(i64_ty_, i);
        llvm::Value* fn_ptr = emit_bytes_global(
            reinterpret_cast<const uint8_t*>(f.name.data()), f.name.size(), ".fname");
        builder_.CreateStore(fn_ptr, builder_.CreateInBoundsGEP(names_ty, names_arr, {zero, idx}));
        builder_.CreateStore(
            llvm::ConstantInt::get(i64_ty_, f.name.size()),
            builder_.CreateInBoundsGEP(u64s_ty, lens_arr, {zero, idx}));
        builder_.CreateStore(
            llvm::ConstantInt::get(i64_ty_, f.offset),
            builder_.CreateInBoundsGEP(u64s_ty, offs_arr, {zero, idx}));
        builder_.CreateStore(
            llvm::ConstantInt::get(i8_ty_, f.mutability),
            builder_.CreateInBoundsGEP(muts_ty, muts_arr, {zero, idx}));
        builder_.CreateStore(f.sub_shape, builder_.CreateInBoundsGEP(u64s_ty, subs_arr, {zero, idx}));
    }

    return builder_.CreateCall(
        rt_fn(
            "lang_rt_make_shape_struct",
            i64_ty_,
            {ptr_ty_, i64_ty_, i64_ty_, i64_ty_, ptr_ty_, ptr_ty_, ptr_ty_, ptr_ty_, ptr_ty_}),
        {rt_ctx_arg(),
         llvm::ConstantInt::get(i64_ty_, size),
         llvm::ConstantInt::get(i64_ty_, align),
         llvm::ConstantInt::get(i64_ty_, n),
         names_arr, lens_arr, offs_arr, muts_arr, subs_arr});
}

llvm::Value* HybridLowerer::lower_shape(const Ast::AstShape& s) {
    if (s.fields.empty()) {
        return builder_.CreateCall(
            rt_fn("lang_rt_shape_leaf", i64_ty_, {ptr_ty_, i64_ty_, i64_ty_}),
            {rt_ctx_arg(), llvm::ConstantInt::get(i64_ty_, s.size), llvm::ConstantInt::get(i64_ty_, s.align)});
    }
    std::vector<ShapeStructFieldArg> args;
    args.reserve(s.fields.size());
    for (const auto& f : s.fields) {
        args.push_back(ShapeStructFieldArg{f.name, f.offset, f.mutability, lower_shape(f.shape)});
    }
    return emit_make_shape_struct(s.size, s.align, args, "sh");
}

uint32_t HybridLowerer::intern_const_value(const Ast::AstValue& av) {
    const uint64_t sid = value_struct_id(av);
    if (auto it = const_id_by_struct_id_.find(sid); it != const_id_by_struct_id_.end()) {
        return it->second;
    }
    return std::visit(
        Utility::Overloaded{
            [&](const Ast::RawBytes& v) -> uint32_t {
                const size_t n = v.bytes.size();
                llvm::Value* ro_ptr = (n > 0) ? emit_bytes_global(v.bytes.data(), n, ".raw") : nullptr;
                return register_const_entry(sid, n, v.align, n > 0, ro_ptr, ConstRawSpec{n, v.align});
            },
            [&](const Ast::SymbolVal& v) -> uint32_t {
                const Ast::AstShape* sh = analysis_.shape_layout(Analysis::SH_SYMBOL);
                return register_const_entry(sid, sh->size, sh->align, false, nullptr, ConstSymSpec{v.name});
            },
            [&](const Ast::ShapeVal& v) -> uint32_t {
                const Ast::AstShape* sh = analysis_.shape_layout(Analysis::SH_POINTER);
                return register_const_entry(sid, sh->size, sh->align, false, nullptr, ConstShapeSpec{v.shape});
            },
            [&](const Ast::AstProtoVal& v) -> uint32_t {
                const Ast::AstShape* sh = analysis_.shape_layout(Analysis::SH_PROTOTYPE);
                llvm::Function* pfn = get_or_emit_ast_proto_fn(v.ast);
                return register_const_entry(sid, sh->size, sh->align, false, nullptr, ConstProtoSpec{pfn});
            },
            [&](const Ast::IntrinsicVal& v) -> uint32_t {
                const Ast::AstShape* sh = analysis_.shape_layout(Analysis::SH_PROTOTYPE);
                if (const auto* rtop = std::get_if<Ast::AstRuntimeOp>(&v.spec)) {
                    return register_const_entry(sid, sh->size, sh->align, false, nullptr, ConstRuntimeIntrSpec{rtop->op});
                }
                llvm::Function* ifn = get_or_emit_intrinsic_fn(v);
                return register_const_entry(sid, sh->size, sh->align, false, nullptr, ConstProtoSpec{ifn});
            },
            [&](const Ast::FfiExternVal& v) -> uint32_t {
                const Ast::AstShape* sh = analysis_.shape_layout(Analysis::SH_PROTOTYPE);
                return register_const_entry(
                    sid, sh->size, sh->align, false, nullptr,
                    ConstFfiExternSpec{v.lib_name, v.symbol_name, v.cc, v.args, v.ret});
            },
            [&](const Ast::FfiBindPtrVal& v) -> uint32_t {
                const Ast::AstShape* sh = analysis_.shape_layout(Analysis::SH_PROTOTYPE);
                return register_const_entry(
                    sid, sh->size, sh->align, false, nullptr,
                    ConstFfiBindPtrSpec{v.fn_slot, v.cc, v.args, v.ret});
            },
            [&](const Ast::StructVal& v) -> uint32_t {
                // Intern all child fields first so topological order (child_id < parent_id) holds.
                ConstStructSpec spec;
                spec.size = v.size;
                spec.align = v.align;
                spec.fields.reserve(v.fields.size());
                for (const auto& f : v.fields) {
                    uint32_t cid = intern_const_value(f.value);
                    spec.fields.push_back(ConstStructFieldRef{f.name, f.offset, f.mutability, cid});
                }
                return register_const_entry(sid, v.size, v.align, false, nullptr, std::move(spec));
            },
        },
        av.data);
}

llvm::Value* HybridLowerer::emit_sf_shape_addr(int32_t frame_id) {
    uint32_t cid = 0;
    if (auto it = sf_shape_cid_cache_.find(frame_id); it != sf_shape_cid_cache_.end()) {
        cid = it->second;
    } else {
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
        const uint64_t sid = intern_struct_key("sf_shape:" + std::to_string(frame_id));
        cid = register_const_entry(sid, 0, 1, false, nullptr, ConstStaticFrameShapeSpec{std::move(sh)});
        sf_shape_cid_cache_.emplace(frame_id, cid);
    }
    llvm::Value* sh_ptr = builder_.CreateInBoundsGEP(
        i64_ty_, const_shapes_gv_, llvm::ConstantInt::get(i64_ty_, cid));
    return builder_.CreateLoad(i64_ty_, sh_ptr, "sf.sh");
}

void HybridLowerer::finalize_const_table_and_emit_init() {
    const size_t k = const_entries_.size();
    auto* shapes_arr_ty = llvm::ArrayType::get(i64_ty_, k > 0 ? k : 1);
    auto* final_shapes = new llvm::GlobalVariable(
        mod_, shapes_arr_ty, false, llvm::GlobalValue::InternalLinkage,
        llvm::Constant::getNullValue(shapes_arr_ty), ".lang_const_shapes");
    final_shapes->setAlignment(llvm::Align(8));
    const_shapes_gv_->replaceAllUsesWith(final_shapes);
    const_shapes_gv_->eraseFromParent();
    const_shapes_gv_ = final_shapes;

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
    if (k == 0) {
        builder_.CreateRetVoid();
        return;
    }

    llvm::Value* cached_sym_sh = nullptr;
    llvm::Value* cached_proto_sh = nullptr;
    llvm::Value* cached_meta_sh = nullptr;
    llvm::Value* cached_ptr_sh = nullptr;
    llvm::Value* cached_unit_sh = nullptr;

    auto get_sym_sh = [&]() {
        if (!cached_sym_sh) {
            cached_sym_sh = builder_.CreateCall(rt_fn("lang_rt_shape_symbol", i64_ty_, {ptr_ty_}), {rt_ctx_arg()});
        }
        return cached_sym_sh;
    };
    auto get_proto_sh = [&]() {
        if (!cached_proto_sh) {
            cached_proto_sh = builder_.CreateCall(rt_fn("lang_rt_shape_proto", i64_ty_, {ptr_ty_}), {rt_ctx_arg()});
        }
        return cached_proto_sh;
    };
    auto get_meta_sh = [&]() {
        if (!cached_meta_sh) {
            cached_meta_sh = builder_.CreateCall(rt_fn("lang_rt_shape_meta", i64_ty_, {ptr_ty_}), {rt_ctx_arg()});
        }
        return cached_meta_sh;
    };
    auto get_ptr_sh = [&]() {
        if (!cached_ptr_sh) {
            cached_ptr_sh = builder_.CreateCall(rt_fn("lang_rt_shape_pointer", i64_ty_, {ptr_ty_}), {rt_ctx_arg()});
        }
        return cached_ptr_sh;
    };
    auto get_unit_sh = [&]() {
        if (!cached_unit_sh) {
            cached_unit_sh = builder_.CreateCall(rt_fn("lang_rt_shape_unit", i64_ty_, {ptr_ty_}), {rt_ctx_arg()});
        }
        return cached_unit_sh;
    };

    auto store_shape = [&](uint32_t cid, llvm::Value* sh) {
        llvm::Value* p = builder_.CreateInBoundsGEP(
            i64_ty_, const_shapes_gv_, llvm::ConstantInt::get(i64_ty_, cid));
        builder_.CreateStore(sh, p);
    };
    auto data_slot_ptr = [&](uint64_t off) -> llvm::Value* {
        return builder_.CreateInBoundsGEP(
            i8_ty_, const_data_gv_, llvm::ConstantInt::get(i64_ty_, off));
    };

    for (const ConstEntry& e : const_entries_) {
        std::visit(
            Utility::Overloaded{
                [&](const ConstRawSpec& sp) {
                    llvm::Value* sh = nullptr;
                    if (sp.size == 0 && sp.align == 1) sh = get_unit_sh();
                    else if (sp.size == 1 && sp.align == 1) sh = emit_shape_for_raw_width(1);
                    else if (sp.size == 2 && sp.align == 2) sh = emit_shape_for_raw_width(2);
                    else if (sp.size == 4 && sp.align == 4) sh = emit_shape_for_raw_width(4);
                    else if (sp.size == 8 && sp.align == 8) sh = emit_shape_for_raw_width(8);
                    else {
                        sh = builder_.CreateCall(
                            rt_fn("lang_rt_shape_leaf", i64_ty_, {ptr_ty_, i64_ty_, i64_ty_}),
                            {rt_ctx_arg(), llvm::ConstantInt::get(i64_ty_, sp.size),
                             llvm::ConstantInt::get(i64_ty_, sp.align)});
                    }
                    store_shape(e.id, sh);
                },
                [&](const ConstSymSpec& sp) {
                    llvm::Value* str_ptr = emit_bytes_global(
                        reinterpret_cast<const uint8_t*>(sp.name.data()), sp.name.size(), ".sym");
                    llvm::Value* sym_id = builder_.CreateCall(
                        rt_fn("lang_rt_intern_sym", i32_ty_, {ptr_ty_, ptr_ty_, i64_ty_}),
                        {rt_ctx_arg(), str_ptr, llvm::ConstantInt::get(i64_ty_, sp.name.size())});
                    builder_.CreateStore(sym_id, data_slot_ptr(e.data_off));
                    store_shape(e.id, get_sym_sh());
                },
                [&](const ConstShapeSpec& sp) {
                    llvm::Value* target_sh = lower_shape(sp.shape);
                    llvm::Value* base = data_slot_ptr(e.data_off);
                    builder_.CreateStore(target_sh, base);
                    builder_.CreateStore(
                        get_meta_sh(),
                        builder_.CreateInBoundsGEP(i8_ty_, base, llvm::ConstantInt::get(i64_ty_, 8)));
                    builder_.CreateStore(
                        llvm::ConstantInt::get(i64_ty_, 0),
                        builder_.CreateInBoundsGEP(i8_ty_, base, llvm::ConstantInt::get(i64_ty_, 16)));
                    store_shape(e.id, get_ptr_sh());
                },
                [&](const ConstProtoSpec& sp) {
                    llvm::Value* name_ptr = emit_cstr_global(
                        std::string_view(sp.fn->getName().data(), sp.fn->getName().size()), ".pname");
                    llvm::Value* paddr = builder_.CreateCall(
                        rt_fn("lang_rt_register_aot_proto", i64_ty_, {ptr_ty_, ptr_ty_, ptr_ty_}),
                        {rt_ctx_arg(), name_ptr, sp.fn});
                    builder_.CreateStore(paddr, data_slot_ptr(e.data_off));
                    store_shape(e.id, get_proto_sh());
                },
                [&](const ConstRuntimeIntrSpec& sp) {
                    llvm::Value* paddr = builder_.CreateCall(
                        rt_fn("lang_rt_make_runtime_intrinsic", i64_ty_, {ptr_ty_, i8_ty_}),
                        {rt_ctx_arg(), llvm::ConstantInt::get(i8_ty_, static_cast<uint8_t>(sp.op))});
                    builder_.CreateStore(paddr, data_slot_ptr(e.data_off));
                    store_shape(e.id, get_proto_sh());
                },
                [&](const ConstFfiExternSpec& sp) {
                    llvm::Value* lib_ptr = emit_bytes_global(
                        reinterpret_cast<const uint8_t*>(sp.lib.data()), sp.lib.size(), ".flib");
                    llvm::Value* sym_ptr = emit_bytes_global(
                        reinterpret_cast<const uint8_t*>(sp.sym.data()), sp.sym.size(), ".fsym");
                    llvm::Value* cc_ptr = emit_bytes_global(
                        reinterpret_cast<const uint8_t*>(sp.cc.data()), sp.cc.size(), ".fcc");
                    llvm::Value* args_sh = lower_shape(sp.args);
                    llvm::Value* ret_sh = lower_shape(sp.ret);
                    llvm::Value* paddr = builder_.CreateCall(
                        rt_fn(
                            "lang_rt_make_ffi_extern",
                            i64_ty_,
                            {ptr_ty_, ptr_ty_, i64_ty_, ptr_ty_, i64_ty_, i64_ty_, i64_ty_, ptr_ty_, i64_ty_}),
                        {rt_ctx_arg(),
                         lib_ptr, llvm::ConstantInt::get(i64_ty_, sp.lib.size()),
                         sym_ptr, llvm::ConstantInt::get(i64_ty_, sp.sym.size()),
                         args_sh, ret_sh,
                         cc_ptr, llvm::ConstantInt::get(i64_ty_, sp.cc.size())});
                    builder_.CreateStore(paddr, data_slot_ptr(e.data_off));
                    store_shape(e.id, get_proto_sh());
                },
                [&](const ConstFfiBindPtrSpec& sp) {
                    llvm::Value* slot_ptr = emit_bytes_global(
                        reinterpret_cast<const uint8_t*>(sp.fn_slot.data()), sp.fn_slot.size(), ".fslot");
                    llvm::Value* cc_ptr = emit_bytes_global(
                        reinterpret_cast<const uint8_t*>(sp.cc.data()), sp.cc.size(), ".fcc");
                    llvm::Value* args_sh = lower_shape(sp.args);
                    llvm::Value* ret_sh = lower_shape(sp.ret);
                    llvm::Value* paddr = builder_.CreateCall(
                        rt_fn(
                            "lang_rt_make_ffi_bind_ptr",
                            i64_ty_,
                            {ptr_ty_, ptr_ty_, i64_ty_, i64_ty_, i64_ty_, ptr_ty_, i64_ty_}),
                        {rt_ctx_arg(),
                         slot_ptr, llvm::ConstantInt::get(i64_ty_, sp.fn_slot.size()),
                         args_sh, ret_sh,
                         cc_ptr, llvm::ConstantInt::get(i64_ty_, sp.cc.size())});
                    builder_.CreateStore(paddr, data_slot_ptr(e.data_off));
                    store_shape(e.id, get_proto_sh());
                },
                [&](const ConstStructSpec& sp) {
                    const uint64_t n = static_cast<uint64_t>(sp.fields.size());
                    if (sp.size > 0) {
                        builder_.CreateMemSet(
                            data_slot_ptr(e.data_off),
                            llvm::ConstantInt::get(i8_ty_, 0),
                            llvm::ConstantInt::get(i64_ty_, sp.size),
                            llvm::MaybeAlign(static_cast<unsigned>(sp.align ? sp.align : 1)));
                    }
                    if (n == 0) {
                        llvm::Value* sh = (sp.size == 0 && sp.align == 1)
                            ? get_unit_sh()
                            : builder_.CreateCall(
                                  rt_fn("lang_rt_shape_leaf", i64_ty_, {ptr_ty_, i64_ty_, i64_ty_}),
                                  {rt_ctx_arg(), llvm::ConstantInt::get(i64_ty_, sp.size),
                                   llvm::ConstantInt::get(i64_ty_, sp.align)});
                        store_shape(e.id, sh);
                        return;
                    }

                    std::vector<ShapeStructFieldArg> field_args;
                    field_args.reserve(sp.fields.size());
                    for (const auto& f : sp.fields) {
                        const ConstEntry& child = const_entries_[f.child_id];
                        llvm::Value* child_sh = builder_.CreateLoad(
                            i64_ty_,
                            builder_.CreateInBoundsGEP(
                                i64_ty_, const_shapes_gv_, llvm::ConstantInt::get(i64_ty_, f.child_id)));
                        if (child.size > 0) {
                            llvm::Value* dst_ptr = data_slot_ptr(e.data_off + f.offset);
                            llvm::Value* src_ptr = child.is_rodata
                                ? child.rodata_ptr
                                : data_slot_ptr(child.data_off);
                            builder_.CreateMemCpy(
                                dst_ptr, llvm::MaybeAlign(1), src_ptr, llvm::MaybeAlign(1),
                                llvm::ConstantInt::get(i64_ty_, child.size));
                        }
                        field_args.push_back(ShapeStructFieldArg{f.name, f.offset, f.mutability, child_sh});
                    }
                    store_shape(e.id, emit_make_shape_struct(sp.size, sp.align, field_args, "st"));
                },
                [&](const ConstStaticFrameShapeSpec& sp) {
                    llvm::Value* base_sh = lower_shape(sp.shape);
                    llvm::Value* sf_sh = builder_.CreateCall(
                        rt_fn("lang_rt_make_sf_shape", i64_ty_, {ptr_ty_, i64_ty_}),
                        {rt_ctx_arg(), base_sh});
                    store_shape(e.id, sf_sh);
                },
            },
            e.spec);
    }

    builder_.CreateRetVoid();
}

} // namespace reverSilly::Lang::Backend::Detail

#endif // defined(LANG_HAS_LLVM)
