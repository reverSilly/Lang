# RFC-007: `ProtoDesc` 与 `Prototype` 实体分离及显式实例化

- **状态**：Accepted（待分阶段实施）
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

内置 Shape 集合由 12 个扩展为 13 个：新增 `lang_builtin_shape_proto_desc`（`SH_PROTO_DESC`，带独立零字节 tag `{"__proto_desc_tag", 8, 0}` 以防止 `ShapeArena` 结构去重时与 `prototype_shape` / `handle_shape` / `symbol_shape` 碰撞），同步更新 `ShapeArena`、`AstIndex`、`LlvmConstTable` 及 `capabilities.constants.proto_desc_shape`。

#### 为什么引入 `ProtoDescArena` 与规范去重（Interning）？
Lang 的线性栈内存模型（`FrameStack` / `scratch`）要求所有栈值都是**固定大小、POD、可按字节 `memcpy` 拷贝且无析构函数**的值。而代码描述包含变长/非 POD 数据（`Ast::ExprPtr` 树、`std::string lib_name/symbol_name`、`IntrinsicSpec`），无法直接平铺在栈槽中。

因此，`ProtoDesc` 复用与 `Shape`（`ShapeArena`）、`Symbol`（`SymbolPool`）、`Prototype`（`PrototypeArena`）完全同构的驻留模式：
- 主体存放在地址稳定、只增不减的 `ProtoDescArena`（`std::deque<ProtoDescObject>`）；
- **规范去重（Interning）**：`ProtoDescArena` 按规范 key（`Ast::Expr*` 指针 / `IntrinsicSpec` / `FfiBinding` / `FfiBindPtrSpec` / `LangAotProtoFn`）去重驻留，确保循环中重复求值 `ValueExpr(ProtoDesc)` 始终返回同一 `desc_addr`，避免 arena 泄漏并保证 `#proto` 缓存命中；
- Lang 栈值仅持有 8B 不可变 opaque handle，可自由拷贝、装入 struct、跨 `#block` 传递、并在 `reify_ast_value` 时无损导出回 `AstValue`。

```cpp
// compiler/runtime/ProtoDesc.h (概念设计)
struct AstProtoDesc   { Ast::ExprPtr ast; };
struct IntrinsicDesc  { IntrinsicSpec spec; };
struct FfiExternDesc  { std::string lib_name, symbol_name; uint64_t args_shape, ret_shape; SymbolId cc; };
struct FfiBindPtrDesc { SymbolId fn_slot; uint64_t args_shape, ret_shape; SymbolId cc; };
struct AotFnDesc      { std::string name; void* fn_ptr = nullptr; }; // 仅 AOT 运行期动态 #proto 使用

struct ProtoDescObject {
    std::variant<AstProtoDesc, IntrinsicDesc, FfiExternDesc, FfiBindPtrDesc, AotFnDesc> payload;
};
```

### 2.2 `PrototypeObject` 收口为唯一实体：`NativeProto`（无状态 `Evaluator`）

为了消除 `PrototypeObject` 中最后残留的 `AstProto` 变体（避免解释器协程执行与同步 C++ 执行在 `Prototype` 层面分裂），同时保持同步热路径（AOT、Intrinsic、FFI）**零协程帧堆分配**并避免 `Evaluator*` 悬垂指针：

1. 将轻量级、仅依赖 `<coroutine>` 与 `EvalOutcome` 的 `EvalTask`（~50 行纯头文件）下沉至 `compiler/runtime/EvalTask.h`（不引入 `runtime -> eval` 反向依赖）。
2. 将 `Evaluator` 唯一剩余的协程切换状态 `child_exception_` 迁入 `RuntimeContext::pending_coro_exception`（与 `active_coro`、`pending_reclaim_coro` 并列），并删除 `preloaded_ffi_protos_`。至此 **`Evaluator` 成为完全无状态的执行驱动器**，重入场景（如 `syntax.parse` 回调）无需担心临时 `Evaluator` 生命周期。
3. 定义轻量的返回载体 `EvalStep`（同步结果或待 `co_await` 的 `EvalTask`）：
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
4. **两类执行路径统一归口**：
   - **同步可执行体（AOT 机器码、Intrinsic、FfiExtern、FfiBindPtr、宿主能力）**：直接返回 `EvalStep::sync(outcome)`，**零堆分配、零协程开销**。
   - **解释器 AST 执行体**：`Evaluator` 实例化 `AstProtoDesc` 时，生成普通的 `PrototypeObject`，其 `fn` 仅捕获 `Ast::ExprPtr`（不捕获 `Evaluator*`），调用无状态的 `Eval::eval_ast_proto(rt, ast)` 并返回 `EvalStep::async(...)`；`Evaluator::eval_proto` 统一驱动 `if (auto* t = std::get_if<EvalTask>(&step.body)) co_return co_await std::move(*t);`。
   - **AOT 运行时（`eval_sync_proto`）**：永远只命中 `EvalOutcome` 分支（无解释器参与）。

由此，`PrototypeArena` 彻底成为单一实体的可执行代码池，不再包含 `AstProto`、`IntrinsicProto`、`FfiProto`、`FfiBindPtrProto` 四个描述性变体，`FfiDispatchCache::call_extern` 也可一并删除。

### 2.3 显式实例化原语、`capabilities.ast` 正交化与语法展开

引入 1 个新的 Core Builtin `#proto(desc)`（`BuiltinKind::Proto`，与 `#shape(val)` 命名对称，接收 1 个 `ProtoDesc` 参数，返回 `Prototype`）：

- **执行语义（幂等缓存实例化）**：
  - 内部维护 `desc_addr -> proto_addr` 缓存（并附带只读反查表 `proto_addr -> desc_addr` 供 `lang_inspect` 等诊断工具使用，不污染 `PrototypeObject`）：对同一 `ProtoDesc` 多次调用 `#proto(desc)` 返回同一个 `Prototype` handle，不会重复分配 `PrototypeObject` 或重复执行 `dlopen`/`dlsym`/`ffi_prep_cif`。
  - `AstProtoDesc` → 解释器包装为返回 `EvalStep::async` 的 `NativeProto`；LLVM AOT 编译期降级为 `@lang_proto_*` 并注册为 `NativeProto`。
  - `IntrinsicDesc` → 绑定 `eval_intrinsic(rt, spec)` 的 `NativeProto`（LLVM AOT 编译期直接内联 bitcode / 发射 IR）。
  - `FfiExternDesc` → 立即执行 `dlopen` + `dlsym` + `ffi_prep_cif`，产出 `NativeProto`（缺失库/符号在此刻立即报错）。
  - `FfiBindPtrDesc` → 产出两阶段 binder `NativeProto`（被 `#evaluate` 时读 `#this.<fn_slot>` 并 `bind_fn_ptr` 返回最终 `NativeProto`）。
  - `AotFnDesc` → AOT 运行期动态 `#proto` 路径，将已编译的 `LangAotProtoFn` 包装为 `NativeProto`。
- **`capabilities.ast` 正交收敛**：
  - 删除原有的 `ast.proto` 与 `ast.to_proto`，统一收敛为唯一的 **`capabilities.ast.proto_desc(ast) -> ProtoDesc`**；
  - 构造 `ValueExpr(AstProtoDesc)` 直接复用 `ast.value(val: ast.proto_desc(ast))`；
  - 构造 `#proto(...)` 直接复用 `ast.builtin(kind: proto, 0: ...)`；
  - 所有可跨阶段的能力工厂（`capabilities.intrinsics.*`、`field_map.*`、`shapes.*`、`symbols.*`、`cli.*`、`ffi.*`）统一返回 `ProtoDesc`。
- **Layer 1 两个正交前缀（在 `boot0.lang` 注册于 `fe_boot1`）**：
  - `` `expr ``（`ProtoDesc` 字面量，将 `` ` `` 加入 `Delimiter`）：展开为 `ValueExpr(AstProtoDesc{expr})`，供跨阶段元编程（`core_syntax.lang`、`mem.lang` 等）直接 `ast.value` 抬升；
  - `^expr`（`Prototype` 语法糖）：展开为 `BuiltinExpr(#proto, { ValueExpr(AstProtoDesc{expr}) })`，现有全部 `#branch(c, ^(a), ^(b))`、`#block(^(...), ...)`、lambda 写法在业务源码层面**零改动**。

### 2.4 跨阶段 Staging 分工（`libc` / `cli` / `mem` / `raii`）与 LLVM AOT 闭合

- **彻底废除 `Evaluator::preload_ffi_externs` 与 `preloaded_ffi_protos_`**：
  - `Evaluator` 回归纯粹的单一语义，不再存在“预加载模式 vs 非预加载模式”的语义分裂；
  - `AstValue` 求值 `ValueExpr(FfiExternDesc)` 永远只返回 `ProtoDesc`（`proto_desc_shape`），绝不隐式触发 `dlopen`。
- **跨阶段传递与实例化分工（统一原则：跨阶段只传 `ProtoDesc`，运行期按作用域模型 `#proto` 实例化）**：
  1. **有词法根帧可依赖的运行期标准模块（`libc` / `cli` / `mem`）**：
     - `libc.lang`、`mem.lang` 与 `capabilities.cli` 在编译期分别导出纯描述结构 `libc_desc`、`mem_desc`、`cli_desc`（仅含 `ProtoDesc` 与纯数据，零 `Prototype`）；
     - `stage_target.lang` 在目标 AST 入口前导一次性 `#proto()` 实例化并绑定至根帧：`libc`（确保缺失 C 符号在用户代码第一行之前即刻暴露）、`cli`、以及 `mem`（顶层包装为标准 Layer 1 闭包 `{ __env: d.__env, __code: #proto(d.__code) }`）；
     - 用户业务代码按现行词法作用域（块内 `__parent` / 函数内显式捕获）访问 `libc`/`cli`/`mem`，热路径直接 `#evaluate(NativeProto)`，且 `functions.lang` 的普通闭包约定 `{ __env, __code: Prototype }` **无需任何妥协**。
  2. **无词法根帧可依赖的自包含站点（`raii.lang` 注入站点 & `mem.lang` 内部函数体）**：
     - 因 Layer 1 函数帧不含指向根帧的 `__parent`，且独立 Layer 1 测试不经 `stage_target.lang`，`raii.lang` 注入的 `$ptr` / `=` / `{}` / `break` 站点不能依赖根帧 `$.mem`；
     - 每个 RAII 站点按需嵌入自身用到的单个 `ProtoDesc` 条目（如 Deref 嵌 `is_pod_desc`、Assign 嵌 `move_into_desc`，顺带消除原先巨型嵌套 `raii_ops`），就地以 `#block(#proto(desc.__code), ..., __fn_env, desc.__env, ...)` 调用；
     - `mem.lang` 内部函数体读取 `__fn_env` 中传入的 `IntrinsicDesc` 或同模块 `*_desc` 时，统一写 `#evaluate(#proto(...))` / `#block(#proto(target.__code), ...)`（而 `mem.clone` 调用用户自定义 `__clone` 钩子时仍按普通 `{ __env, __code: Prototype }` 闭包调用）；
     - **零额外开销**：解释器下 `ProtoDescArena` 去重保证 `desc_addr` 唯一，`#proto(...)` 命中 `desc_addr -> proto_addr` 缓存 O(1) 复用；`AstConstProp` + LLVM AOT 下全部折叠为 `SymbolicProto` 并静态单态化，生成的机器码中零 `#proto` 调用与零查表。
  3. **编译期 AST 构造内联（`ops.lang` / `types.lang` / `literals.lang`）**：
     - CST handler 直接通过 `c_ast.value(intrinsic_desc)` 嵌入 `ValueExpr(IntrinsicDesc)`，外包 `#evaluate(#proto(...))` 拼入目标 AST。
- **LLVM AOT 静态与动态双路径闭合**：
  - **静态路径（`#proto(const_desc)`）**：当 `AstConstProp` 给出 `SymbolicProto{desc}` 时，`AstProtoDesc`/`IntrinsicDesc` 直接静态单态化调用（零运行时实例化开销）；`FfiExternDesc` 可提升至 `lang_module_const_init` 或在指令处幂等执行。
  - **动态路径（`#proto(dyn_desc)`）**：当 `ProtoDesc` 逃逸进运行时 struct/数组/分支并被动态 `#proto` 时，AOT 模块在 `lang_module_const_init` 中为逃逸的 `AstProtoVal`/`IntrinsicVal` 注册 `AotFnDesc{fn_ptr}`，为 `FfiExternVal`/`FfiBindPtrVal` 注册对应 `ProtoDesc`；运行期调用 `lang_rt_make_proto(ctx, desc_val)`（包裹 `aot_try`）按 `desc_addr` 查缓存并实例化为 `NativeProto`，无需解释器或 AST 参与。

---

## 3. 优化器、静态分析与周边设施适配

`AstConstProp`、`AstInline`、`StaticAnalysis` 与 `AstIndex` 需要同步适配 `ProtoDesc` 与 `#proto`，确保 RFC-006 的静态单态化与静态帧优化**零退化**：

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
4. **周边设施同步改造**：
   - **`AstInline.cpp`**：`match_direct_proto_val` 改为匹配 `BuiltinExpr(Proto, {ValueExpr(AstProtoVal)})`，克隆 `#block`/`#branch` 分支体时重新包裹 `#proto(...)`。
   - **`AstConstPropRewriter.cpp`**：`rewrite_proto_target` 改为读取 `SymbolicProto` 并重写为 `#proto(ValueExpr(AstProtoVal{rw}))`。
   - **`StaticAnalysis.cpp` & `static_analysis.dl`**：`resolve_cp_proto` 改为从 `SymbolicProto` 映射到 `AstIndex`；`static_analysis.dl` 新增 `#define K_PROTO 21`。
   - **`AstIndex` & `BinarySerializer`**：`AstProtoVal`/`IntrinsicVal`/`FfiExternVal`/`FfiBindPtrVal` 的 shape 统一改为 `SH_PROTO_DESC`；pre-stable 阶段 `BinarySerializer` 随 `BuiltinKind::Proto` 直接演进，不维护旧版本兼容。
   - **`lang_inspect`**：`--entry <sym>` 同时支持读取 `ProtoDesc`（`proto_desc_shape`）与经 `#proto` 缓存反查 `Prototype` 的来源 `AstProtoDesc`。

---

## 4. 编译期 FFI 与命名定案

- **Builtin 命名定案**：`#proto(desc)`（`BuiltinKind::Proto`），与 `#shape(val)` 命名风格对称。
- **编译期 FFI 完全保留且更统一**：
  - `capabilities.ffi.extern_symbol` 统一只返回纯描述 `ProtoDesc`（不加载）；
  - 编译期脚本若需立刻调用宿主机 C 函数（如 `build.lang` 调 `chmod`），只需对返回的描述调用 `#proto(desc)` 实例化为宿主机 `NativeProto` 后 `#evaluate`；
  - 若需跨平台 Staging 进目标 AST（如 `libc.lang`），则直接 `ast.value(desc)` 嵌入目标 AST，由目标程序入口调用 `#proto(desc)`。
  - 无需额外发明 `load_symbol`，编译期与运行期共用完全同一套 `extern_symbol` + `#proto` 原语。

---

## 5. 分阶段实施路线

1. **Phase 1（Runtime & AST 基础）**：引入 `EvalTask.h`、`EvalStep`、`ProtoDescArena`（带规范去重）与 `proto_desc_shape`（含 `__proto_desc_tag`）；将 `child_exception_` 迁至 `RuntimeContext` 使 `Evaluator` 无状态；将 `PrototypeObject` 收口为唯一 `NativeProto`；新增 Core Builtin `#proto`。
2. **Phase 2（`AstConstProp` & `AstInline` & `StaticAnalysis` & `LlvmBackend` 适配）**：适配 `ProtoDesc` 常量传播、`SymbolicProto` 单态化、`AstInline` / `StaticAnalysis` 模式匹配；LLVM 后端支持静态单态化与动态 `lang_rt_make_proto` 双路径闭合。
3. **Phase 3（语法层 & Stdlib 迁移）**：`boot0.lang` 注册 `` `expr `` 与 `^expr`，`capabilities.ast` 收敛为 `proto_desc`；`libc.lang`、`mem.lang`、`raii.lang`、`ops.lang` 与 `stage_target.lang` 完成迁移；删除 `preload_ffi_externs`、`preloaded_ffi_protos_` 与 `FfiDispatchCache::call_extern`。
