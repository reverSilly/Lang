# RFC-007: `ProtoDesc` 与 `Prototype` 实体分离及显式实例化

- **状态**：Draft（讨论中）
- **日期**：2026-12-08
- **关联文档**：`std/design/CORE_SPEC.md`、`std/design/adr/0005-prototype-materialization-ffi-and-cli.md`、`std/design/rfcs/004-core-ast-constant-propagation.md`、`std/design/rfcs/006-constprop-driven-static-analysis-and-codegen.md`

---

## 1. 动机与核心矛盾

在 ADR-0005 落地 Step 1–3（删除 `BoundFfiProto`、CLI `args` 迁入 intrinsic、`FfiExtern` 启动期预加载）之后，体系中暴露出一个更深层的结构性矛盾：

1. **`AstValue` 的跨阶段同构铁律被破坏**：
   - Lang 中 `AstValue`（`capabilities.ast.value` / `reify_ast_value`）的核心语义是**纯数据字面量**：编译期放进 AST 的值 `v`，在目标程序求值 `ValueExpr` 时应还原出语义等价的同一个值。
   - 但在旧设计中，编译期 `capabilities.ffi.extern_symbol` 产出一个伪装成 `Prototype` 的中间描述符（`FfiProto`），经 `AstValue` 序列化后进入目标 AST，再由目标解释器/AOT 在启动期偷偷替换成可执行的 `NativeProto`——这导致同一个 `ValueExpr` 在编译期和运行期具有分裂语义，且迫使 `Evaluator` 维护“预加载模式 vs 非预加载模式”及 `preloaded_ffi_protos_` 旁路映射表。
2. **`Runtime::PrototypeObject` 混杂“描述”与“可执行体”**：
   - 目前 `PrototypeObject::payload` 仍有 5 个变体（`AstProto`、`IntrinsicProto`、`FfiProto`、`FfiBindPtrProto`、`NativeProto`），其中前 4 个之所以留在运行时池子里，仅仅是为了在编译期支持 `reify_ast_value` 逆向序列化。
   - 纯运行期真正需要的可执行实体只有一种：**进程内可执行代码（`NativeProto`）**。

本 RFC 提出在**实体层面**彻底分离 **代码描述（`ProtoDesc`）** 与 **进程内可执行代码（`Prototype`）**，通过一个显式 Core Builtin（`#proto`）完成从描述到可执行体的转换。

---

## 2. 核心设计

### 2.1 两个互不相交的 Builtin Shape

| 概念 | Builtin Shape | 本质 | 能否 `#evaluate` | 能否 `reify_ast_value` 进 AST |
| :--- | :--- | :--- | :---: | :---: |
| **`ProtoDesc`** | `proto_desc_shape`（8B opaque handle） | 不可变、跨平台的代码描述数据 | **否**（静态/运行期报错） | **是**（1-to-1 同构还原为 `AstValue`） |
| **`Prototype`** | `prototype_shape`（8B opaque handle） | 当前进程内已实例化的可执行代码 | **是** | **否**（一律拒绝，零例外） |

#### 为什么引入 `ProtoDescArena` 与 8B Opaque Handle？
Lang 的线性栈内存模型（`FrameStack` / `scratch`）要求所有栈值都是**固定大小、POD、可按字节 `memcpy` 拷贝且无析构函数**的值。而代码描述包含变长/非 POD 数据（`Ast::ExprPtr` 树、`std::string lib_name/symbol_name`、`IntrinsicSpec`），无法直接平铺在栈槽中。

因此，`ProtoDesc` 复用与 `Shape`（`ShapeArena`）、`Symbol`（`SymbolPool`）、`Prototype`（`PrototypeArena`）完全同构的驻留模式：
- 主体存放在地址稳定、只增不减的 `ProtoDescArena`（`std::deque<ProtoDescObject>`）；
- Lang 栈值仅持有 8B 不可变 opaque handle，可自由拷贝、装入 struct、跨 `#block` 传递、并在 `reify_ast_value` 时无损导出回 `AstValue`。

```cpp
// compiler/runtime/ProtoDesc.h (概念设计)
struct AstProtoDesc   { Ast::ExprPtr ast; };
struct IntrinsicDesc  { IntrinsicSpec spec; };
struct FfiExternDesc  { std::string lib_name, symbol_name; uint64_t args_shape, ret_shape; SymbolId cc; };
struct FfiBindPtrDesc { SymbolId fn_slot; uint64_t args_shape, ret_shape; SymbolId cc; };

struct ProtoDescObject {
    std::variant<AstProtoDesc, IntrinsicDesc, FfiExternDesc, FfiBindPtrDesc> payload;
};
```

### 2.2 `PrototypeObject` 收口为唯一实体：`NativeProto`

为了消除 `PrototypeObject` 中最后残留的 `AstProto` 变体（避免解释器协程执行与同步 C++ 执行在 `Prototype` 层面分裂），同时保持同步热路径（AOT、Intrinsic、FFI）**零协程帧堆分配**：

1. 将轻量级、仅依赖 `<coroutine>` 与 `EvalOutcome` 的 `EvalTask`（~50 行纯头文件）下沉至 `compiler/runtime/EvalTask.h`（不引入 `runtime -> eval` 反向依赖）。
2. 定义轻量的返回载体 `EvalStep`（同步结果或待 `co_await` 的 `EvalTask`）：
   ```cpp
   struct EvalStep {
       std::variant<EvalOutcome, EvalTask> body;
       static EvalStep sync(EvalOutcome out) noexcept { return {std::move(out)}; }
       static EvalStep async(EvalTask task) noexcept { return {std::move(task)}; }
   };

   using NativeFn = std::function<EvalStep(RuntimeContext&)>;

   struct PrototypeObject {
       std::string extern_name;
       NativeFn fn;
   };
   ```
3. **两类执行路径统一归口**：
   - **同步可执行体（AOT 机器码、Intrinsic、FfiExtern、FfiBindPtr、宿主能力）**：直接返回 `EvalStep::sync(outcome)`，**零堆分配、零协程开销**。
   - **解释器 AST 执行体**：`Evaluator` 实例化 `AstProtoDesc` 时，生成普通的 `PrototypeObject`，其 `fn` 捕获 `(Evaluator*, Ast::ExprPtr)` 并返回 `EvalStep::async(ev->eval_expr(ast))`；`Evaluator::eval_proto` 统一驱动 `if (auto* t = std::get_if<EvalTask>(&step.body)) co_return co_await std::move(*t);`。
   - **AOT 运行时（`eval_sync_proto`）**：永远只命中 `EvalOutcome` 分支（无解释器参与）。

由此，`PrototypeArena` 彻底成为单一实体的可执行代码池，不再包含 `AstProto`、`IntrinsicProto`、`FfiProto`、`FfiBindPtrProto` 四个描述性变体，`FfiDispatchCache::call_extern` 也可一并删除。

### 2.3 显式实例化原语与 `^expr` 语法展开

引入 1 个新的 Core Builtin `#proto(desc)`（`BuiltinKind::Proto`，与 `#shape(val)` 命名对称，接收 1 个 `ProtoDesc` 参数，返回 `Prototype`）：

- **执行语义（幂等实例化）**：
  - 内部维护 `desc_addr -> proto_addr` 缓存，对同一 `ProtoDesc` 多次实例化幂等返回同一个 `Prototype` handle（避免循环内重复分配与重复 `dlopen`）。
  - `AstProtoDesc` → 解释器包装为返回 `EvalStep::async` 的 `NativeProto`；LLVM AOT 编译期降级为 `@lang_proto_*` 并注册为 `NativeProto`。
  - `IntrinsicDesc` → 绑定 `eval_intrinsic(rt, spec)` 的 `NativeProto`（LLVM AOT 编译期直接内联 bitcode / 发射 IR）。
  - `FfiExternDesc` → 立即执行 `dlopen` + `dlsym` + `ffi_prep_cif`，产出 `NativeProto`（缺失库/符号在此刻立即报错）。
  - `FfiBindPtrDesc` → 产出两阶段 binder `NativeProto`（被 `#evaluate` 时读 `#this.<fn_slot>` 并 `bind_fn_ptr` 返回最终 `NativeProto`）。
- **`^expr` 零魔法展开**：
  - `^expr` 本身只是 Layer 0/1 的语法糖，不具备任何特殊运行时语义；
  - 语法层将 `^expr` 直接展开为 `BuiltinExpr(#proto, { ValueExpr(AstProtoDesc{expr}) })`；
  - 现有全部 `#branch(c, ^(a), ^(b))`、`#block(^(...), ...)`、lambda 写法在源码层面**零改动**。

### 2.4 FFI 启动期解析与 `libc.lang` 的归宿

- **彻底废除 `Evaluator::preload_ffi_externs` 与 `preloaded_ffi_protos_`**：
  - `Evaluator` 回归纯粹的单一语义，不再存在“预加载模式 vs 非预加载模式”的语义分裂；
  - `AstValue` 求值 `ValueExpr(FfiExternDesc)` 永远只返回 `ProtoDesc`（`proto_desc_shape`），绝不隐式触发 `dlopen`。
- **目标程序“启动即解析 FFI”的实现方式**：
  - `libc.lang`（及 `stage_target.lang`）在向目标 AST 注入 `libc_desc`（包含所有 C 符号的 `FfiExternDesc`）的同时，在目标 AST 入口前导注入一段初始化代码，显式将 `libc_desc` 逐项实例化为 `libc` struct（持有 `NativeProto`）；
  - **效果等价于加载期链接**：
    1. 缺库/缺符号在用户业务代码第一行之前即刻暴露；
    2. 业务代码热路径调用 `libc.malloc` / `libc.strlen` 直接 `#evaluate(NativeProto)`，零 `dlsym`、零查表；
    3. 条件分支里的 `FfiExternDesc` 天然获得按需加载能力。
- **LLVM AOT 编译期提升（优化）**：
  - 当 LLVM 后端看到 `#proto(const_desc)` 的入参经 `AstConstProp` 确定为常量 `ProtoDesc` 时：
    - `AstProtoDesc` / `IntrinsicDesc`：直接静态单态化调用，零运行时实例化开销；
    - `FfiExternDesc`：可将实例化提升（hoist）至 `lang_module_const_init` 一次性执行（或在指令处幂等执行）。

---

## 3. `AstConstProp` 与 `StaticAnalysis` 适配设计

`AstConstProp` 需要同步适配 `ProtoDesc` 与 `#proto`，确保 RFC-006 的静态单态化与静态帧优化**零退化**：

1. **`ValueExpr(ProtoDescVal)`**：
   - 作为普通纯常量值（`Runtime::Value`，`shape = proto_desc_shape`）在抽象域中传播；
   - 可无损放进 struct、经 `#field` / `#deref` 追踪、并允许被 `AstConstPropRewriter` 常量折叠回 AST（因为 `reify_ast_value` 接受 `proto_desc_shape`）。
2. **抽象求值 `#proto(arg)` 与 `SymbolicProto` 格元素**：
   - 在 `AbstractValue` 格中新增轻量变体 `struct SymbolicProto { const Runtime::ProtoDescObject* desc = nullptr; };`（`shape_layout()` 恒返回 `prototype_shape`，`is_const()` 恒为 `false`）；
   - 当 `arg` 是常量 `ProtoDesc`（`proto_desc_shape`）时，`#proto(arg)` 产出 `SymbolicProto{desc}`（**绝不 `dlopen`**），纯度对 `AstProtoDesc`/`IntrinsicDesc`/`FfiBindPtrDesc` 继承 `args_pure`，对 `FfiExternDesc` 为 `false`（可能因缺符号 trap）；
   - `join_values(SymbolicProto{a}, SymbolicProto{b})`：相同保留，不同降级为 `ShapedValue{prototype_shape}`；
   - **关键不变量**：因 `SymbolicProto` 不是 `Runtime::Value`（`is_const() == false`），`AstConstPropRewriter` 天然不会将其折叠为 `ValueExpr(Prototype)`；而 `#evaluate`/`#block`/`#branch`、`StaticAnalysis` 与 `LlvmBackend` 直接通过 `SymbolicProto::desc` 静态单态化（零退化）。
3. **FFI 返回 Shape 推导**：
   - `#evaluate(proto)` 查到 `proto` 对应 `FfiExternDesc` 时，弱化可变槽位并返回 `AbstractValue::shaped(ret_shape)`；对应 `FfiBindPtrDesc` 时返回 `AbstractValue::shaped(prototype_shape)`，与现有行为完全一致。

---

## 4. 编译期 FFI 与命名定案

- **Builtin 命名定案**：`#proto(desc)`（`BuiltinKind::Proto`），与 `#shape(val)` 命名风格对称。
- **编译期 FFI 完全保留且更统一**：
  - `capabilities.ffi.extern_symbol` 统一只返回纯描述 `ProtoDesc`（不加载）；
  - 编译期脚本若需立刻调用宿主机 C 函数（如 `build.lang` 调 `chmod`），只需对返回的描述调用 `#proto(desc)` 实例化为宿主机 `NativeProto` 后 `#evaluate`；
  - 若需跨平台 Staging 进目标 AST（如 `libc.lang`），则直接 `ast.value(desc)` 嵌入目标 AST，由目标程序入口调用 `#proto(desc)`。
  - 无需额外发明 `load_symbol`，编译期与运行期共用完全同一套 `extern_symbol` + `#proto` 原语。

---

## 5. 分阶段实施路线（待定稿后执行）

1. **Phase 1（Runtime & AST 基础）**：引入 `EvalTask.h`、`EvalStep`、`ProtoDescArena` 与 `proto_desc_shape`；将 `PrototypeObject` 收口为唯一 `NativeProto`；新增 Core Builtin `#proto`。
2. **Phase 2（`AstConstProp` & `StaticAnalysis` & `LlvmBackend` 适配）**：适配 `ProtoDesc` 常量传播与 `#proto` 单态化解析；LLVM 后端支持常量 `ProtoDesc` 静态降级与 FFI 提升。
3. **Phase 3（语法层 & Stdlib 迁移）**：Layer 0/1 将 `^expr` 展开为 `#proto(AstProtoDesc{expr})`；`libc.lang` 与 `stage_target.lang` 迁移为注入 `libc_desc` + 入口实例化；删除 `preload_ffi_externs`、`preloaded_ffi_protos_` 与 `FfiDispatchCache::call_extern`。
