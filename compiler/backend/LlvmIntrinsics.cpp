#include "LlvmLowerer.h"

#if defined(LANG_HAS_LLVM)

#include <stdexcept>
#include <string>

namespace reverSilly::Lang::Backend::Detail {

namespace {

std::string int_bin_bc_name(Ast::IntBinKind k, uint8_t width) {
    using K = Ast::IntBinKind;
    const char* op = nullptr;
    switch (k) {
        case K::Add:    op = "add"; break;
        case K::Sub:    op = "sub"; break;
        case K::Mul:    op = "mul"; break;
        case K::SDiv:   op = "sdiv"; break;
        case K::UDiv:   op = "udiv"; break;
        case K::SRem:   op = "srem"; break;
        case K::URem:   op = "urem"; break;
        case K::BitAnd: op = "bitand"; break;
        case K::BitOr:  op = "bitor"; break;
        case K::BitXor: op = "bitxor"; break;
        case K::Shl:    op = "shl"; break;
        case K::AShr:   op = "ashr"; break;
        case K::LShr:   op = "lshr"; break;
    }
    return std::string("lang_bc_") + op + "_i" + std::to_string(width * 8);
}

std::string float_bin_bc_name(Ast::FloatBinKind k, uint8_t width) {
    using K = Ast::FloatBinKind;
    const char* op = nullptr;
    switch (k) {
        case K::Add: op = "fadd"; break;
        case K::Sub: op = "fsub"; break;
        case K::Mul: op = "fmul"; break;
        case K::Div: op = "fdiv"; break;
    }
    return std::string("lang_bc_") + op + "_f" + std::to_string(width * 8);
}

} // namespace

LoweredVal HybridLowerer::emit_intrinsic_body(const Ast::IntrinsicVal& iv) {
    return std::visit(
        Utility::Overloaded{
            [&](const Ast::AstIntBinOp& op) -> LoweredVal {
                llvm::IntegerType* ity = int_ty_for_width(op.width);
                llvm::Value* a = emit_read_slot_scalar(op.lhs, ity);
                llvm::Value* b = emit_read_slot_scalar(op.rhs, ity);
                std::string fn = int_bin_bc_name(op.op, op.width);
                llvm::Value* res = builder_.CreateCall(rt_fn(fn.c_str(), ity, {ity, ity}), {a, b});
                return emit_typed_scalar(raw_shape_id_for_width(op.width), res);
            },
            [&](const Ast::AstIntUnaryOp& op) -> LoweredVal {
                llvm::IntegerType* ity = int_ty_for_width(op.width);
                llvm::Value* a = emit_read_slot_scalar(op.src, ity);
                std::string fn = "lang_bc_bitnot_i" + std::to_string(op.width * 8);
                llvm::Value* res = builder_.CreateCall(rt_fn(fn.c_str(), ity, {ity}), {a});
                return emit_typed_scalar(raw_shape_id_for_width(op.width), res);
            },
            [&](const Ast::AstFloatBinOp& op) -> LoweredVal {
                llvm::Type* fty = float_ty_for_width(op.width);
                llvm::Value* a = emit_read_slot_scalar(op.lhs, fty);
                llvm::Value* b = emit_read_slot_scalar(op.rhs, fty);
                std::string fn = float_bin_bc_name(op.op, op.width);
                llvm::Value* res = builder_.CreateCall(rt_fn(fn.c_str(), fty, {fty, fty}), {a, b});
                return emit_typed_scalar(raw_shape_id_for_width(op.width), res);
            },
            [&](const Ast::AstCastOp& op) -> LoweredVal {
                using K = Ast::CastKind;
                const std::string fw = std::to_string(op.from_width * 8);
                const std::string tw = std::to_string(op.to_width * 8);
                switch (op.op) {
                    case K::SExt:
                    case K::ZExt:
                    case K::Trunc: {
                        const char* prefix = (op.op == K::SExt) ? "sext" : (op.op == K::ZExt ? "zext" : "trunc");
                        llvm::Type* src_ty = int_ty_for_width(op.from_width);
                        llvm::Type* dst_ty = int_ty_for_width(op.to_width);
                        llvm::Value* v = emit_read_slot_scalar(op.src, src_ty);
                        std::string fn = std::string("lang_bc_") + prefix + "_i" + fw + "_to_i" + tw;
                        llvm::Value* res = builder_.CreateCall(rt_fn(fn.c_str(), dst_ty, {src_ty}), {v});
                        return emit_typed_scalar(raw_shape_id_for_width(op.to_width), res);
                    }
                    case K::FPExt: {
                        llvm::Value* v = emit_read_slot_scalar(op.src, f32_ty_);
                        llvm::Value* res = builder_.CreateCall(
                            rt_fn("lang_bc_fpext_f32_to_f64", f64_ty_, {f32_ty_}), {v});
                        return emit_typed_scalar(Analysis::SH_RAW8, res);
                    }
                    case K::FPTrunc: {
                        llvm::Value* v = emit_read_slot_scalar(op.src, f64_ty_);
                        llvm::Value* res = builder_.CreateCall(
                            rt_fn("lang_bc_fptrunc_f64_to_f32", f32_ty_, {f64_ty_}), {v});
                        return emit_typed_scalar(Analysis::SH_RAW4, res);
                    }
                    case K::SIToFP:
                    case K::UIToFP: {
                        const char* prefix = (op.op == K::SIToFP) ? "sitofp" : "uitofp";
                        llvm::Type* src_ty = int_ty_for_width(op.from_width);
                        llvm::Type* dst_ty = float_ty_for_width(op.to_width);
                        llvm::Value* v = emit_read_slot_scalar(op.src, src_ty);
                        std::string fn = std::string("lang_bc_") + prefix + "_i" + fw + "_to_f" + tw;
                        llvm::Value* res = builder_.CreateCall(rt_fn(fn.c_str(), dst_ty, {src_ty}), {v});
                        return emit_typed_scalar(raw_shape_id_for_width(op.to_width), res);
                    }
                    case K::FPToSI:
                    case K::FPToUI: {
                        const char* prefix = (op.op == K::FPToSI) ? "fptosi" : "fptoui";
                        llvm::Type* src_ty = float_ty_for_width(op.from_width);
                        llvm::Type* dst_ty = int_ty_for_width(op.to_width);
                        llvm::Value* v = emit_read_slot_scalar(op.src, src_ty);
                        std::string fn = std::string("lang_bc_") + prefix + "_f" + fw + "_to_i" + tw;
                        llvm::Value* res = builder_.CreateCall(rt_fn(fn.c_str(), dst_ty, {src_ty}), {v});
                        return emit_typed_scalar(raw_shape_id_for_width(op.to_width), res);
                    }
                }
                throw std::runtime_error("LlvmBackend: unknown CastKind");
            },
            [&](const Ast::AstCmpOp& op) -> LoweredVal {
                using K = Ast::CmpKind;
                llvm::Value* res_i8 = nullptr;
                if (op.op == K::EqBytes &&
                    op.width != 1 && op.width != 2 && op.width != 4 && op.width != 8) {
                    llvm::Value* lp = emit_read_slot_data_ptr(op.lhs);
                    llvm::Value* rp = emit_read_slot_data_ptr(op.rhs);
                    res_i8 = builder_.CreateCall(
                        rt_fn("lang_bc_eq_bytes", i8_ty_, {ptr_ty_, ptr_ty_, i64_ty_}),
                        {lp, rp, llvm::ConstantInt::get(i64_ty_, op.width)});
                } else if (op.op == K::FEq || op.op == K::FLt || op.op == K::FLe) {
                    llvm::Type* fty = float_ty_for_width(op.width);
                    llvm::Value* a = emit_read_slot_scalar(op.lhs, fty);
                    llvm::Value* b = emit_read_slot_scalar(op.rhs, fty);
                    const char* nm = (op.op == K::FEq) ? "feq" : (op.op == K::FLt ? "flt" : "fle");
                    std::string fn = std::string("lang_bc_") + nm + "_f" + std::to_string(op.width * 8);
                    res_i8 = builder_.CreateCall(rt_fn(fn.c_str(), i8_ty_, {fty, fty}), {a, b});
                } else {
                    llvm::IntegerType* ity = int_ty_for_width(op.width);
                    llvm::Value* a = emit_read_slot_scalar(op.lhs, ity);
                    llvm::Value* b = emit_read_slot_scalar(op.rhs, ity);
                    const char* nm = nullptr;
                    switch (op.op) {
                        case K::EqBytes: nm = "eq"; break;
                        case K::SLt:     nm = "slt"; break;
                        case K::ULt:     nm = "ult"; break;
                        case K::SLe:     nm = "sle"; break;
                        case K::ULe:     nm = "ule"; break;
                        default: break;
                    }
                    std::string fn = std::string("lang_bc_") + nm + "_i" + std::to_string(op.width * 8);
                    res_i8 = builder_.CreateCall(rt_fn(fn.c_str(), i8_ty_, {ity, ity}), {a, b});
                }
                return emit_typed_scalar(Analysis::SH_RAW1, res_i8);
            },
            [&](const Ast::AstRuntimeOp& op) -> LoweredVal {
                using K = Ast::RuntimeIntrinsicKind;
                switch (op.op) {
                    case K::FieldMapEmpty: {
                        llvm::AllocaInst* out = create_entry_alloca(field_map_ty_, "fm.empty");
                        builder_.CreateCall(rt_fn("lang_bc_field_map_empty", void_ty_, {ptr_ty_}), {out});
                        return DynVal{emit_push_bytes(
                            emit_builtin_shape_addr_const(BuiltinShapeKind::FieldMap), out, 24, 8)};
                    }
                    case K::FieldMapIsEmpty: {
                        llvm::Value* fm = emit_read_slot_data_ptr("map");
                        llvm::Value* r = builder_.CreateCall(
                            rt_fn("lang_bc_field_map_is_empty", i8_ty_, {ptr_ty_}), {fm});
                        return emit_typed_scalar(Analysis::SH_RAW1, r);
                    }
                    case K::FieldMapCount: {
                        llvm::Value* fm = emit_read_slot_data_ptr("map");
                        llvm::Value* r = builder_.CreateCall(
                            rt_fn("lang_bc_field_map_count", i64_ty_, {ptr_ty_}), {fm});
                        return emit_typed_scalar(Analysis::SH_RAW8, r);
                    }
                    case K::FieldMapGet: {
                        llvm::Value* fm = emit_read_slot_data_ptr("map");
                        llvm::Value* sym = emit_read_slot_scalar("sym", i64_ty_);
                        llvm::AllocaInst* out = create_entry_alloca(
                            llvm_type_for_shape(Analysis::SH_POINTER), "fm.get");
                        builder_.CreateCall(
                            rt_fn("lang_bc_field_map_get", void_ty_, {ptr_ty_, i64_ty_, ptr_ty_}),
                            {fm, sym, out});
                        return TypedVal{Analysis::SH_POINTER, out};
                    }
                    case K::FieldMapAt: {
                        llvm::Value* fm = emit_read_slot_data_ptr("map");
                        llvm::Value* idx = emit_read_slot_scalar("index", i64_ty_);
                        llvm::AllocaInst* out = create_entry_alloca(field_entry_ty_, "fm.at");
                        builder_.CreateCall(
                            rt_fn("lang_bc_field_map_at", void_ty_, {ptr_ty_, i64_ty_, ptr_ty_}),
                            {fm, idx, out});
                        return DynVal{emit_push_bytes(
                            emit_builtin_shape_addr_const(BuiltinShapeKind::FieldEntry), out, 40, 8)};
                    }
                    case K::FieldMapPtrShape: {
                        llvm::Value* p = emit_read_slot_data_ptr("ptr");
                        llvm::AllocaInst* out = create_entry_alloca(
                            llvm_type_for_shape(Analysis::SH_POINTER), "fm.ptrsh");
                        builder_.CreateCall(
                            rt_fn("lang_bc_field_map_ptr_shape", void_ty_, {ptr_ty_, i64_ty_, ptr_ty_}),
                            {p, emit_builtin_shape_addr_const(BuiltinShapeKind::Meta), out});
                        return TypedVal{Analysis::SH_POINTER, out};
                    }
                    case K::FieldMapInsert: {
                        llvm::Value* fm = emit_read_slot_data_ptr("map");
                        llvm::Value* sym = emit_read_slot_scalar("sym", i64_ty_);
                        llvm::Value* rel = emit_read_slot_data_ptr("ptr");
                        llvm::AllocaInst* out = create_entry_alloca(field_map_ty_, "fm.ins");
                        builder_.CreateCall(
                            rt_fn("lang_rt_field_map_insert", void_ty_,
                                  {ptr_ty_, ptr_ty_, i64_ty_, ptr_ty_, ptr_ty_}),
                            {rt_ctx_arg(), fm, sym, rel, out});
                        return DynVal{emit_push_bytes(
                            emit_builtin_shape_addr_const(BuiltinShapeKind::FieldMap), out, 24, 8)};
                    }
                    case K::InternShape: {
                        llvm::Value* sh = emit_read_slot_data_ptr("shape");
                        llvm::AllocaInst* out = create_entry_alloca(
                            llvm_type_for_shape(Analysis::SH_POINTER), "sh.intern");
                        builder_.CreateCall(
                            rt_fn("lang_rt_intern_shape", void_ty_, {ptr_ty_, ptr_ty_, ptr_ty_}),
                            {rt_ctx_arg(), sh, out});
                        return TypedVal{Analysis::SH_POINTER, out};
                    }
                    case K::SymbolByteLen: {
                        llvm::Value* sym = emit_read_slot_scalar("sym", i64_ty_);
                        llvm::Value* r = builder_.CreateCall(
                            rt_fn("lang_rt_symbol_byte_len", i64_ty_, {ptr_ty_, i64_ty_}),
                            {rt_ctx_arg(), sym});
                        return emit_typed_scalar(Analysis::SH_RAW8, r);
                    }
                    case K::SymbolByteAt: {
                        llvm::Value* sym = emit_read_slot_scalar("sym", i64_ty_);
                        llvm::Value* idx = emit_read_slot_scalar("index", i64_ty_);
                        llvm::Value* r = builder_.CreateCall(
                            rt_fn("lang_rt_symbol_byte_at", i8_ty_, {ptr_ty_, i64_ty_, i64_ty_}),
                            {rt_ctx_arg(), sym, idx});
                        return emit_typed_scalar(Analysis::SH_RAW1, r);
                    }
                    case K::SymbolToBytes: {
                        llvm::Value* sym = emit_read_slot_scalar("sym", i64_ty_);
                        ++fn_ctx_.scratch_ops_counter;
                        return DynVal{builder_.CreateCall(
                            rt_fn("lang_rt_symbol_to_bytes", lang_val_ty_, {ptr_ty_, i64_ty_}),
                            {rt_ctx_arg(), sym})};
                    }
                    case K::SymbolInternBytes: {
                        if (const StaticSlotLayout* slot = find_current_static_slot_by_name("bytes")) {
                            const Ast::AstShape* sh = analysis_.shape_layout(slot->shape_id);
                            if (sh && sh->fields.empty() && sh->align == 1) {
                                llvm::Value* data_ptr = emit_sf_slot_ptr(fn_ctx_.cur_sf_ptr, *slot);
                                llvm::Value* sym = builder_.CreateCall(
                                    rt_fn("lang_rt_intern_sym", i64_ty_, {ptr_ty_, ptr_ty_, i64_ty_}),
                                    {rt_ctx_arg(), data_ptr, llvm::ConstantInt::get(i64_ty_, sh->size)});
                                return emit_typed_scalar(Analysis::SH_SYMBOL, sym);
                            }
                        }
                        llvm::Value* bv = emit_read_slot_dyn_val("bytes");
                        llvm::Value* sym = builder_.CreateCall(
                            rt_fn("lang_rt_symbol_intern_bytes", i64_ty_, {ptr_ty_, lang_val_ty_}),
                            {rt_ctx_arg(), bv});
                        return emit_typed_scalar(Analysis::SH_SYMBOL, sym);
                    }
                    case K::BytesAt: {
                        llvm::Value* idx = emit_read_slot_scalar("index", i64_ty_);
                        if (const StaticSlotLayout* slot = find_current_static_slot_by_name("bytes")) {
                            const Ast::AstShape* sh = analysis_.shape_layout(slot->shape_id);
                            if (sh && sh->fields.empty() && sh->align == 1) {
                                llvm::Value* data_ptr = emit_sf_slot_ptr(fn_ctx_.cur_sf_ptr, *slot);
                                llvm::Value* r = builder_.CreateCall(
                                    rt_fn("lang_bc_bytes_at", i8_ty_, {ptr_ty_, i64_ty_, i64_ty_}),
                                    {data_ptr, llvm::ConstantInt::get(i64_ty_, sh->size), idx});
                                return emit_typed_scalar(Analysis::SH_RAW1, r);
                            }
                        }
                        llvm::Value* bv = emit_read_slot_dyn_val("bytes");
                        llvm::Value* r = builder_.CreateCall(
                            rt_fn("lang_rt_bytes_at", i8_ty_, {ptr_ty_, lang_val_ty_, i64_ty_}),
                            {rt_ctx_arg(), bv, idx});
                        return emit_typed_scalar(Analysis::SH_RAW1, r);
                    }
                    case K::BytesSlice: {
                        llvm::Value* bv = emit_read_slot_dyn_val("bytes");
                        llvm::Value* start = emit_read_slot_scalar("start", i64_ty_);
                        llvm::Value* len = emit_read_slot_scalar("len", i64_ty_);
                        ++fn_ctx_.scratch_ops_counter;
                        return DynVal{builder_.CreateCall(
                            rt_fn("lang_rt_bytes_slice", lang_val_ty_, {ptr_ty_, lang_val_ty_, i64_ty_, i64_ty_}),
                            {rt_ctx_arg(), bv, start, len})};
                    }
                    case K::BytesConcat: {
                        llvm::Value* lv = emit_read_slot_dyn_val("lhs");
                        llvm::Value* rv = emit_read_slot_dyn_val("rhs");
                        ++fn_ctx_.scratch_ops_counter;
                        return DynVal{builder_.CreateCall(
                            rt_fn("lang_rt_bytes_concat", lang_val_ty_, {ptr_ty_, lang_val_ty_, lang_val_ty_}),
                            {rt_ctx_arg(), lv, rv})};
                    }
                }
                throw std::runtime_error("LlvmBackend: unknown RuntimeIntrinsicKind");
            },
        },
        iv.spec);
}

llvm::Function* HybridLowerer::get_or_emit_intrinsic_fn(const Ast::IntrinsicVal& iv) {
    const std::string spec_key = Ast::intrinsic_spec_key(iv.spec);
    if (auto it = intrinsic_fn_cache_.find(spec_key); it != intrinsic_fn_cache_.end()) {
        return it->second;
    }

    const int32_t pid = analysis_.index ? analysis_.index->intrinsic_proto_id(iv.spec).value_or(0) : 0;
    std::string fn_name = (pid > 0)
        ? ("lang_intrinsic_" + std::to_string(pid))
        : ("lang_intrinsic_synth_" + std::to_string(synth_fn_counter_++));
    llvm::Function* fn = create_proto_fn(fn_name, llvm::Function::InternalLinkage);
    intrinsic_fn_cache_.emplace(spec_key, fn);
    {
        FnScopeGuard guard(*this, fn);
        LoweredVal out_val = emit_intrinsic_body(iv);
        emit_return(0, materialize_dyn(out_val));
    }
    return fn;
}

} // namespace reverSilly::Lang::Backend::Detail

#endif // defined(LANG_HAS_LLVM)
