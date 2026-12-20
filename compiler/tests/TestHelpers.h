#pragma once

#include "../ast/Ast.h"

#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace reverSilly::Lang::TestHelpers {

inline Ast::ExprPtr make_raw1(uint8_t v) {
    return Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::RawBytes{1, {v}}));
}

inline Ast::ExprPtr make_raw8(uint64_t v) {
    Ast::RawBytes rb{8, std::vector<uint8_t>(8)};
    std::memcpy(rb.bytes.data(), &v, 8);
    return Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(std::move(rb)));
}

inline Ast::ExprPtr make_this() {
    return Ast::make_expr<Ast::BuiltinExpr>(Ast::BuiltinKind::This, std::vector<Ast::ExprPtr>{});
}

inline Ast::ExprPtr make_this_field(std::string name) {
    return Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Field,
        std::vector<Ast::ExprPtr>{make_this(), Ast::make_symbol_expr(std::move(name))});
}

inline Ast::ExprPtr make_deref(Ast::ExprPtr expr) {
    return Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Deref, std::vector<Ast::ExprPtr>{std::move(expr)});
}

inline Ast::ExprPtr make_deref_field(std::string name) {
    return make_deref(make_this_field(std::move(name)));
}

inline Ast::ExprPtr make_bind(std::string name, Ast::ExprPtr val, uint8_t is_mut = 0) {
    auto alloc = Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::AllocateVal,
        std::vector<Ast::ExprPtr>{std::move(val), make_raw1(is_mut)});
    return Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Bind,
        std::vector<Ast::ExprPtr>{Ast::make_symbol_expr(std::move(name)), std::move(alloc)});
}

inline Ast::ExprPtr make_block(Ast::ExprPtr body, uint8_t is_coro = 0) {
    return Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Block,
        std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::BuiltinExpr>(Ast::BuiltinKind::Proto, std::vector<Ast::ExprPtr>{Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{std::move(body)}))}),
            make_raw1(is_coro),
        });
}

inline Ast::ExprPtr make_break(Ast::ExprPtr val) {
    return Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Break, std::vector<Ast::ExprPtr>{std::move(val)});
}

inline std::string extract_fn_ir(const std::string& ir_text, std::string_view fn_sig) {
    size_t pos = ir_text.find(fn_sig);
    assert(pos != std::string::npos);
    size_t end = ir_text.find("\n}", pos);
    assert(end != std::string::npos);
    return ir_text.substr(pos, end - pos + 2);
}

inline void assert_no_slow_path_block_or_bind(const std::string& ir) {
    assert(ir.find("call %LangVal @lang_rt_block") == std::string::npos);
    assert(ir.find("call %LangVal @lang_rt_bind") == std::string::npos);
}

template <typename Fn>
inline void expect_throws(Fn&& fn, const char* label) {
    bool threw = false;
    try {
        fn();
    } catch (const std::runtime_error&) {
        threw = true;
    }
    if (!threw) {
        std::cerr << "FAIL: expected std::runtime_error for " << label << "\n";
        std::abort();
    }
}

} // namespace reverSilly::Lang::TestHelpers
