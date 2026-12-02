#include "LlvmLowerer.h"

#if defined(LANG_HAS_LLVM)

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
                    case K::Add: res = builder_.CreateAdd(a, b); break;
                    case K::Sub: res = builder_.CreateSub(a, b); break;
                    case K::Mul: res = builder_.CreateMul(a, b); break;
                    case K::SDiv: {
                        emit_trap_if(builder_.CreateICmpEQ(b, zero), "intrinsic sdiv: division by zero");
                        llvm::Value* int_min = llvm::ConstantInt::get(
                            ity, llvm::APInt::getSignedMinValue(op.width * 8));
                        llvm::Value* neg_one = llvm::ConstantInt::getSigned(ity, -1);
                        emit_trap_if(
                            builder_.CreateAnd(builder_.CreateICmpEQ(a, int_min), builder_.CreateICmpEQ(b, neg_one)),
                            "intrinsic sdiv: signed overflow");
                        res = builder_.CreateSDiv(a, b);
                        break;
                    }
                    case K::UDiv:
                        emit_trap_if(builder_.CreateICmpEQ(b, zero), "intrinsic udiv: division by zero");
                        res = builder_.CreateUDiv(a, b);
                        break;
                    case K::SRem: {
                        emit_trap_if(builder_.CreateICmpEQ(b, zero), "intrinsic srem: division by zero");
                        llvm::Value* int_min = llvm::ConstantInt::get(
                            ity, llvm::APInt::getSignedMinValue(op.width * 8));
                        llvm::Value* neg_one = llvm::ConstantInt::getSigned(ity, -1);
                        llvm::Value* is_ovf = builder_.CreateAnd(
                            builder_.CreateICmpEQ(a, int_min), builder_.CreateICmpEQ(b, neg_one));
                        auto* ovf_bb = llvm::BasicBlock::Create(ctx_, "srem.ovf", current_fn());
                        auto* norm_bb = llvm::BasicBlock::Create(ctx_, "srem.norm", current_fn());
                        auto* merge_bb = llvm::BasicBlock::Create(ctx_, "srem.merge", current_fn());
                        builder_.CreateCondBr(is_ovf, ovf_bb, norm_bb);
                        builder_.SetInsertPoint(ovf_bb);
                        builder_.CreateBr(merge_bb);
                        builder_.SetInsertPoint(norm_bb);
                        llvm::Value* rem_v = builder_.CreateSRem(a, b);
                        builder_.CreateBr(merge_bb);
                        builder_.SetInsertPoint(merge_bb);
                        llvm::PHINode* phi = builder_.CreatePHI(ity, 2);
                        phi->addIncoming(zero, ovf_bb);
                        phi->addIncoming(rem_v, norm_bb);
                        res = phi;
                        break;
                    }
                    case K::URem:
                        emit_trap_if(builder_.CreateICmpEQ(b, zero), "intrinsic urem: division by zero");
                        res = builder_.CreateURem(a, b);
                        break;
                    case K::BitAnd: res = builder_.CreateAnd(a, b); break;
                    case K::BitOr:  res = builder_.CreateOr(a, b); break;
                    case K::BitXor: res = builder_.CreateXor(a, b); break;
                    case K::Shl:
                        emit_trap_if(
                            builder_.CreateICmpUGE(b, llvm::ConstantInt::get(ity, op.width * 8)),
                            "intrinsic shl: shift amount out of range");
                        res = builder_.CreateShl(a, b);
                        break;
                    case K::AShr:
                        emit_trap_if(
                            builder_.CreateICmpUGE(b, llvm::ConstantInt::get(ity, op.width * 8)),
                            "intrinsic ashr: shift amount out of range");
                        res = builder_.CreateAShr(a, b);
                        break;
                    case K::LShr:
                        emit_trap_if(
                            builder_.CreateICmpUGE(b, llvm::ConstantInt::get(ity, op.width * 8)),
                            "intrinsic lshr: shift amount out of range");
                        res = builder_.CreateLShr(a, b);
                        break;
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
                switch (op.op) {
                    case K::SExt: {
                        llvm::Value* v = emit_read_slot_scalar(op.src, int_ty_for_width(op.from_width));
                        llvm::Value* r = (op.from_width == op.to_width)
                            ? v : builder_.CreateSExt(v, int_ty_for_width(op.to_width));
                        return emit_typed_scalar(raw_shape_id_for_width(op.to_width), r);
                    }
                    case K::ZExt: {
                        llvm::Value* v = emit_read_slot_scalar(op.src, int_ty_for_width(op.from_width));
                        llvm::Value* r = (op.from_width == op.to_width)
                            ? v : builder_.CreateZExt(v, int_ty_for_width(op.to_width));
                        return emit_typed_scalar(raw_shape_id_for_width(op.to_width), r);
                    }
                    case K::Trunc: {
                        llvm::Value* v = emit_read_slot_scalar(op.src, int_ty_for_width(op.from_width));
                        llvm::Value* r = (op.from_width == op.to_width)
                            ? v : builder_.CreateTrunc(v, int_ty_for_width(op.to_width));
                        return emit_typed_scalar(raw_shape_id_for_width(op.to_width), r);
                    }
                    case K::FPExt: {
                        llvm::Value* v = emit_read_slot_scalar(op.src, f32_ty_);
                        return emit_typed_scalar(Analysis::SH_RAW8, builder_.CreateFPExt(v, f64_ty_));
                    }
                    case K::FPTrunc: {
                        llvm::Value* v = emit_read_slot_scalar(op.src, f64_ty_);
                        return emit_typed_scalar(Analysis::SH_RAW4, builder_.CreateFPTrunc(v, f32_ty_));
                    }
                    case K::SIToFP: {
                        llvm::Value* v = emit_read_slot_scalar(op.src, int_ty_for_width(op.from_width));
                        return emit_typed_scalar(
                            raw_shape_id_for_width(op.to_width),
                            builder_.CreateSIToFP(v, float_ty_for_width(op.to_width)));
                    }
                    case K::UIToFP: {
                        llvm::Value* v = emit_read_slot_scalar(op.src, int_ty_for_width(op.from_width));
                        return emit_typed_scalar(
                            raw_shape_id_for_width(op.to_width),
                            builder_.CreateUIToFP(v, float_ty_for_width(op.to_width)));
                    }
                    case K::FPToSI: {
                        llvm::Value* v = emit_read_slot_scalar(op.src, float_ty_for_width(op.from_width));
                        return emit_typed_scalar(
                            raw_shape_id_for_width(op.to_width),
                            builder_.CreateFPToSI(v, int_ty_for_width(op.to_width)));
                    }
                    case K::FPToUI: {
                        llvm::Value* v = emit_read_slot_scalar(op.src, float_ty_for_width(op.from_width));
                        return emit_typed_scalar(
                            raw_shape_id_for_width(op.to_width),
                            builder_.CreateFPToUI(v, int_ty_for_width(op.to_width)));
                    }
                }
                throw std::runtime_error("LlvmBackend: unknown CastKind");
            },
            [&](const Ast::AstCmpOp& op) -> LoweredVal {
                using K = Ast::CmpKind;
                llvm::Value* cmp_i1 = nullptr;
                if (op.op == K::EqBytes &&
                    op.width != 1 && op.width != 2 && op.width != 4 && op.width != 8) {
                    llvm::Value* lp = emit_read_slot_data_ptr(op.lhs);
                    llvm::Value* rp = emit_read_slot_data_ptr(op.rhs);
                    llvm::Value* mc = builder_.CreateCall(
                        rt_fn("memcmp", i32_ty_, {ptr_ty_, ptr_ty_, i64_ty_}),
                        {lp, rp, llvm::ConstantInt::get(i64_ty_, op.width)});
                    cmp_i1 = builder_.CreateICmpEQ(mc, llvm::ConstantInt::get(i32_ty_, 0));
                } else if (op.op == K::FEq || op.op == K::FLt || op.op == K::FLe) {
                    llvm::Type* fty = float_ty_for_width(op.width);
                    llvm::Value* a = emit_read_slot_scalar(op.lhs, fty);
                    llvm::Value* b = emit_read_slot_scalar(op.rhs, fty);
                    if (op.op == K::FEq) cmp_i1 = builder_.CreateFCmpOEQ(a, b);
                    else if (op.op == K::FLt) cmp_i1 = builder_.CreateFCmpOLT(a, b);
                    else cmp_i1 = builder_.CreateFCmpOLE(a, b);
                } else {
                    llvm::IntegerType* ity = int_ty_for_width(op.width);
                    llvm::Value* a = emit_read_slot_scalar(op.lhs, ity);
                    llvm::Value* b = emit_read_slot_scalar(op.rhs, ity);
                    switch (op.op) {
                        case K::EqBytes: cmp_i1 = builder_.CreateICmpEQ(a, b); break;
                        case K::SLt:     cmp_i1 = builder_.CreateICmpSLT(a, b); break;
                        case K::ULt:     cmp_i1 = builder_.CreateICmpULT(a, b); break;
                        case K::SLe:     cmp_i1 = builder_.CreateICmpSLE(a, b); break;
                        case K::ULe:     cmp_i1 = builder_.CreateICmpULE(a, b); break;
                        default: break;
                    }
                }
                return emit_typed_scalar(Analysis::SH_RAW1, builder_.CreateZExt(cmp_i1, i8_ty_));
            },
            [&](const Ast::AstRuntimeOp&) -> LoweredVal {
                throw std::runtime_error("LlvmBackend: unexpected AstRuntimeOp");
            },
        },
        iv.spec);
}

llvm::Function* HybridLowerer::get_or_emit_intrinsic_fn(const Ast::IntrinsicVal& iv) {
    const std::string spec_key = Ast::intrinsic_spec_key(iv.spec, analysis_.index->symbols_mut());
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
