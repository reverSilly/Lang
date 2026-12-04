#include "../analysis/StaticAnalysis.h"
#include "../ast/Ast.h"
#include "../ast/AstPrinter.h"

#include <cassert>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

using namespace reverSilly::Lang;

namespace {

Ast::ExprPtr make_raw1(uint8_t v) {
    return Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::RawBytes{1, {v}}));
}

Ast::ExprPtr make_raw8(uint64_t v) {
    Ast::RawBytes rb{8, std::vector<uint8_t>(8)};
    std::memcpy(rb.bytes.data(), &v, 8);
    return Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(std::move(rb)));
}

Ast::ExprPtr make_bind_val(std::string name, Ast::ExprPtr val_expr, uint8_t is_mut = 0) {
    auto alloc = Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::AllocateVal, std::vector<Ast::ExprPtr>{std::move(val_expr), make_raw1(is_mut)});
    return Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Bind, std::vector<Ast::ExprPtr>{Ast::make_symbol_expr(std::move(name)), std::move(alloc)});
}

Ast::ExprPtr make_this_field(std::string name) {
    return Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Field,
        std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::BuiltinExpr>(Ast::BuiltinKind::This, std::vector<Ast::ExprPtr>{}),
            Ast::make_symbol_expr(std::move(name)),
        });
}

void test_fact_extractor_and_static_frame() {
    // Pure static #block:
    //   #bind(a, #allocate_val(raw8(10), F)) ;
    //   #bind(b, #allocate_val(raw8(32), F)) ;
    //   #break(#evaluate(add_int))
    auto add_proto = Ast::make_expr<Ast::ValueExpr>(
        Ast::AstValue(Ast::IntrinsicVal{Ast::AstIntBinOp{Ast::IntBinKind::Add, 8, "a", "b"}}));
    auto eval_add = Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Evaluate, std::vector<Ast::ExprPtr>{add_proto});
    auto blk_body = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        make_bind_val("a", make_raw8(10)),
        make_bind_val("b", make_raw8(32)),
        Ast::make_expr<Ast::BuiltinExpr>(Ast::BuiltinKind::Break, std::vector<Ast::ExprPtr>{eval_add}),
    });
    auto blk = Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Block,
        std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{blk_body})),
            make_raw1(0),
        });

    // 1. FactExtractor always works (even when Souffle is disabled)
    Analysis::ExtractedFacts facts = Analysis::extract_facts(blk);
    assert(facts.total_block_sites == 1);
    assert(facts.total_eval_sites == 1);
    assert(facts.is_ast_proto.size() == 2); // root 0 + blk_body 1
    assert(facts.index->expr_id(blk.get()).has_value());
    assert(facts.index->expr_id(eval_add.get()).has_value());

    // 2. Full Souffle analysis
    Analysis::AnalysisResult res = Analysis::analyze_ast(blk);
    assert(res.stats.total_block_sites == 1);
    assert(res.stats.total_eval_sites == 1);

    if (!Analysis::static_analysis_available()) {
        assert(!res.available);
        assert(!res.is_static_frame(blk.get()));
        return;
    }

    assert(res.available);
    assert(res.is_static_frame(blk.get()));
    assert(res.monomorphic_block_proto(blk.get()).has_value());
    assert(res.monomorphic_eval_proto(eval_add.get()).has_value());
    assert(res.expr_static_shape(eval_add.get()) == Analysis::SH_RAW8);

    // Verify integration with Ast::to_text annotation hook
    Ast::AstPrintOptions opts;
    opts.annotate_expr = [&](const Ast::Expr* e) { return res.describe_expr(e); };
    std::string annotated = Ast::to_text(blk, opts);
    assert(annotated.find("StaticFrame") != std::string::npos);
    assert(annotated.find("MonoEval(") != std::string::npos);
}

void test_escaping_frame_and_dynamic_field_rejected() {
    // 1. Escaping frame: #block(^( #break(#this) ), F) -> StaticFrame under Phase B
    auto esc_body = Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Break,
        std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::BuiltinExpr>(Ast::BuiltinKind::This, std::vector<Ast::ExprPtr>{}),
        });
    auto esc_blk = Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Block,
        std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{esc_body})),
            make_raw1(0),
        });

    // 2. Coro-op frame: #block(^( #field(#this, #deref(#in)) ), F) -> NOT StaticFrame
    auto dyn_key = Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Deref,
        std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::BuiltinExpr>(Ast::BuiltinKind::In, std::vector<Ast::ExprPtr>{}),
        });
    auto dyn_body = Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Field,
        std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::BuiltinExpr>(Ast::BuiltinKind::This, std::vector<Ast::ExprPtr>{}),
            dyn_key,
        });
    auto dyn_blk = Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Block,
        std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{dyn_body})),
            make_raw1(0),
        });

    auto root = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{esc_blk, dyn_blk});
    Analysis::AnalysisResult res = Analysis::analyze_ast(root);
    if (!Analysis::static_analysis_available()) return;

    // Phase B: bare #this is a non-owning fatptr backed by the static frame's ShapeLayout,
    // so #break(#this) is a valid StaticFrame; dyn_blk uses #in (coro op), so it is rejected.
    assert(res.is_static_frame(esc_blk.get()));
    assert(!res.is_static_frame(dyn_blk.get()));
}

void test_nested_struct_field_projection_and_parent_frame() {
    // Simulates the real Layer 1 pattern:
    //   #bind(iops, #allocate_val(struct { eq = intrinsic eq_bytes(8) }, F)) ;
    //   #block(^(
    //     #bind(a, #allocate_val(raw8(1), F)) ;
    //     #bind(b, #allocate_val(raw8(1), F)) ;
    //     #break(#evaluate(#deref(#field(#field(#deref(#field(#this, __parent)), iops), eq))))
    //   ), F, __parent, #this, F)
    Ast::StructVal iops_sv;
    iops_sv.size = 8;
    iops_sv.align = 8;
    iops_sv.fields.push_back(Ast::AstStructField{
        "eq", 0,
        Ast::AstValue(Ast::IntrinsicVal{Ast::AstCmpOp{Ast::CmpKind::EqBytes, 8, "a", "b"}}),
        0,
    });

    auto parent_ptr = Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Deref,
        std::vector<Ast::ExprPtr>{make_this_field("__parent")});
    auto parent_iops = Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Field,
        std::vector<Ast::ExprPtr>{parent_ptr, Ast::make_symbol_expr("iops")});
    auto eq_field = Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Field, std::vector<Ast::ExprPtr>{parent_iops, Ast::make_symbol_expr("eq")});
    auto eval_eq = Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Evaluate,
        std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::BuiltinExpr>(Ast::BuiltinKind::Deref, std::vector<Ast::ExprPtr>{eq_field}),
        });

    auto child_body = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        make_bind_val("a", make_raw8(1)),
        make_bind_val("b", make_raw8(1)),
        Ast::make_expr<Ast::BuiltinExpr>(Ast::BuiltinKind::Break, std::vector<Ast::ExprPtr>{eval_eq}),
    });
    auto child_blk = Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Block,
        std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{child_body})),
            make_raw1(0),
            Ast::make_symbol_expr("__parent"),
            Ast::make_expr<Ast::BuiltinExpr>(Ast::BuiltinKind::This, std::vector<Ast::ExprPtr>{}),
            make_raw1(0),
        });

    auto root = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        make_bind_val("iops", Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(std::move(iops_sv)))),
        child_blk,
    });

    Analysis::AnalysisResult res = Analysis::analyze_ast(root);
    if (!Analysis::static_analysis_available()) return;

    assert(res.is_static_frame(child_blk.get()));
    assert(res.monomorphic_eval_proto(eval_eq.get()).has_value());
    assert(res.expr_static_shape(eval_eq.get()) == Analysis::SH_RAW1);
}

void test_shape_val_bridge_and_write_shape_invariance() {
    // Mutable slot x: #bind(x, #allocate_val(raw8(0), T)) ; #write(#field(#this, x), raw8(1)) ; #shape(#deref(#field(#this, x)))
    auto deref_x = Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Deref, std::vector<Ast::ExprPtr>{make_this_field("x")});
    auto shape_x = Ast::make_expr<Ast::BuiltinExpr>(
        Ast::BuiltinKind::Shape, std::vector<Ast::ExprPtr>{deref_x});
    auto root = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        make_bind_val("x", make_raw8(0), /*is_mut=*/1),
        Ast::make_expr<Ast::BuiltinExpr>(
            Ast::BuiltinKind::Write, std::vector<Ast::ExprPtr>{make_this_field("x"), make_raw8(1)}),
        shape_x,
    });

    Analysis::AnalysisResult res = Analysis::analyze_ast(root);
    if (!Analysis::static_analysis_available()) return;

    // Even after #write mutation, x's static layout shape remains SH_RAW8, and #shape(x) resolves to SH_RAW8.
    assert(res.expr_static_shape(deref_x.get()) == Analysis::SH_RAW8);
    assert(res.expr_static_shape(shape_x.get()) == Analysis::SH_POINTER);
    assert(res.expr_const_shape_val(shape_x.get()) == Analysis::SH_RAW8);
}

} // namespace


void test_shape_interner_unification_and_layout() {
    // Verify ShapeVal of Pointer (even with permuted field order) deduplicates to SH_POINTER (7)
    // and custom struct shapes can be looked up via AnalysisResult::shape_layout(shape_id).
    Ast::AstShape unit{0, 1, {}};
    Ast::AstShape raw1{1, 1, {}};
    Ast::AstShape raw8{8, 8, {}};

    Ast::AstShape ptr_permuted{
        24, 8,
        {
            Ast::AstField{"__ptr_tag", 17, unit, 0},
            Ast::AstField{"mutability", 16, raw1, 0},
            Ast::AstField{"shape_ptr", 8, raw8, 0},
            Ast::AstField{"addr", 0, raw8, 0},
        }
    };

    Ast::AstShape vec2_shape{
        16, 8,
        {
            Ast::AstField{"x", 0, raw8, 1},
            Ast::AstField{"y", 8, raw8, 1},
        }
    };

    Ast::ShapeInterner interner;
    assert(interner.intern(ptr_permuted) == Ast::SH_POINTER);
    const Ast::AstShape* ptr_lay = interner.layout(Ast::SH_POINTER);
    assert(ptr_lay != nullptr && ptr_lay->size == 24 && ptr_lay->align == 8 && ptr_lay->fields.size() == 4);

    int32_t vec2_id = interner.intern(vec2_shape);
    assert(vec2_id == 10); // 1..9 built-ins, first custom = 10
    const Ast::AstShape* vec2_lay = interner.layout(vec2_id);
    assert(vec2_lay != nullptr && vec2_lay->size == 16 && vec2_lay->align == 8 && vec2_lay->fields.size() == 2);

    // Root-level #block directly (tests 1-based ExprId: root #block must NOT collide with root FrameId=0!)
    using K = Ast::BuiltinKind;
    auto alloc_p = Ast::make_expr<Ast::BuiltinExpr>(
        K::Allocate, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::ShapeVal{ptr_permuted})),
            make_raw1(1),
        });
    auto bind_p = Ast::make_expr<Ast::BuiltinExpr>(
        K::Bind, std::vector<Ast::ExprPtr>{Ast::make_symbol_expr("p"), alloc_p});
    auto write_p = Ast::make_expr<Ast::BuiltinExpr>(
        K::Write, std::vector<Ast::ExprPtr>{
            make_this_field("p"),
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::ShapeVal{raw8})),
        });
    auto alloc_v = Ast::make_expr<Ast::BuiltinExpr>(
        K::Allocate, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::ShapeVal{vec2_shape})),
            make_raw1(1),
        });
    auto bind_v = Ast::make_expr<Ast::BuiltinExpr>(
        K::Bind, std::vector<Ast::ExprPtr>{Ast::make_symbol_expr("v"), alloc_v});
    auto deref_v = Ast::make_expr<Ast::BuiltinExpr>(
        K::Deref, std::vector<Ast::ExprPtr>{make_this_field("v")});

    auto brk_v = Ast::make_expr<Ast::BuiltinExpr>(K::Break, std::vector<Ast::ExprPtr>{deref_v});
    auto body = Ast::make_expr<Ast::SequenceExpr>(
        std::vector<Ast::ExprPtr>{bind_p, write_p, bind_v, brk_v});
    auto root_block = Ast::make_expr<Ast::BuiltinExpr>(
        K::Block, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{body})),
            make_raw1(0),
        });

    auto res = Analysis::analyze_ast(root_block);
    assert(res.index->expr_id(root_block.get()).value_or(0) >= 1); // 1-based ExprId
    if (!res.available) return;

    assert(res.is_static_frame(root_block.get()));
    auto blk_sh = res.expr_static_shape(root_block.get());
    assert(blk_sh.has_value() && *blk_sh == Ast::SH_POINTER);
    auto v_sh = res.expr_static_shape(deref_v.get());
    assert(v_sh.has_value());
    const Ast::AstShape* v_layout = res.shape_layout(*v_sh);
    assert(v_layout != nullptr && v_layout->size == 16 && v_layout->align == 8 && v_layout->fields.size() == 2);
}


void test_branch_static_slot_and_parent_disqualification() {
    using K = Ast::BuiltinKind;

    // 1. Indirect monomorphic #branch + expr_static_frame + expr_static_slot:
    auto then_p = Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{make_raw8(1)}));
    auto else_p = Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{make_raw8(2)}));
    auto this_expr = Ast::make_expr<Ast::BuiltinExpr>(K::This, std::vector<Ast::ExprPtr>{});
    auto x_field = Ast::make_expr<Ast::BuiltinExpr>(
        K::Field, std::vector<Ast::ExprPtr>{this_expr, Ast::make_symbol_expr("x")});
    auto br_expr = Ast::make_expr<Ast::BuiltinExpr>(
        K::Branch, std::vector<Ast::ExprPtr>{
            make_raw1(1),
            Ast::make_expr<Ast::BuiltinExpr>(K::Deref, std::vector<Ast::ExprPtr>{make_this_field("then_fn")}),
            Ast::make_expr<Ast::BuiltinExpr>(K::Deref, std::vector<Ast::ExprPtr>{make_this_field("else_fn")}),
        });
    auto br_body = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        make_bind_val("then_fn", then_p),
        make_bind_val("else_fn", else_p),
        make_bind_val("x", make_raw8(10)),
        br_expr,
        Ast::make_expr<Ast::BuiltinExpr>(K::Break, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::BuiltinExpr>(K::Deref, std::vector<Ast::ExprPtr>{x_field}),
        }),
    });
    auto br_blk = Ast::make_expr<Ast::BuiltinExpr>(
        K::Block, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{br_body})),
            make_raw1(0),
        });

    // 2. Parent frame disqualification: outer #block contains an inner #block using #touch
    auto inner_esc_body = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        Ast::make_expr<Ast::BuiltinExpr>(K::Touch, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::BuiltinExpr>(K::This, std::vector<Ast::ExprPtr>{}),
        }),
        Ast::make_expr<Ast::BuiltinExpr>(K::Break, std::vector<Ast::ExprPtr>{make_raw8(0)}),
    });
    auto inner_esc_blk = Ast::make_expr<Ast::BuiltinExpr>(
        K::Block, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{inner_esc_body})),
            make_raw1(0),
        });
    auto outer_body = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        make_bind_val("outer_v", make_raw8(99)),
        inner_esc_blk,
        Ast::make_expr<Ast::BuiltinExpr>(K::Break, std::vector<Ast::ExprPtr>{make_raw8(0)}),
    });
    auto outer_blk = Ast::make_expr<Ast::BuiltinExpr>(
        K::Block, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{outer_body})),
            make_raw1(0),
        });

    auto root = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{br_blk, outer_blk});
    auto res = Analysis::analyze_ast(root);
    if (!res.available) return;

    assert(res.is_static_frame(br_blk.get()));
    auto br_t = res.monomorphic_branch_proto(br_expr.get(), 1);
    auto br_e = res.monomorphic_branch_proto(br_expr.get(), 2);
    assert(br_t.has_value() && br_e.has_value() && *br_t != *br_e);

    int32_t br_blk_id = *res.index->expr_id(br_blk.get());
    assert(res.expr_static_frame(this_expr.get()) == br_blk_id);
    auto slot_info = res.expr_static_slot(x_field.get());
    assert(slot_info.has_value());
    assert(slot_info->first == br_blk_id);
    assert(res.index->sym_name(slot_info->second) == "x");

    // RFC-002: inner_esc_blk uses #touch -> inner is dynamic, but outer_blk STAYS a StaticFrame!
    assert(!res.is_static_frame(inner_esc_blk.get()));
    assert(res.is_static_frame(outer_blk.get()));

    // RFC-002 cross-frame #drop guard: dynamic child calling #drop on parent slot disqualifies outer_drop_blk.
    auto inner_drop_body = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        Ast::make_expr<Ast::BuiltinExpr>(K::Touch, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::BuiltinExpr>(K::This, std::vector<Ast::ExprPtr>{}),
        }),
        Ast::make_expr<Ast::BuiltinExpr>(K::Drop, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::BuiltinExpr>(K::Field, std::vector<Ast::ExprPtr>{
                Ast::make_expr<Ast::BuiltinExpr>(K::Caller, std::vector<Ast::ExprPtr>{
                    Ast::make_expr<Ast::BuiltinExpr>(K::This, std::vector<Ast::ExprPtr>{}),
                }),
                Ast::make_symbol_expr("v"),
            }),
        }),
        Ast::make_expr<Ast::BuiltinExpr>(K::Break, std::vector<Ast::ExprPtr>{make_raw8(0)}),
    });
    auto inner_drop_blk = Ast::make_expr<Ast::BuiltinExpr>(
        K::Block, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{inner_drop_body})),
            make_raw1(0),
        });
    auto outer_drop_body = Ast::make_expr<Ast::SequenceExpr>(std::vector<Ast::ExprPtr>{
        make_bind_val("v", make_raw8(77)),
        inner_drop_blk,
        Ast::make_expr<Ast::BuiltinExpr>(K::Break, std::vector<Ast::ExprPtr>{make_raw8(0)}),
    });
    auto outer_drop_blk = Ast::make_expr<Ast::BuiltinExpr>(
        K::Block, std::vector<Ast::ExprPtr>{
            Ast::make_expr<Ast::ValueExpr>(Ast::AstValue(Ast::AstProtoVal{outer_drop_body})),
            make_raw1(0),
        });
    auto drop_res = Analysis::analyze_ast(outer_drop_blk);
    assert(drop_res.available);
    assert(!drop_res.is_static_frame(inner_drop_blk.get()));
    assert(!drop_res.is_static_frame(outer_drop_blk.get()));
}

int main() {
    test_branch_static_slot_and_parent_disqualification();
    test_shape_interner_unification_and_layout();
    test_fact_extractor_and_static_frame();
    test_escaping_frame_and_dynamic_field_rejected();
    test_nested_struct_field_projection_and_parent_frame();
    test_shape_val_bridge_and_write_shape_invariance();
    if (!Analysis::static_analysis_available()) {
        std::cout << "All StaticAnalysis FactExtractor tests passed (Souffle disabled build)." << std::endl;
    } else {
        std::cout << "All StaticAnalysis tests passed (Souffle enabled build)." << std::endl;
    }
    return 0;
}
