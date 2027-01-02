#include "LlvmLowerer.h"
#include "../ast/AstKey.h"

#if defined(LANG_HAS_LLVM)

#include <functional>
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

bool HybridLowerer::is_pure_scalar_intrinsic(const Ast::IntrinsicVal& iv) noexcept {
    return std::visit(
        Utility::Overloaded{
            [](const Ast::AstIntBinOp&) noexcept { return true; },
            [](const Ast::AstIntUnaryOp&) noexcept { return true; },
            [](const Ast::AstFloatBinOp&) noexcept { return true; },
            [](const Ast::AstCastOp&) noexcept { return true; },
            [](const Ast::AstCmpOp& op) noexcept {
                return op.op != Ast::CmpKind::EqBytes ||
                    op.width == 1 || op.width == 2 || op.width == 4 || op.width == 8;
            },
            [](const Ast::AstRuntimeOp&) noexcept { return false; },
        },
        iv.spec);
}

namespace {

template <typename ReadScalarFn>
std::optional<LoweredVal> emit_scalar_intrinsic_with_reader(
    llvm::IRBuilder<>& builder,
    const std::function<llvm::FunctionCallee(const char*, llvm::Type*, llvm::ArrayRef<llvm::Type*>)>& rt_fn,
    const std::function<llvm::IntegerType*(uint8_t)>& int_ty_for_width,
    const std::function<llvm::Type*(uint8_t)>& float_ty_for_width,
    const std::function<int32_t(uint8_t)>& raw_shape_id_for_width,
    const std::function<LoweredVal(int32_t, llvm::Value*)>& emit_typed_scalar,
    llvm::Type* i8_ty,
    const Ast::IntrinsicVal& iv,
    ReadScalarFn&& read_scalar) {
    auto emit_bin = [&](std::string_view lhs, std::string_view rhs,
                        llvm::Type* arg_ty, llvm::Type* ret_ty,
                        const std::string& fn_name, int32_t ret_shape) -> std::optional<LoweredVal> {
        llvm::Value* a = read_scalar(lhs, arg_ty);
        if (!a) return std::nullopt;
        llvm::Value* b = read_scalar(rhs, arg_ty);
        if (!b) return std::nullopt;
        llvm::Value* res = builder.CreateCall(rt_fn(fn_name.c_str(), ret_ty, {arg_ty, arg_ty}), {a, b});
        return emit_typed_scalar(ret_shape, res);
    };

    return std::visit(
        Utility::Overloaded{
            [&](const Ast::AstIntBinOp& op) -> std::optional<LoweredVal> {
                llvm::Type* ity = int_ty_for_width(op.width);
                return emit_bin(
                    op.lhs, op.rhs, ity, ity, int_bin_bc_name(op.op, op.width), raw_shape_id_for_width(op.width));
            },
            [&](const Ast::AstIntUnaryOp& op) -> std::optional<LoweredVal> {
                llvm::IntegerType* ity = int_ty_for_width(op.width);
                llvm::Value* a = read_scalar(op.src, ity);
                if (!a) return std::nullopt;
                std::string fn = "lang_bc_bitnot_i" + std::to_string(op.width * 8);
                llvm::Value* res = builder.CreateCall(rt_fn(fn.c_str(), ity, {ity}), {a});
                return emit_typed_scalar(raw_shape_id_for_width(op.width), res);
            },
            [&](const Ast::AstFloatBinOp& op) -> std::optional<LoweredVal> {
                llvm::Type* fty = float_ty_for_width(op.width);
                return emit_bin(
                    op.lhs, op.rhs, fty, fty, float_bin_bc_name(op.op, op.width), raw_shape_id_for_width(op.width));
            },
            [&](const Ast::AstCastOp& op) -> std::optional<LoweredVal> {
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
                llvm::Value* v = read_scalar(op.src, src_ty);
                if (!v) return std::nullopt;
                llvm::Value* res = builder.CreateCall(rt_fn(fn.c_str(), dst_ty, {src_ty}), {v});
                return emit_typed_scalar(raw_shape_id_for_width(tw_bytes), res);
            },
            [&](const Ast::AstCmpOp& op) -> std::optional<LoweredVal> {
                using K = Ast::CmpKind;
                if (op.op == K::EqBytes &&
                    op.width != 1 && op.width != 2 && op.width != 4 && op.width != 8) {
                    return std::nullopt;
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
                return emit_bin(op.lhs, op.rhs, arg_ty, i8_ty, fn, Analysis::SH_RAW1);
            },
            [&](const Ast::AstRuntimeOp&) -> std::optional<LoweredVal> {
                return std::nullopt;
            },
        },
        iv.spec);
}

const Ast::Expr* unwrap_break_eval_proto(const Ast::Expr* body) {
    using K = Ast::BuiltinKind;
    const auto* brk = body ? std::get_if<Ast::BuiltinExpr>(&body->node) : nullptr;
    if (!brk || brk->kind != K::Break || brk->args.size() != 1) return nullptr;
    const auto* ev = std::get_if<Ast::BuiltinExpr>(&brk->args[0]->node);
    if (!ev || ev->kind != K::Evaluate || ev->args.size() != 1) return nullptr;
    const auto* pr = std::get_if<Ast::BuiltinExpr>(&ev->args[0]->node);
    if (!pr || pr->kind != K::Proto || pr->args.size() != 1) return nullptr;
    return pr->args[0].get();
}

const Ast::IntrinsicVal* match_direct_eval_proto_intrinsic(const Ast::Expr* body) {
    const Ast::Expr* target = unwrap_break_eval_proto(body);
    const auto* iv_expr = target ? std::get_if<Ast::ValueExpr>(&target->node) : nullptr;
    return iv_expr ? std::get_if<Ast::IntrinsicVal>(&iv_expr->value.data) : nullptr;
}

std::optional<std::string_view> match_eval_proto_trampoline_sym(const Ast::Expr* body) {
    using K = Ast::BuiltinKind;
    const Ast::Expr* target = unwrap_break_eval_proto(body);
    const auto* dr = target ? std::get_if<Ast::BuiltinExpr>(&target->node) : nullptr;
    if (!dr || dr->kind != K::Deref || dr->args.size() != 1) return std::nullopt;
    const auto* fl = std::get_if<Ast::BuiltinExpr>(&dr->args[0]->node);
    if (!fl || fl->kind != K::Field || fl->args.size() != 2) return std::nullopt;
    const auto* th = std::get_if<Ast::BuiltinExpr>(&fl->args[0]->node);
    if (!th || th->kind != K::This || !th->args.empty()) return std::nullopt;
    const auto* sv = std::get_if<Ast::ValueExpr>(&fl->args[1]->node);
    const auto* sym = sv ? std::get_if<Ast::SymbolVal>(&sv->value.data) : nullptr;
    if (!sym) return std::nullopt;
    return std::string_view(sym->name);
}

int32_t expected_raw_shape_for_ty(llvm::Type* ty) {
    if (ty->isIntegerTy(8)) return Analysis::SH_RAW1;
    if (ty->isIntegerTy(16)) return Analysis::SH_RAW2;
    if (ty->isIntegerTy(32) || ty->isFloatTy()) return Analysis::SH_RAW4;
    if (ty->isIntegerTy(64) || ty->isDoubleTy()) return Analysis::SH_RAW8;
    return 0;
}

} // namespace

std::optional<LoweredVal> HybridLowerer::try_emit_direct_intrinsic_block(
    const Ast::BuiltinExpr& b,
    int32_t proto_pid,
    llvm::ArrayRef<LoweredVal> seed_args) {
    if (proto_pid <= 0 || seed_args.size() % 3 != 0) return std::nullopt;
    const size_t num_seeds = seed_args.size() / 3;

    // Collect constant seed keys; bail out if any key is non-constant or duplicated.
    std::unordered_map<std::string_view, size_t> seed_index;
    seed_index.reserve(num_seeds);
    for (size_t i = 0; i < num_seeds; ++i) {
        const auto* sv = std::get_if<Ast::ValueExpr>(&b.args[2 + i * 3]->node);
        const auto* sym = sv ? std::get_if<Ast::SymbolVal>(&sv->value.data) : nullptr;
        if (!sym) return std::nullopt;
        if (!seed_index.emplace(sym->name, i).second) return std::nullopt;
    }

    const Ast::AstValue* av = lookup_proto_val(proto_pid);
    if (!av) return std::nullopt;
    const Ast::IntrinsicVal* iv = std::get_if<Ast::IntrinsicVal>(&av->data);
    if (!iv) {
        const auto* ap = std::get_if<Ast::AstProtoVal>(&av->data);
        if (!ap || !ap->ast) return std::nullopt;
        iv = match_direct_eval_proto_intrinsic(ap->ast.get());
        if (!iv) {
            auto tramp_sym = match_eval_proto_trampoline_sym(ap->ast.get());
            if (!tramp_sym) return std::nullopt;
            auto it = seed_index.find(*tramp_sym);
            if (it == seed_index.end()) return std::nullopt;
            const auto* cv = std::get_if<Ast::ValueExpr>(&b.args[2 + it->second * 3 + 1]->node);
            iv = cv ? std::get_if<Ast::IntrinsicVal>(&cv->value.data) : nullptr;
        }
    }
    if (!iv || !is_pure_scalar_intrinsic(*iv)) return std::nullopt;

    // Validate all required input seeds exist and have statically compatible shapes before emitting IR.
    auto check_seed = [&](std::string_view slot_name, llvm::Type* ty) -> bool {
        auto it = seed_index.find(slot_name);
        if (it == seed_index.end()) return false;
        const int32_t exp_sh = expected_raw_shape_for_ty(ty);
        if (exp_sh == 0) return false;
        const LoweredVal& lv = seed_args[it->second * 3 + 1];
        if (std::holds_alternative<StaticPlace>(lv)) return false;
        if (auto sh = shape_id_of_lowered(lv)) return *sh == exp_sh;
        return std::holds_alternative<DynVal>(lv);
    };
    const bool inputs_ok = std::visit(
        Utility::Overloaded{
            [&](const Ast::AstIntBinOp& op) {
                llvm::Type* ty = int_ty_for_width(op.width);
                return check_seed(op.lhs, ty) && check_seed(op.rhs, ty);
            },
            [&](const Ast::AstIntUnaryOp& op) {
                return check_seed(op.src, int_ty_for_width(op.width));
            },
            [&](const Ast::AstFloatBinOp& op) {
                llvm::Type* ty = float_ty_for_width(op.width);
                return check_seed(op.lhs, ty) && check_seed(op.rhs, ty);
            },
            [&](const Ast::AstCastOp& op) {
                const bool src_fp = (op.op == Ast::CastKind::FPExt || op.op == Ast::CastKind::FPTrunc ||
                                     op.op == Ast::CastKind::FPToSI || op.op == Ast::CastKind::FPToUI);
                const uint8_t fw = (op.op == Ast::CastKind::FPExt) ? 4 :
                                   (op.op == Ast::CastKind::FPTrunc) ? 8 : op.from_width;
                llvm::Type* ty = src_fp ? float_ty_for_width(fw) : static_cast<llvm::Type*>(int_ty_for_width(fw));
                return check_seed(op.src, ty);
            },
            [&](const Ast::AstCmpOp& op) {
                const bool is_fp = (op.op == Ast::CmpKind::FEq || op.op == Ast::CmpKind::FLt || op.op == Ast::CmpKind::FLe);
                llvm::Type* ty = is_fp ? float_ty_for_width(op.width) : static_cast<llvm::Type*>(int_ty_for_width(op.width));
                return check_seed(op.lhs, ty) && check_seed(op.rhs, ty);
            },
            [&](const Ast::AstRuntimeOp&) { return false; },
        },
        iv->spec);
    if (!inputs_ok) return std::nullopt;

    auto read_seed_scalar = [&](std::string_view slot_name, llvm::Type* ty) -> llvm::Value* {
        const LoweredVal& lv = seed_args[seed_index.at(slot_name) * 3 + 1];
        if (const auto* cv = std::get_if<ConstAstVal>(&lv); cv && cv->val) {
            uint32_t cid = intern_const_value(*cv->val);
            return builder_.CreateLoad(ty, emit_const_entry_data_ptr(const_entries_[cid]));
        }
        if (const auto* tv = std::get_if<TypedVal>(&lv)) {
            return builder_.CreateLoad(ty, tv->ptr);
        }
        const auto& dv = std::get<DynVal>(lv);
        const int32_t exp_sh = expected_raw_shape_for_ty(ty);
        llvm::Value* got_sh = builder_.CreateExtractValue(dv.lang_val, {0});
        const BuiltinShapeKind bsk =
            (exp_sh == Analysis::SH_RAW1) ? BuiltinShapeKind::Raw1 :
            (exp_sh == Analysis::SH_RAW2) ? BuiltinShapeKind::Raw2 :
            (exp_sh == Analysis::SH_RAW4) ? BuiltinShapeKind::Raw4 :
                                            BuiltinShapeKind::Raw8;
        llvm::Value* exp_sh_v = emit_builtin_shape_addr_const(bsk);
        llvm::Value* ok = builder_.CreateICmpEQ(got_sh, exp_sh_v, "intr.sh.ok");
        auto* ok_bb = llvm::BasicBlock::Create(ctx_, "intr.ok", current_fn());
        auto* trap_bb = llvm::BasicBlock::Create(ctx_, "intr.trap", current_fn());
        builder_.CreateCondBr(ok, ok_bb, trap_bb);
        builder_.SetInsertPoint(trap_bb);
        builder_.CreateCall(
            rt_fn("lang_rt_trap", void_ty_, {ptr_ty_}),
            {emit_cstr_global("intrinsic: argument shape mismatch", ".intr.err")});
        builder_.CreateUnreachable();
        builder_.SetInsertPoint(ok_bb);
        return emit_read_scalar(dv.lang_val, ty);
    };

    return emit_scalar_intrinsic_with_reader(
        builder_,
        [&](const char* n, llvm::Type* r, llvm::ArrayRef<llvm::Type*> ps) { return rt_fn(n, r, ps); },
        [&](uint8_t w) { return int_ty_for_width(w); },
        [&](uint8_t w) { return float_ty_for_width(w); },
        [&](uint8_t w) { return raw_shape_id_for_width(w); },
        [&](int32_t sh, llvm::Value* v) { return emit_typed_scalar(sh, v); },
        i8_ty_,
        *iv,
        read_seed_scalar);
}

LoweredVal HybridLowerer::emit_intrinsic_body(const Ast::IntrinsicVal& iv) {
    if (auto scalar = emit_scalar_intrinsic_with_reader(
            builder_,
            [&](const char* n, llvm::Type* r, llvm::ArrayRef<llvm::Type*> ps) { return rt_fn(n, r, ps); },
            [&](uint8_t w) { return int_ty_for_width(w); },
            [&](uint8_t w) { return float_ty_for_width(w); },
            [&](uint8_t w) { return raw_shape_id_for_width(w); },
            [&](int32_t sh, llvm::Value* v) { return emit_typed_scalar(sh, v); },
            i8_ty_,
            iv,
            [&](std::string_view slot, llvm::Type* ty) { return emit_read_slot_scalar(slot, ty); })) {
        return *scalar;
    }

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
            [&](const Ast::AstCmpOp& op) -> LoweredVal {
                llvm::Value* lp = emit_read_slot_data_ptr(op.lhs);
                llvm::Value* rp = emit_read_slot_data_ptr(op.rhs);
                llvm::Value* r = builder_.CreateCall(
                    rt_fn("lang_bc_eq_bytes", i8_ty_, {ptr_ty_, ptr_ty_, i64_ty_}),
                    {lp, rp, llvm::ConstantInt::get(i64_ty_, op.width)});
                return emit_typed_scalar(Analysis::SH_RAW1, r);
            },
            [&](const Ast::AstIntBinOp&) -> LoweredVal {
                throw std::runtime_error("LlvmBackend: unreachable scalar AstIntBinOp");
            },
            [&](const Ast::AstIntUnaryOp&) -> LoweredVal {
                throw std::runtime_error("LlvmBackend: unreachable scalar AstIntUnaryOp");
            },
            [&](const Ast::AstFloatBinOp&) -> LoweredVal {
                throw std::runtime_error("LlvmBackend: unreachable scalar AstFloatBinOp");
            },
            [&](const Ast::AstCastOp&) -> LoweredVal {
                throw std::runtime_error("LlvmBackend: unreachable scalar AstCastOp");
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
