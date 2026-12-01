#include "../analysis/StaticAnalysis.h"
#include "../ast/Ast.h"

#include <cassert>
#include <iostream>
#include <vector>

using namespace reverSilly::Lang;

int main() {
    if (!Analysis::static_analysis_available()) {
        std::cout << "Souffle smoke test skipped (Souffle disabled build)." << std::endl;
        return 0;
    }

    auto body = Ast::make_symbol_expr("ok");
    auto blk = Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Block,
        std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{body})),
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::RawBytes{1, {0}})),
        });

    Analysis::AnalysisResult res = Analysis::analyze_ast(blk);
    assert(res.available);
    assert(res.is_static_frame(blk.get()));
    assert(res.monomorphic_block_proto(blk.get()).has_value());

    std::cout << "All Souffle smoke tests passed!" << std::endl;
    return 0;
}
