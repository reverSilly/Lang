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
    auto emit_bin_scalar_bc = [&](std::string_view lhs, std::string_view rhs,
                                  llvm::Type* arg_ty, llvm::Type* ret_ty,
                                  const std::string& fn_name, int32_t ret_shape) -> LoweredVal {
        llvm::Value* a = emit_read_slot_scalar(lhs, arg_ty);
        llvm::Value* b = emit_read_slot_scalar(rhs, arg_ty);
        llvm::Value* res = builder_.CreateCall(rt_fn(fn_name.c_str(), ret_ty, {arg_ty, arg_ty}), {a, b});
        return emit_typed_scalar(ret_shape, res);
    };
    auto try_static_raw_bytes_slot = [&](std::string_view slot_name)
        -> std::optional<std::pair<llvm::Value*, uint64_t>> {
        if (auto sp = find_current_intrinsic_slot(slot_name)) {
            const Ast::AstShape* sh = analysis_.shape_layout(sp->target_shape_id);
            if (sh && sh->fields.empty() && sh->align == 1) {
                return std::pair{emit_static_place_ptr(*sp), sh->size};
            }
        }
        return std::nullopt;
    };

    return std::visit(
        Utility::Overloaded{
            [&](const Ast::AstIntBinOp& op) -> LoweredVal {
                llvm::Type* ity = int_ty_for_width(op.width);
                return emit_bin_scalar_bc(
                    op.lhs, op.rhs, ity, ity, int_bin_bc_name(op.op, op.width), raw_shape_id_for_width(op.width));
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
                return emit_bin_scalar_bc(
                    op.lhs, op.rhs, fty, fty, float_bin_bc_name(op.op, op.width), raw_shape_id_for_width(op.width));
            },
            [&](const Ast::AstCastOp& op) -> LoweredVal {
                using K = Ast::CastKind;
                const char* prefix = nullptr;
                bool src_fp = false, dst_fp = false;
                uint8_t fw_bytes = op.from_width, tw_bytes = op.to_width;
                switch (op.op) {
                    case K::SExt:    prefix = "sext";    break;
                    case K::ZExt:    prefix = "zext";    break;
                    case K::Trunc:   prefix = "trunc";   break;
                    case K::FPExt:   prefix = "fpext";   src_fp = dst_fp = true; fw_bytes = 4; tw_bytes = 8; break;
                    case K::FPTrunc: prefix = "fptrunc"; src_fp = dst_fp = true; fw_bytes = 8; tw_bytes = 4; break;
                    case K::SIToFP:  prefix = "sitofp";  dst_fp = true; break;
                    case K::UIToFP:  prefix = "uitofp";  dst_fp = true; break;
                    case K::FPToSI:  prefix = "fptosi";  src_fp = true; break;
                    case K::FPToUI:  prefix = "fptoui";  src_fp = true; break;
                }
                if (!prefix) throw std::runtime_error("LlvmBackend: unknown CastKind");
                llvm::Type* src_ty = src_fp ? float_ty_for_width(fw_bytes) : static_cast<llvm::Type*>(int_ty_for_width(fw_bytes));
                llvm::Type* dst_ty = dst_fp ? float_ty_for_width(tw_bytes) : static_cast<llvm::Type*>(int_ty_for_width(tw_bytes));
                std::string fn = std::string("lang_bc_") + prefix + (src_fp ? "_f" : "_i")
                    + std::to_string(fw_bytes * 8) + (dst_fp ? "_to_f" : "_to_i") + std::to_string(tw_bytes * 8);
                llvm::Value* v = emit_read_slot_scalar(op.src, src_ty);
                llvm::Value* res = builder_.CreateCall(rt_fn(fn.c_str(), dst_ty, {src_ty}), {v});
                return emit_typed_scalar(raw_shape_id_for_width(tw_bytes), res);
            },
            [&](const Ast::AstCmpOp& op) -> LoweredVal {
                using K = Ast::CmpKind;
                if (op.op == K::EqBytes &&
                    op.width != 1 && op.width != 2 && op.width != 4 && op.width != 8) {
                    llvm::Value* lp = emit_read_slot_data_ptr(op.lhs);
                    llvm::Value* rp = emit_read_slot_data_ptr(op.rhs);
                    llvm::Value* r = builder_.CreateCall(
                        rt_fn("lang_bc_eq_bytes", i8_ty_, {ptr_ty_, ptr_ty_, i64_ty_}),
                        {lp, rp, llvm::ConstantInt::get(i64_ty_, op.width)});
                    return emit_typed_scalar(Analysis::SH_RAW1, r);
                }
                const bool is_fp = (op.op == K::FEq || op.op == K::FLt || op.op == K::FLe);
                const char* nm = nullptr;
                switch (op.op) {
                    case K::EqBytes: nm = "eq";  break;
                    case K::SLt:     nm = "slt"; break;
                    case K::ULt:     nm = "ult"; break;
                    case K::SLe:     nm = "sle"; break;
                    case K::ULe:     nm = "ule"; break;
                    case K::FEq:     nm = "feq"; break;
                    case K::FLt:     nm = "flt"; break;
                    case K::FLe:     nm = "fle"; break;
                }
                llvm::Type* arg_ty = is_fp ? float_ty_for_width(op.width) : static_cast<llvm::Type*>(int_ty_for_width(op.width));
                std::string fn = std::string("lang_bc_") + nm + (is_fp ? "_f" : "_i") + std::to_string(op.width * 8);
                return emit_bin_scalar_bc(op.lhs, op.rhs, arg_ty, i8_ty_, fn, Analysis::SH_RAW1);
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
                        if (auto raw = try_static_raw_bytes_slot("bytes")) {
                            llvm::Value* sym = builder_.CreateCall(
                                rt_fn("lang_rt_intern_sym", i64_ty_, {ptr_ty_, ptr_ty_, i64_ty_}),
                                {rt_ctx_arg(), raw->first, llvm::ConstantInt::get(i64_ty_, raw->second)});
                            return emit_typed_scalar(Analysis::SH_SYMBOL, sym);
                        }
                        llvm::Value* sym = builder_.CreateCall(
                            rt_fn("lang_rt_symbol_intern_bytes", i64_ty_, {ptr_ty_, lang_val_ty_}),
                            {rt_ctx_arg(), emit_read_slot_dyn_val("bytes")});
                        return emit_typed_scalar(Analysis::SH_SYMBOL, sym);
                    }
                    case K::BytesAt: {
                        llvm::Value* idx = emit_read_slot_scalar("index", i64_ty_);
                        if (auto raw = try_static_raw_bytes_slot("bytes")) {
                            llvm::Value* r = builder_.CreateCall(
                                rt_fn("lang_bc_bytes_at", i8_ty_, {ptr_ty_, i64_ty_, i64_ty_}),
                                {raw->first, llvm::ConstantInt::get(i64_ty_, raw->second), idx});
                            return emit_typed_scalar(Analysis::SH_RAW1, r);
                        }
                        llvm::Value* bv = emit_read_slot_dyn_val("bytes");
                        llvm::Value* r = builder_.CreateCall(
                            rt_fn("lang_bc_bytes_at_val", i8_ty_, {i64_ty_, ptr_ty_, i64_ty_}),
                            {builder_.CreateExtractValue(bv, {0}), builder_.CreateExtractValue(bv, {1}), idx});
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
                    case K::CliArgCount: {
                        llvm::Value* r = builder_.CreateCall(
                            rt_fn("lang_rt_cli_arg_count", i64_ty_, {ptr_ty_}),
                            {rt_ctx_arg()});
                        return emit_typed_scalar(Analysis::SH_RAW8, r);
                    }
                    case K::CliArgAt: {
                        llvm::Value* idx = emit_read_slot_scalar("index", i64_ty_);
                        ++fn_ctx_.scratch_ops_counter;
                        return DynVal{builder_.CreateCall(
                            rt_fn("lang_rt_cli_arg_at", lang_val_ty_, {ptr_ty_, i64_ty_}),
                            {rt_ctx_arg(), idx})};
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
