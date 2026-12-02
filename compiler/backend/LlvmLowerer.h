#pragma once

#include "LlvmBackend.h"
#include "../analysis/StaticAnalysis.h"
#include "../utility/Overloaded.h"

#if defined(LANG_HAS_LLVM)

#include <llvm/IR/Constants.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

namespace reverSilly::Lang::Backend::Detail {

// Unified 4-variant value representation for LLVM lowering:
//   - ConstAstVal : compile-time Ast::AstValue literal (zero IR emitted until materialized)
//   - StaticPlace : compile-time static frame / slot / subfield address
//   - TypedVal    : runtime value with known ShapeId backed by a typed LLVM alloca ({} for ZST)
//   - DynVal      : runtime boxed %LangVal = { i64 shape_ptr, i64 scratch_off }
struct ConstAstVal {
    const Ast::AstValue* val = nullptr;
};

struct StaticPlace {
    int32_t frame_id = -1;
    uint64_t byte_offset = 0;
    int32_t sym_id = 0;          // 0 when is_frame == true
    int32_t target_shape_id = 0; // 0 when is_frame == true
    uint8_t mutability = 1;
    bool is_frame = false;

    bool operator==(const StaticPlace&) const = default;
};

struct TypedVal {
    int32_t shape_id = 0;
    llvm::Value* ptr = nullptr;
};

struct DynVal {
    llvm::Value* lang_val = nullptr;
};

using LoweredVal = std::variant<ConstAstVal, StaticPlace, TypedVal, DynVal>;

class HybridLowerer {
public:
    HybridLowerer(llvm::LLVMContext& ctx, llvm::Module& mod);

    void emit_entry(const Ast::ExprPtr& root);

private:
    struct TransparentStringHash {
        using is_transparent = void;
        size_t operator()(std::string_view sv) const noexcept {
            return std::hash<std::string_view>{}(sv);
        }
    };
    using SymNameMap = std::unordered_map<std::string, int32_t, TransparentStringHash, std::equal_to<>>;

    struct StaticSlotLayout {
        int32_t sym_id = 0;
        int32_t shape_id = 0;
        std::string name;
        uint64_t size = 0;
        uint64_t align = 1;
        llvm::Type* llvm_ty = nullptr;
        llvm::Type* scalar_ty = nullptr;
        uint32_t data_field_idx = UINT32_MAX;
    };

    struct StaticFrameLayout {
        int32_t frame_id = 0;
        llvm::StructType* struct_ty = nullptr;
        uint64_t max_align = 1;
        std::vector<StaticSlotLayout> slots;
    };

    struct StaticSlotInfo {
        int32_t sym_id = 0;
        int32_t shape_id = 0;
        uint64_t size = 0;
        uint64_t align = 1;
        uint8_t mutability = 1;
        llvm::Value* data_ptr = nullptr;
        llvm::Type* llvm_ty = nullptr;
        llvm::Type* scalar_ty = nullptr;
    };

    struct ActiveStaticFrame {
        int32_t frame_id = 0;
        llvm::Value* frame_ptr = nullptr; // ptr to %SF.<frame_id> struct
        llvm::StructType* struct_ty = nullptr;
        std::unordered_map<int32_t, StaticSlotInfo> slots;
        SymNameMap sym_name_to_id;
    };

    struct StaticFallthroughField {
        int32_t sym_id = 0;
        int32_t shape_id = 0;
        std::string name;
        uint64_t offset = 0;
        uint64_t size = 0;
        uint64_t align = 1;
        uint8_t mutability = 0;
    };

    struct StaticFallthroughPlan {
        bool valid = false;
        uint64_t total_size = 0;
        uint64_t total_align = 1;
        std::vector<StaticFallthroughField> fields;
    };

    // Function-scoped lowering state (current_fn / rt_ctx_arg / out_is_break_arg
    // are derived directly from builder_.GetInsertBlock()->getParent()).
    struct FnContext {
        llvm::Value* sub_brk_slot = nullptr; // lazily created via get_or_create_sub_brk_slot()
        llvm::Value* entry_mark = nullptr;   // lazily created via get_or_create_entry_mark()
        uint64_t scratch_ops_counter = 0;
        int32_t sret_shape_id = 0;           // >0 iff current_fn() returns void via ptr %out_val (arg 2)
        llvm::Value* sret_out_ptr = nullptr;
        std::vector<ActiveStaticFrame> active_static_frames;
    };

    struct FnScopeGuard {
        HybridLowerer& self;
        llvm::BasicBlock* saved_bb;
        FnContext saved_ctx;

        FnScopeGuard(
            HybridLowerer& s,
            llvm::Function* fn,
            bool init_break_flag = true,
            int32_t sret_shape_id = 0);
        ~FnScopeGuard();
    };

    struct ShapeStructFieldArg {
        std::string_view name;
        uint64_t offset = 0;
        uint8_t mutability = 0;
        llvm::Value* sub_shape = nullptr;
    };

    struct ConstRawSpec { uint64_t size = 0; uint64_t align = 1; };
    struct ConstSymSpec { std::string name; };
    struct ConstShapeSpec { Ast::AstShape shape; };
    struct ConstProtoSpec { llvm::Function* fn = nullptr; };
    struct ConstRuntimeIntrSpec { Ast::RuntimeIntrinsicKind op; };
    struct ConstFfiExternSpec { std::string lib, sym, cc; Ast::AstShape args, ret; };
    struct ConstFfiBindPtrSpec { std::string fn_slot, cc; Ast::AstShape args, ret; };
    struct ConstStructFieldRef { std::string name; uint64_t offset = 0; uint8_t mutability = 0; uint32_t child_id = 0; };
    struct ConstStructSpec { uint64_t size = 0; uint64_t align = 1; std::vector<ConstStructFieldRef> fields; };

    using ConstSpec = std::variant<
        ConstRawSpec,
        ConstSymSpec,
        ConstShapeSpec,
        ConstProtoSpec,
        ConstRuntimeIntrSpec,
        ConstFfiExternSpec,
        ConstFfiBindPtrSpec,
        ConstStructSpec>;

    struct ConstEntry {
        uint32_t id = 0;
        uint64_t size = 0;
        uint64_t align = 1;
        uint64_t data_off = 0;
        bool is_rodata = false;
        llvm::Value* rodata_ptr = nullptr;
        ConstSpec spec;
    };

    // Derived function-level accessors
    llvm::Function* current_fn() const { return builder_.GetInsertBlock()->getParent(); }
    llvm::Value* rt_ctx_arg() const { return current_fn()->getArg(0); }
    llvm::Value* out_is_break_arg() const { return current_fn()->getArg(1); }
    llvm::Value* get_or_create_sub_brk_slot();
    llvm::Value* get_or_create_entry_mark();

    // Core lowering & LoweredVal boundary helpers (LlvmBackend.cpp)
    llvm::Function* create_proto_fn(const std::string& name, llvm::GlobalValue::LinkageTypes linkage);
    void emit_return(uint8_t is_break, llvm::Value* lang_val);
    void emit_fn_return(uint8_t is_break, const LoweredVal& val, bool skip_sret_store = false);
    llvm::Function* emit_function(
        const std::string& name, llvm::GlobalValue::LinkageTypes linkage, const Ast::ExprPtr& body);
    llvm::IntegerType* int_ty_for_width(uint8_t width) const;
    llvm::Type* float_ty_for_width(uint8_t width) const;
    int32_t raw_shape_id_for_width(uint8_t width) const;
    llvm::Type* scalar_ty_for_builtin_shape(int32_t shape_id) const;
    llvm::Type* llvm_type_for_shape(int32_t shape_id) const;
    int32_t shape_id_of_ast_value(const Ast::AstValue& av);
    int32_t shape_id_of_intrinsic(const Ast::IntrinsicVal& iv) const;
    std::optional<int32_t> shape_id_of_lowered(const LoweredVal& lv);
    llvm::AllocaInst* create_entry_alloca(llvm::Type* ty, const char* name);
    llvm::FunctionCallee rt_fn(
        const char* name, llvm::Type* ret_ty, llvm::ArrayRef<llvm::Type*> param_tys);
    llvm::Value* make_lang_val(llvm::Value* shape_addr, llvm::Value* offset);
    llvm::Value* scratch_base_ptr();
    llvm::Value* scratch_data_ptr(llvm::Value* offset);
    llvm::Value* emit_read_scalar(llvm::Value* lang_val, llvm::Type* ty);
    llvm::Value* emit_push_scalar(llvm::Value* shape_addr, llvm::Value* scalar_val, uint64_t size, uint64_t align);
    llvm::Value* emit_push_bytes(llvm::Value* shape_addr, llvm::Value* src_ptr, uint64_t size, uint64_t align);
    llvm::Value* emit_shape_for_raw_width(uint8_t width);
    llvm::Value* emit_builtin_shape_addr(int32_t shape_id);
    llvm::Value* emit_runtime_shape_addr(int32_t shape_id);
    llvm::Value* emit_read_i8(const LoweredVal& lv);
    TypedVal emit_typed_scalar(int32_t shape_id, llvm::Value* scalar_val);
    void emit_store_lowered_to_ptr(llvm::Value* dst_ptr, int32_t expected_shape_id, const LoweredVal& val);
    llvm::Value* materialize_dyn(const LoweredVal& val);
    void emit_trap_if(llvm::Value* cond_i1, const char* msg);
    llvm::Function* get_or_emit_ast_proto_fn(const Ast::ExprPtr& ast);
    llvm::Function* resolve_direct_proto_fn(int32_t proto_id);
    LoweredVal emit_check_sub_break(LoweredVal res);
    LoweredVal emit_direct_proto_and_check_break(llvm::Function* fn);
    LoweredVal emit_eval_proto_and_check_break(llvm::Value* proto_val);
    llvm::Function* try_monomorphic_target(const Ast::Expr* expr, int branch_idx = 0);
    std::optional<LoweredVal> lower_builtin(const Ast::BuiltinExpr& b, const Ast::Expr* expr);
    std::optional<LoweredVal> lower_expr(const Ast::ExprPtr& expr);

    // Constant table, structural deduplication & shapes (LlvmConstTable.cpp)
    uint64_t intern_struct_key(const std::string& key);
    uint64_t value_struct_id(const Ast::AstValue& av);
    uint64_t expr_struct_id(const Ast::ExprPtr& expr);
    llvm::Value* emit_bytes_global(const uint8_t* data, size_t len, const char* prefix);
    llvm::Value* emit_cstr_global(std::string_view text, const char* prefix);
    static uint64_t align_up(uint64_t off, uint64_t align);
    uint32_t register_const_entry(
        uint64_t struct_id, uint64_t size, uint64_t align,
        bool is_rodata, llvm::Value* rodata_ptr, ConstSpec spec);
    llvm::Value* emit_load_const(uint32_t cid);
    uint32_t intern_const_unit();
    uint32_t intern_const_sym(std::string_view text);
    llvm::Value* emit_make_unit();
    llvm::Value* emit_make_sym(std::string_view text);
    llvm::Value* emit_make_raw1(uint8_t v);
    llvm::Value* emit_make_shape_struct(
        uint64_t size, uint64_t align, llvm::ArrayRef<ShapeStructFieldArg> fields, const char* prefix);
    llvm::Value* lower_shape(const Ast::AstShape& s);
    uint32_t intern_const_value(const Ast::AstValue& av);
    void finalize_const_table_and_emit_init();

    // Native LLVM intrinsic lowering (LlvmIntrinsics.cpp)
    LoweredVal emit_intrinsic_body(const Ast::IntrinsicVal& iv);
    llvm::Function* get_or_emit_intrinsic_fn(const Ast::IntrinsicVal& iv);

    // Unified static-frame proto lowering, StaticPlace & sret (LlvmStaticFrame.cpp)
    const StaticFrameLayout& get_or_create_static_frame_layout(int32_t frame_id);
    ActiveStaticFrame bind_static_frame_from_ptr(const StaticFrameLayout& layout, llvm::Value* frame_ptr);
    ActiveStaticFrame* find_active_static_frame(int32_t frame_id);
    const ActiveStaticFrame* find_active_static_frame(int32_t frame_id) const;
    int find_active_static_frame_index(int32_t frame_id) const;
    const StaticSlotInfo* find_current_static_slot_by_name(std::string_view slot_name) const;
    llvm::Value* emit_static_place_ptr(const StaticPlace& place);
    TypedVal emit_load_static_place(const StaticPlace& place);
    void emit_store_static_place(const StaticPlace& place, const LoweredVal& val);
    std::optional<StaticPlace> try_step_static_field(const StaticPlace& base, std::string_view field_name);
    llvm::Value* emit_read_slot_val(std::string_view slot_name);
    llvm::Value* emit_read_slot_scalar(std::string_view slot_name, llvm::Type* ty);
    llvm::Value* emit_read_slot_data_ptr(std::string_view slot_name);
    const Ast::AstValue* lookup_proto_val(int32_t proto_id) const;
    int resolve_frame_chain_idx(const Ast::Expr* e, int stack_depth) const;
    bool always_breaks(const Ast::Expr* e, std::unordered_set<uint64_t>& visited);
    bool frame_has_static_slot(int32_t frame_id, int32_t sym_id) const;
    bool frame_has_static_slot_name(int32_t frame_id, std::string_view name) const;
    bool intrinsic_slots_valid_in_frame(const Ast::IntrinsicVal& iv, int32_t frame_id) const;
    bool is_static_slot_field_expr(
        const Ast::Expr* ptr_e, bool allow_subfields, const std::vector<int32_t>& frame_stack) const;
    StaticFallthroughPlan build_fallthrough_plan(int32_t frame_id, const Ast::Expr* body) const;
    int compute_max_parent_hops(
        const Ast::Expr* e, int block_depth_offset, std::unordered_set<uint64_t>& visited);
    std::optional<int32_t> infer_expr_shape_in_frames(
        const Ast::Expr* e, const std::vector<int32_t>& frame_stack);
    void collect_proto_return_shapes(
        const Ast::Expr* e,
        const std::vector<int32_t>& frame_stack,
        bool collect_normal,
        std::unordered_set<int32_t>& out_shapes,
        bool& has_unknown,
        std::unordered_set<uint64_t>& visited);
    int32_t infer_sf_proto_sret_shape(
        const Ast::Expr* body, const std::vector<int32_t>& frame_stack, bool is_block_body);
    bool can_lower_static_block(
        const Ast::Expr* block_expr,
        const Ast::ExprPtr& body,
        const std::vector<int32_t>& outer_frames,
        std::unordered_set<uint64_t>& visiting_protos);
    bool can_lower_static_block_body(
        const Ast::Expr* e,
        const std::vector<int32_t>& frame_stack,
        std::unordered_set<uint64_t>& visiting_protos);
    llvm::Function* get_or_emit_sf_proto_fn(
        const std::vector<int32_t>& captured_frame_ids,
        const Ast::ExprPtr& body,
        int32_t sret_shape_id,
        bool is_block_body = false);
    LoweredVal emit_call_sf_proto(
        llvm::Function* sf_fn,
        int32_t sret_shape_id,
        llvm::ArrayRef<llvm::Value*> captured_sf_ptrs,
        bool propagate_break);
    std::optional<LoweredVal> emit_static_block_call(const Ast::Expr* block_expr, const Ast::ExprPtr& body);
    std::optional<LoweredVal> try_emit_static_block(
        const Ast::BuiltinExpr& b, const Ast::Expr* expr, bool unwrap_deref);
    std::optional<LoweredVal> emit_monomorphic_proto_in_static_frame(int32_t proto_id);

    llvm::LLVMContext& ctx_;
    llvm::Module& mod_;
    llvm::IRBuilder<> builder_;
    llvm::PointerType* ptr_ty_;
    llvm::Type* void_ty_;
    llvm::IntegerType* i8_ty_;
    llvm::IntegerType* i16_ty_;
    llvm::IntegerType* i32_ty_;
    llvm::IntegerType* i64_ty_;
    llvm::Type* f32_ty_;
    llvm::Type* f64_ty_;
    llvm::StructType* empty_struct_ty_;
    llvm::StructType* lang_val_ty_;

    Ast::AstValue unit_ast_val_{Ast::RawBytes{1, {}}};
    Ast::AstValue true_raw1_ast_val_{Ast::RawBytes{1, {1}}};

    FnContext fn_ctx_;
    Analysis::AnalysisResult analysis_;
    uint64_t proto_counter_ = 0;
    uint64_t sf_fn_counter_ = 0;
    uint64_t next_struct_id_ = 1;
    uint64_t const_data_size_ = 0;
    uint64_t const_data_max_align_ = 8;
    llvm::GlobalVariable* const_ctx_gv_ = nullptr;
    llvm::GlobalVariable* const_shapes_gv_ = nullptr;
    llvm::GlobalVariable* const_data_gv_ = nullptr;
    llvm::Function* const_init_fn_ = nullptr;
    std::vector<ConstEntry> const_entries_;
    std::unordered_map<uint64_t, uint32_t> const_id_by_struct_id_;
    std::unordered_map<const Ast::Expr*, uint64_t> expr_ptr_id_;
    std::unordered_map<std::string, uint64_t> intern_key_id_;
    std::unordered_map<uint64_t, llvm::Function*> ast_proto_fn_cache_;
    std::unordered_map<std::string, llvm::Function*> sf_proto_fn_cache_;
    std::unordered_map<int32_t, StaticFrameLayout> sf_layout_cache_;
    std::unordered_map<std::string, llvm::Function*> intrinsic_fn_cache_;
    std::unordered_map<std::string, llvm::GlobalVariable*> bytes_global_cache_;
    std::unordered_map<std::string, llvm::GlobalVariable*> cstr_global_cache_;
};

} // namespace reverSilly::Lang::Backend::Detail

#endif // defined(LANG_HAS_LLVM)
