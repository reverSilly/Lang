#pragma once

#include "LlvmBackend.h"
#include "../analysis/StaticAnalysis.h"
#include "../utility/Overloaded.h"

#if defined(LANG_HAS_LLVM)

#include <llvm/IR/Constants.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>

#include <array>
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
//   - DynVal      : runtime boxed %LangVal = { i64 shape_ptr, ptr data_ptr }
struct ConstAstVal {
    const Ast::AstValue* val = nullptr;
};

struct StaticPlace {
    int32_t frame_id = -1;
    uint64_t byte_offset = 0;    // offset from frame_ptr (0 for frame, slot.offset for slot, slot.offset + sub for subfield)
    int32_t target_shape_id = 0; // 0 when is_frame == true
    uint8_t mutability = 1;
    bool is_frame = false;
    bool is_subfield = false;
    llvm::Value* frame_ptr = nullptr;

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
    enum class BuiltinShapeKind : uint8_t {
        Unit = 0,
        Raw1,
        Raw2,
        Raw4,
        Raw8,
        FieldMap,
        Meta,
        Symbol,
        Pointer,
        FieldEntry,
        Prototype,
        Handle,
    };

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
        uint64_t offset = 0; // byte offset relative to this.addr
        uint64_t size = 0;
        uint64_t align = 1;
        uint8_t mutability = 1;
        llvm::Type* scalar_ty = nullptr;
    };

    struct StaticFrameLayout {
        uint64_t max_align = 1;
        uint64_t body_size = 1;    // >= 1 so ShapeLayout::size > 0
        std::vector<StaticSlotLayout> slots;
        std::unordered_map<int32_t, size_t> sym_id_to_idx;
        std::unordered_map<int32_t, size_t> anon_expr_to_idx;
        SymNameMap sym_name_to_idx;
    };

    // Function-scoped lowering state (current_fn / rt_ctx_arg / out_is_break_arg
    // are derived directly from builder_.GetInsertBlock()->getParent()).
    struct FnContext {
        llvm::Value* sub_brk_slot = nullptr; // lazily created via get_or_create_sub_brk_slot()
        llvm::Value* entry_mark = nullptr;   // lazily created via get_or_create_entry_mark()
        uint64_t scratch_ops_counter = 0;
        int32_t sret_shape_id = 0;           // >0 iff current_fn() returns void via ptr %out_val (arg 2)
        int32_t cur_sf_id = 0;               // >0 iff lowering inside a static-frame proto
        llvm::Value* cur_sf_ptr = nullptr;   // this.addr (flat 0-offset open frame)
        std::unordered_map<int32_t, uint8_t> cur_sf_slot_mut; // sym_id -> mutability set by #bind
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

    struct ConstRodataSpec {};
    struct ConstProtoSpec { llvm::Function* fn = nullptr; };
    struct ConstFfiExternSpec { std::string lib, sym, cc; llvm::Constant* args_sh = nullptr; llvm::Constant* ret_sh = nullptr; };
    struct ConstFfiBindPtrSpec { std::string fn_slot, cc; llvm::Constant* args_sh = nullptr; llvm::Constant* ret_sh = nullptr; };
    struct ConstStructFieldRef { uint64_t offset = 0; uint32_t child_id = 0; };
    struct ConstStructSpec { uint64_t size = 0; uint64_t align = 1; std::vector<ConstStructFieldRef> fields; };

    using ConstSpec = std::variant<
        ConstRodataSpec,
        ConstProtoSpec,
        ConstFfiExternSpec,
        ConstFfiBindPtrSpec,
        ConstStructSpec>;

    struct ConstEntry {
        uint64_t size = 0;
        uint64_t data_off = 0;
        bool is_rodata = false;
        llvm::Value* rodata_ptr = nullptr;
        llvm::Constant* shape_const = nullptr;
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
    llvm::IntegerType* int_ty_for_width(uint8_t width) const;
    llvm::Type* float_ty_for_width(uint8_t width) const;
    int32_t raw_shape_id_for_width(uint8_t width) const;
    llvm::Type* scalar_ty_for_builtin_shape(int32_t shape_id) const;
    llvm::Type* llvm_type_for_shape(int32_t shape_id) const;
    std::optional<int32_t> shape_id_of_lowered(const LoweredVal& lv);
    llvm::AllocaInst* create_entry_alloca(llvm::Type* ty, const char* name);
    llvm::FunctionCallee rt_fn(
        const char* name, llvm::Type* ret_ty, llvm::ArrayRef<llvm::Type*> param_tys);
    llvm::Value* make_lang_val(llvm::Value* shape_addr, llvm::Value* data_ptr);
    llvm::Value* emit_read_scalar(llvm::Value* lang_val, llvm::Type* ty);
    llvm::Value* emit_push_scalar(llvm::Value* shape_addr, llvm::Value* scalar_val, uint64_t size, uint64_t align);
    llvm::Value* emit_push_bytes(llvm::Value* shape_addr, llvm::Value* src_ptr, uint64_t size, uint64_t align);
    llvm::Value* emit_builtin_shape_addr(int32_t shape_id);
    llvm::Value* emit_runtime_shape_addr(int32_t shape_id);
    static std::optional<uint8_t> try_const_raw1(const LoweredVal& lv);
    static std::optional<std::string_view> try_const_symbol(const LoweredVal& lv);
    llvm::Value* emit_read_i8(const LoweredVal& lv);
    TypedVal emit_typed_scalar(int32_t shape_id, llvm::Value* scalar_val);
    void emit_store_pointer_layout(
        llvm::Value* dst_ptr, llvm::Value* addr_i64, llvm::Value* shape_i64, llvm::Value* mut_i64);
    LoweredVal emit_join_lowered(
        llvm::BasicBlock* bb1, const LoweredVal& v1,
        llvm::BasicBlock* bb2, const LoweredVal& v2,
        llvm::BasicBlock* merge_bb, const char* name);
    void emit_copy_typed_value(
        llvm::Value* dst, uint64_t dst_align, llvm::Value* src, uint64_t src_align,
        int32_t shape_id, uint64_t size);
    void emit_store_static_place_as_ptr(llvm::Value* dst_ptr, const StaticPlace& p);
    void emit_store_lowered_to_ptr(llvm::Value* dst_ptr, int32_t expected_shape_id, const LoweredVal& val);
    llvm::Value* materialize_dyn(const LoweredVal& val);
    LoweredVal emit_lowered_field(const LoweredVal& base, const LoweredVal& sym);
    LoweredVal emit_lowered_shape(const LoweredVal& arg);
    void emit_trap(const char* msg);
    void emit_trap_if(llvm::Value* cond_i1, const char* msg);
    llvm::Function* get_or_emit_ast_proto_fn(const Ast::ExprPtr& ast);
    llvm::Function* resolve_direct_proto_fn(int32_t proto_id);
    LoweredVal emit_check_sub_break(LoweredVal res);
    LoweredVal emit_direct_proto_and_check_break(llvm::Function* fn);
    LoweredVal emit_eval_proto_and_check_break(llvm::Value* proto_val);
    llvm::Function* try_monomorphic_target(const Ast::Expr* expr, int branch_idx = 0);
    std::optional<uint8_t> emit_init_static_slot(const StaticSlotLayout& slot, const Ast::BuiltinExpr& alloc_b);
    std::optional<LoweredVal> emit_eval_proto_expr(
        const Ast::ExprPtr& proto_expr, const Ast::Expr* call_expr, int branch_idx = 0);
    std::optional<LoweredVal> try_lower_static_frame_builtin(const Ast::BuiltinExpr& b, const Ast::Expr* expr, bool& handled);
    std::optional<LoweredVal> lower_memory_builtin(const Ast::BuiltinExpr& b, const Ast::Expr* expr);
    std::optional<LoweredVal> lower_control_builtin(const Ast::BuiltinExpr& b, const Ast::Expr* expr, bool& handled);
    struct PackedBlockSeeds {
        llvm::Value* count = nullptr;
        llvm::Value* syms = nullptr;
        llvm::Value* vals = nullptr;
        llvm::Value* muts = nullptr;
    };
    PackedBlockSeeds emit_pack_block_seeds(llvm::ArrayRef<LoweredVal> seed_args);
    std::optional<LoweredVal> lower_dynamic_builtin(const Ast::BuiltinExpr& b);
    std::optional<LoweredVal> lower_builtin(const Ast::BuiltinExpr& b, const Ast::Expr* expr);
    std::optional<LoweredVal> lower_expr(const Ast::ExprPtr& expr);

    // Constant table & .rodata static shapes (LlvmConstTable.cpp)
    llvm::GlobalVariable* create_rodata_global(
        llvm::Constant* init, const llvm::Twine& name, uint64_t align = 0,
        llvm::GlobalValue::LinkageTypes linkage = llvm::GlobalValue::PrivateLinkage,
        llvm::Comdat* cd = nullptr);
    llvm::Value* emit_bytes_global(const uint8_t* data, size_t len, const char* prefix);
    llvm::Value* emit_bytes_global(std::string_view text, const char* prefix);
    llvm::Value* emit_cstr_global(std::string_view text, const char* prefix);
    static uint64_t align_up(uint64_t off, uint64_t align);
    llvm::Constant* make_const_ptr_layout(
        llvm::Constant* addr_i64, llvm::Constant* shape_i64, uint8_t mutability);
    llvm::Constant* make_const_field_entry(
        uint64_t sym_id, uint64_t offset, llvm::GlobalVariable* sub_gv, uint8_t mutability);
    llvm::GlobalVariable* get_builtin_shape_gv(BuiltinShapeKind kind);
    llvm::Constant* emit_builtin_shape_addr_const(BuiltinShapeKind kind);
    std::optional<BuiltinShapeKind> match_builtin_shape(const Ast::AstShape& s) const;
    llvm::GlobalVariable* emit_static_shape_gv(const Ast::AstShape& s);
    llvm::Constant* emit_static_shape_addr(const Ast::AstShape& s);
    Ast::AstShape shape_of_ast_value(const Ast::AstValue& av) const;
    uint32_t register_const_entry(
        int32_t value_id, uint64_t size, uint64_t align,
        bool is_rodata, llvm::Value* rodata_ptr, llvm::Constant* shape_const, ConstSpec spec);
    llvm::Value* emit_const_entry_data_ptr(const ConstEntry& e);
    llvm::Value* emit_load_const(uint32_t cid);
    uint32_t intern_const_sym(std::string_view text);
    llvm::Value* emit_make_sym(std::string_view text);
    uint32_t intern_const_value(const Ast::AstValue& av);
    llvm::GlobalVariable* emit_sf_shape_gv(int32_t frame_id);
    llvm::Value* emit_sf_shape_addr(int32_t frame_id);
    llvm::Value* emit_u64_array_global(llvm::ArrayRef<uint64_t> vals, const char* prefix);
    void finalize_const_table_and_emit_init();

    // Native LLVM intrinsic lowering (LlvmIntrinsics.cpp)
    LoweredVal emit_intrinsic_body(const Ast::IntrinsicVal& iv);
    llvm::Function* get_or_emit_intrinsic_fn(const Ast::IntrinsicVal& iv);

    // Unified static-frame proto lowering, StaticPlace & sret (LlvmStaticFrame.cpp)
    const StaticFrameLayout& get_or_create_static_frame_layout(int32_t frame_id);
    const StaticSlotLayout* find_static_slot(int32_t frame_id, int32_t sym_id);
    const StaticSlotLayout* find_static_anon_slot(int32_t frame_id, int32_t expr_id);
    const StaticSlotLayout* find_current_static_slot_by_name(std::string_view slot_name);
    StaticPlace make_slot_place(const StaticSlotLayout& sl, uint8_t mut) const;
    llvm::Value* emit_sf_slot_ptr(llvm::Value* frame_ptr, const StaticSlotLayout& sl);
    llvm::Value* emit_static_place_ptr(const StaticPlace& place);
    TypedVal emit_load_static_place(const StaticPlace& place);
    void emit_store_static_place(const StaticPlace& place, const LoweredVal& val);
    std::optional<StaticPlace> try_step_static_field(const StaticPlace& base, std::string_view field_name);
    llvm::Value* emit_read_slot_scalar(std::string_view slot_name, llvm::Type* ty);
    llvm::Value* emit_read_slot_data_ptr(std::string_view slot_name);
    llvm::Value* emit_read_slot_dyn_val(std::string_view slot_name);
    const Ast::AstValue* lookup_proto_val(int32_t proto_id) const;
    llvm::Function* get_or_emit_sf_proto_fn(
        int32_t frame_id,
        const Ast::ExprPtr& body,
        int32_t sret_shape_id,
        bool is_block_body = false);
    LoweredVal emit_call_sf_proto(
        llvm::Function* sf_fn,
        int32_t sret_shape_id,
        llvm::Value* this_sf_ptr,
        bool propagate_break);
    llvm::Value* emit_static_block_placed(
        const Ast::BuiltinExpr& b,
        const Ast::Expr* block_expr,
        const Ast::ExprPtr& body,
        llvm::ArrayRef<LoweredVal> seed_args,
        llvm::Value* dst_ptr);
    std::optional<LoweredVal> emit_block_unified(
        const Ast::BuiltinExpr& b,
        const Ast::Expr* expr,
        const StaticSlotLayout* bound_slot = nullptr);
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
    llvm::StructType* ptr_layout_ty_;
    llvm::StructType* field_entry_ty_;
    llvm::StructType* field_map_ty_;
    llvm::StructType* shape_layout_ty_;

    Ast::AstValue unit_ast_val_{Ast::RawBytes{1, {}}};
    Ast::AstValue true_raw1_ast_val_{Ast::RawBytes{1, {1}}};

    FnContext fn_ctx_;
    Analysis::AnalysisResult analysis_;
    uint64_t synth_fn_counter_ = 0;
    uint64_t const_data_size_ = 0;
    uint64_t const_data_max_align_ = 8;
    llvm::GlobalVariable* const_ctx_gv_ = nullptr;
    llvm::GlobalVariable* const_data_gv_ = nullptr;
    llvm::Function* const_init_fn_ = nullptr;
    std::vector<ConstEntry> const_entries_;
    std::unordered_map<int32_t, uint32_t> const_id_by_value_id_;
    std::unordered_map<std::string, uint32_t> synth_sym_const_id_;
    std::array<llvm::GlobalVariable*, 12> builtin_shape_gvs_{};
    std::unordered_map<std::string, llvm::GlobalVariable*> static_shape_gv_cache_;
    std::vector<llvm::GlobalVariable*> static_shapes_to_register_;
    std::unordered_set<std::string> static_sym_names_to_register_;
    std::unordered_map<int32_t, llvm::Function*> ast_proto_fn_cache_;
    std::unordered_map<int32_t, uint32_t> sf_proto_name_count_;
    std::unordered_map<std::string, llvm::Function*> sf_proto_fn_cache_;
    std::unordered_map<int32_t, StaticFrameLayout> sf_layout_cache_;
    std::unordered_map<std::string, llvm::Function*> intrinsic_fn_cache_;
    std::unordered_map<std::string, llvm::GlobalVariable*> bytes_global_cache_;
    std::unordered_map<std::string, llvm::GlobalVariable*> cstr_global_cache_;
};

} // namespace reverSilly::Lang::Backend::Detail

#endif // defined(LANG_HAS_LLVM)
