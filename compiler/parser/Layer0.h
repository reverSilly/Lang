#pragma once

#include "../ast/Ast.h"
#include "Peg.h"

#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace reverSilly::Lang::Parser {

struct BuiltinSpec {
    Ast::BuiltinKind kind;
    size_t arity;             // fixed arity (or minimum arity when variadic_step > 0)
    size_t variadic_step = 0; // 0 = exact arity; >0 = arity + k * variadic_step

    constexpr bool accepts_arity(size_t n) const noexcept {
        if (variadic_step == 0) return n == arity;
        return n >= arity && ((n - arity) % variadic_step == 0);
    }
};

const std::unordered_map<std::string_view, BuiltinSpec>& builtin_table();
std::string unescape_word(std::string_view raw);

// Unified extensible Frontend:
// Layer 0 has 5 hardcoded symbols (\, !...!, #, (,), ;) and 20 symmetric Core builtins.
class Frontend {
public:
    Peg::Grammar grammar;
    Peg::Evaluator<Ast::ExprPtr> evaluator;

    using PostfixFolder = std::function<Ast::ExprPtr(
        Ast::ExprPtr, const Peg::Evaluator<Ast::ExprPtr>::Context&, const Peg::SyntaxNode&)>;
    std::vector<PostfixFolder> postfix_folders;

    Frontend();

    Ast::ExprPtr parse(std::string_view source) const;
    Peg::RuleId register_postfix(std::string_view rule_name, Peg::PegExprPtr expr, PostfixFolder folder);

private:
    void register_layer0();
};

} // namespace reverSilly::Lang::Parser
