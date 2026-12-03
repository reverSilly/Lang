#include "LlvmLowerer.h"

#if defined(LANG_HAS_LLVM)

#include <limits>
#include <stdexcept>

namespace reverSilly::Lang::Backend::Detail {

LoweredVal HybridLowerer::emit_intrinsic_body(const Ast::IntrinsicVal& iv) {
    return std::visit(
        Utility::Overloaded{
            [&](const Ast::AstIntBinOp& op) -> LoweredVal {
                using K = Ast::IntBinKind;
                llvm::IntegerType* ity = int_ty_for_width(op.width);
                llvm::Value* a = emit_read_slot_scalar(op.lhs, ity);
                llvm::Value* b = emit_read_slot_scalar(op.rhs, ity);
                llvm::Value* zero = llvm::ConstantInt::get(ity, 0);
                llvm::Value* res = nullptr;
                switch (op.op) {
                    case K::Add:    res = builder_.CreateAdd(a, b); break;
                    case K::Sub:    res = builder_.CreateSub(a, b); break;
                    case K::Mul:    res = builder_.CreateMul(a, b); break;
                    case K::BitAnd: res = builder_.CreateAnd(a, b); break;
                    case K::BitOr:  res = builder_.CreateOr(a, b); break;
                    case K::BitXor: res = builder_.CreateXor(a, b); break;
                    case K::UDiv:
                    case K::URem: {
                        emit_trap_if(builder_.CreateICmpEQ(b, zero),
                            op.op == K::UDiv ? "intrinsic udiv: division by zero"
                                             : "intrinsic urem: division by zero");
                        res = (op.op == K::UDiv) ? builder_.CreateUDiv(a, b) : builder_.CreateURem(a, b);
                        break;
                    }
                    case K::SDiv:
                    case K::SRem: {
                        emit_trap_if(builder_.CreateICmpEQ(b, zero),
                            op.op == K::SDiv ? "intrinsic sdiv: division by zero"
                                             : "intrinsic srem: division by zero");
                        llvm::Value* smin = llvm::ConstantInt::get(
                            ity, llvm::APInt::getSignedMinValue(op.width * 8));
                        llvm::Value* neg1 = llvm::ConstantInt::getSigned(ity, -1);
                        llvm::Value* ovf = builder_.CreateAnd(
                            builder_.CreateICmpEQ(a, smin), builder_.CreateICmpEQ(b, neg1));
                        if (op.op == K::SDiv) {
                            emit_trap_if(ovf, "intrinsic sdiv: signed overflow");
                            res = builder_.CreateSDiv(a, b);
                        } else {
                            llvm::Value* safe_b = builder_.CreateSelect(
                                ovf, llvm::ConstantInt::get(ity, 1), b);
                            res = builder_.CreateSelect(ovf, zero, builder_.CreateSRem(a, safe_b));
                        }
                        break;
                    }
                    case K::Shl:
                    case K::AShr:
                    case K::LShr: {
                        llvm::Value* bw = llvm::ConstantInt::get(ity, op.width * 8);
                        emit_trap_if(builder_.CreateICmpUGE(b, bw),
                            op.op == K::Shl  ? "intrinsic shl: shift amount out of range"
                                             : (op.op == K::AShr ? "intrinsic ashr: shift amount out of range"
                                                                 : "intrinsic lshr: shift amount out of range"));
                        res = (op.op == K::Shl)  ? builder_.CreateShl(a, b)
                            : (op.op == K::AShr) ? builder_.CreateAShr(a, b)
                                                 : builder_.CreateLShr(a, b);
                        break;
                    }
                }
                return emit_typed_scalar(raw_shape_id_for_width(op.width), res);
            },
            [&](const Ast::AstIntUnaryOp& op) -> LoweredVal {
                llvm::IntegerType* ity = int_ty_for_width(op.width);
                llvm::Value* a = emit_read_slot_scalar(op.src, ity);
                return emit_typed_scalar(raw_shape_id_for_width(op.width), builder_.CreateNot(a));
            },
            [&](const Ast::AstFloatBinOp& op) -> LoweredVal {
                using K = Ast::FloatBinKind;
                llvm::Type* fty = float_ty_for_width(op.width);
                llvm::Value* a = emit_read_slot_scalar(op.lhs, fty);
                llvm::Value* b = emit_read_slot_scalar(op.rhs, fty);
                llvm::Value* res = nullptr;
                switch (op.op) {
                    case K::Add: res = builder_.CreateFAdd(a, b); break;
                    case K::Sub: res = builder_.CreateFSub(a, b); break;
                    case K::Mul: res = builder_.CreateFMul(a, b); break;
                    case K::Div: res = builder_.CreateFDiv(a, b); break;
                }
                return emit_typed_scalar(raw_shape_id_for_width(op.width), res);
            },
            [&](const Ast::AstCastOp& op) -> LoweredVal {
                using K = Ast::CastKind;
                llvm::Type* src_ty = (op.op == K::FPExt || op.op == K::FPTrunc ||
                                      op.op == K::FPToSI || op.op == K::FPToUI)
                    ? float_ty_for_width(op.from_width)
                    : static_cast<llvm::Type*>(int_ty_for_width(op.from_width));
                llvm::Type* dst_ty = (op.op == K::FPExt || op.op == K::FPTrunc ||
                                      op.op == K::SIToFP || op.op == K::UIToFP)
                    ? float_ty_for_width(op.to_width)
                    : static_cast<llvm::Type*>(int_ty_for_width(op.to_width));
                llvm::Value* v = emit_read_slot_scalar(op.src, src_ty);
                llvm::Value* res = nullptr;
                switch (op.op) {
                    case K::SExt:    res = builder_.CreateSExt(v, dst_ty); break;
                    case K::ZExt:    res = builder_.CreateZExt(v, dst_ty); break;
                    case K::Trunc:   res = builder_.CreateTrunc(v, dst_ty); break;
                    case K::FPExt:   res = builder_.CreateFPExt(v, dst_ty); break;
                    case K::FPTrunc: res = builder_.CreateFPTrunc(v, dst_ty); break;
                    case K::SIToFP:  res = builder_.CreateSIToFP(v, dst_ty); break;
                    case K::UIToFP:  res = builder_.CreateUIToFP(v, dst_ty); break;
                    case K::FPToSI:  res = builder_.CreateFPToSI(v, dst_ty); break;
                    case K::FPToUI:  res = builder_.CreateFPToUI(v, dst_ty); break;
                }
                return emit_typed_scalar(raw_shape_id_for_width(op.to_width), res);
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
                    auto pred = (op.op == K::FEq) ? llvm::CmpInst::FCMP_OEQ
                              : (op.op == K::FLt) ? llvm::CmpInst::FCMP_OLT
                                                  : llvm::CmpInst::FCMP_OLE;
                    res_i8 = builder_.CreateZExt(builder_.CreateFCmp(pred, a, b), i8_ty_);
                } else {
                    llvm::IntegerType* ity = int_ty_for_width(op.width);
                    llvm::Value* a = emit_read_slot_scalar(op.lhs, ity);
                    llvm::Value* b = emit_read_slot_scalar(op.rhs, ity);
                    llvm::CmpInst::Predicate pred = llvm::CmpInst::ICMP_EQ;
                    switch (op.op) {
                        case K::EqBytes: pred = llvm::CmpInst::ICMP_EQ; break;
                        case K::SLt:     pred = llvm::CmpInst::ICMP_SLT; break;
                        case K::ULt:     pred = llvm::CmpInst::ICMP_ULT; break;
                        case K::SLe:     pred = llvm::CmpInst::ICMP_SLE; break;
                        case K::ULe:     pred = llvm::CmpInst::ICMP_ULE; break;
                        default: break;
                    }
                    res_i8 = builder_.CreateZExt(builder_.CreateICmp(pred, a, b), i8_ty_);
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
