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
    const Opt::AbstractFrameShape* frame_shape = nullptr; // snapshot at #this when is_frame == true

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

enum class EvalCtx : uint8_t {
    Value,   // caller consumes the produced LoweredVal
    Tail,    // tail position: callee may forward out_is_break/out_val and tail-call
    Discard, // caller ignores the value; only side effects / #break matter
};

class HybridLowerer {
public:
    HybridLowerer(llvm::LLVMContext& ctx, llvm::Module& mod);

    void emit_entry(const Ast::ExprPtr& root, const Opt::ConstPropAnalysis* analysis = nullptr);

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
        ProtoDesc,
    };

    // Function-scoped lowering state (current_fn / rt_ctx_arg / out_is_break_arg
    // are derived directly from builder_.GetInsertBlock()->getParent()).
    struct FnContext {
        llvm::Value* sub_brk_slot = nullptr; // lazily created via get_or_create_sub_brk_slot()
        llvm::Value* entry_mark = nullptr;   // lazily created via get_or_create_entry_mark()
        uint64_t scratch_ops_counter = 0;
        int32_t sret_shape_id = 0;           // >0 iff current_fn() returns void via ptr %out_val (arg 2)
        int32_t cur_sf_id = 0;               // >0 iff lowering inside a static-frame proto
        const Ast::Expr* cur_sf_block_expr = nullptr;
        uint32_t cur_sf_cp_fid = 0;
        llvm::Value* cur_sf_ptr = nullptr;   // this.addr (flat 0-offset open frame)
        const Runtime::ShapeLayout* cur_intr_shape = nullptr;
        bool omit_break_store = false;       // true for always-breaking #block bodies (caller ignores out_is_break)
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

    struct ScratchScope {
        HybridLowerer& self;
        uint64_t before_ops;
        llvm::BasicBlock* start_bb;
        llvm::Instruction* before_inst;
        bool active = true;

        explicit ScratchScope(HybridLowerer& s);
        void reset_now();
    };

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
    llvm::Value* emit_unbox_proto_fn(const LoweredVal& lv, const char* trap_msg);
    LoweredVal emit_direct_proto_and_check_break(llvm::Function* fn);
    LoweredVal emit_eval_proto_and_check_break(llvm::Value* fn_ptr);
    llvm::Function* try_monomorphic_target(const Ast::Expr* expr, int branch_idx = 0);
    bool emit_proto_expr_side_effects(const Ast::ExprPtr& proto_expr);
    std::optional<LoweredVal> emit_eval_proto_expr(
        const Ast::ExprPtr& proto_expr, const Ast::Expr* call_expr, int branch_idx = 0, EvalCtx eval_ctx = EvalCtx::Value);
    std::optional<LoweredVal> try_lower_static_frame_builtin(const Ast::BuiltinExpr& b, const Ast::Expr* expr, bool& handled);
    std::optional<LoweredVal> lower_memory_builtin(const Ast::BuiltinExpr& b, const Ast::Expr* expr);
    std::optional<LoweredVal> lower_control_builtin(
        const Ast::BuiltinExpr& b, const Ast::Expr* expr, bool& handled, EvalCtx eval_ctx = EvalCtx::Value);
    struct PackedBlockSeeds {
        llvm::Value* count = nullptr;
        llvm::Value* syms = nullptr;
        llvm::Value* vals = nullptr;
        llvm::Value* muts = nullptr;
    };
    PackedBlockSeeds emit_pack_block_seeds(llvm::ArrayRef<LoweredVal> seed_args);
    std::optional<LoweredVal> lower_dynamic_builtin(const Ast::BuiltinExpr& b);
    std::optional<LoweredVal> lower_builtin(
        const Ast::BuiltinExpr& b, const Ast::Expr* expr, EvalCtx eval_ctx = EvalCtx::Value);
    std::optional<LoweredVal> lower_expr(const Ast::ExprPtr& expr, EvalCtx eval_ctx = EvalCtx::Value);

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
    llvm::Value* emit_u64_array_global(llvm::ArrayRef<uint64_t> vals, const char* prefix);
    void finalize_const_table_and_emit_init();

    // Native LLVM intrinsic lowering (LlvmIntrinsics.cpp)
    static bool is_pure_scalar_intrinsic(const Ast::IntrinsicVal& iv) noexcept;
    LoweredVal emit_intrinsic_body(const Ast::IntrinsicVal& iv);
    std::optional<LoweredVal> try_emit_direct_intrinsic_block(
        const Ast::BuiltinExpr& b,
        int32_t proto_pid,
        llvm::ArrayRef<LoweredVal> seed_args);
    llvm::Function* get_or_emit_intrinsic_fn(const Ast::IntrinsicVal& iv);
    std::optional<int32_t> try_syntactic_proto_id(const Ast::Expr* proto_expr) const;

    // Unified static-frame proto lowering, StaticPlace & sret (LlvmStaticFrame.cpp)
    const Opt::AbstractValue* cp_expr_summary(const Ast::Expr* expr) const;
    void index_cp_frames();
    int32_t intern_cp_shape(const Runtime::ShapeLayout* sl);
    llvm::Value* emit_cp_shape_addr(const Runtime::ShapeLayout* sl);
    std::optional<std::string_view> cp_const_symbol(const Ast::Expr* expr) const;
    int32_t compute_proto_sret_shape(const Ast::Expr* blk_expr, const Ast::Expr* proto_root);
    llvm::Value* emit_sf_offset_ptr(llvm::Value* frame_ptr, uint64_t offset, const char* name = "sf.slot");
    llvm::Value* emit_static_place_ptr(const StaticPlace& place);
    TypedVal emit_load_static_place(const StaticPlace& place);
    void emit_store_static_place(const StaticPlace& place, const LoweredVal& val);
    std::optional<StaticPlace> try_step_static_field(const StaticPlace& base, std::string_view field_name);
    std::optional<LoweredVal> try_emit_proven_deref(const TypedVal& ptr_tv, const Ast::Expr* expr);
    bool try_emit_proven_write(const TypedVal& ptr_tv, const LoweredVal& rhs_val, const Ast::Expr* expr);
    std::optional<StaticPlace> find_current_intrinsic_slot(std::string_view slot_name);
    llvm::Value* emit_read_slot_scalar(std::string_view slot_name, llvm::Type* ty);
    llvm::Value* emit_read_slot_data_ptr(std::string_view slot_name);
    llvm::Value* emit_read_slot_dyn_val(std::string_view slot_name);
    const Ast::AstValue* lookup_proto_val(int32_t proto_id) const;
    void emit_alloca_frame_close(
        llvm::Value* this_sf, const Opt::FrameSummary& fsum, llvm::Value* dst_ptr);
    llvm::Function* get_or_emit_sf_proto_fn(
        int32_t frame_id,
        const Ast::Expr* block_expr,
        uint32_t cp_fid,
        const Ast::ExprPtr& body,
        int32_t sret_shape_id,
        bool is_block_body = false,
        bool omit_break_flag = false,
        bool void_block_body = false);
    std::optional<LoweredVal> emit_call_sf_proto(
        llvm::Function* sf_fn,
        int32_t sret_shape_id,
        llvm::Value* this_sf_ptr,
        bool propagate_break,
        bool omit_break_arg = false,
        bool void_ret = false,
        EvalCtx eval_ctx = EvalCtx::Value);
    llvm::Value* emit_static_block_placed(
        const Ast::BuiltinExpr& b,
        const Ast::Expr* block_expr,
        const Ast::ExprPtr& body,
        llvm::ArrayRef<LoweredVal> seed_args,
        llvm::Value* dst_ptr,
        int32_t parent_target_shape_id,
        bool use_alloca,
        llvm::Value* dyn_is_mut = nullptr,
        ScratchScope* args_sc = nullptr);
    std::optional<LoweredVal> emit_block_unified(
        const Ast::BuiltinExpr& b,
        const Ast::Expr* expr);
    std::optional<LoweredVal> emit_monomorphic_proto_in_static_frame(
        int32_t proto_id, const Ast::Expr* call_expr, EvalCtx eval_ctx = EvalCtx::Value);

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
    Ast::AstValue false_raw1_ast_val_{Ast::RawBytes{1, {0}}};

    FnContext fn_ctx_;
    const Opt::ConstPropAnalysis* cp_ = nullptr;
    Analysis::AnalysisResult analysis_;
    std::unordered_map<const Runtime::ShapeLayout*, int32_t> cp_shape_id_cache_;
    static constexpr uint64_t kMaxAllocaFrameBytes = 4096;
    std::unordered_map<uint32_t, int32_t> cp_fid_to_eid_;
    std::unordered_set<uint32_t> alloca_cp_fids_;
    std::vector<std::unique_ptr<Ast::AstValue>> cp_folded_vals_;
    uint64_t synth_fn_counter_ = 0;
    uint64_t const_data_size_ = 0;
    uint64_t const_data_max_align_ = 8;
    llvm::GlobalVariable* const_ctx_gv_ = nullptr;
    llvm::GlobalVariable* const_data_gv_ = nullptr;
    llvm::Function* const_init_fn_ = nullptr;
    std::vector<ConstEntry> const_entries_;
    std::unordered_map<int32_t, uint32_t> const_id_by_value_id_;
    std::unordered_map<std::string, uint32_t> synth_sym_const_id_;
    std::array<llvm::GlobalVariable*, 13> builtin_shape_gvs_{};
    std::unordered_map<std::string, llvm::GlobalVariable*> static_shape_gv_cache_;
    std::vector<llvm::GlobalVariable*> static_shapes_to_register_;
    std::unordered_set<std::string> static_sym_names_to_register_;
    std::unordered_map<int32_t, llvm::Function*> ast_proto_fn_cache_;
    std::unordered_map<int32_t, uint32_t> sf_proto_name_count_;
    std::unordered_map<std::string, llvm::Function*> sf_proto_fn_cache_;
    std::unordered_map<std::string, llvm::Function*> intrinsic_fn_cache_;
    std::unordered_map<std::string, llvm::GlobalVariable*> bytes_global_cache_;
    std::unordered_map<std::string, llvm::GlobalVariable*> cstr_global_cache_;
};

} // namespace reverSilly::Lang::Backend::Detail

#endif // defined(LANG_HAS_LLVM)
