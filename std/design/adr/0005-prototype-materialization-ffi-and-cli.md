# ADR-0005: 描述层与物化层分离、FFI 物化语义收口及 CLI 参数内建化

- **状态**：Accepted（Step 1–3 已落地；Step 4 追踪于 Issue #97）
- **日期**：2026-12-08
- **关联文档**：`std/design/CORE_SPEC.md`、`std/design/STATIC_ANALYSIS.md`、`std/design/adr/0001-phase2-llvm-aot.md`、`std/design/adr/0003-static-shape-rodata-and-embedded-bc.md`

---

## 1. 背景与问题

在 RFC-006（`AstConstProp` 驱动 Soufflé 静态分析与 LLVM 静态帧代码生成）落地并跑通全量 LLVM AOT E2E 测试的过程中，暴露出运行时与跨阶段模型中的四处架构不自洽：

1. **隐式注入根帧 `args` 破坏根帧闭世界假设**：
   - 当前 `install_cli_args` 在程序执行前向根帧 `#this`（`frame_id == 0`）隐式绑定一个运行时动态构造的 `args` 结构体。
   - 由于该绑定无法由 AST 描述，`AstConstProp` 被迫在 `K::Field` 中硬编码特判 `sf->frame_id == 0 && *sym == "args"`，防止 `#field(#this, args)` 被误折叠为空指针；同时每个程序启动都必须承担构造临时帧与动态 `ShapeLayout` 的开销。
2. **描述性代码与进程内可执行体在 `Prototype` 层职责混杂**：
   - 在语义本意上，运行期的 `Prototype` 本质只有一种——即 `NativeProto` 所代表的 `(RuntimeContext&) -> EvalOutcome{Value, is_break}`（一段可操作环境与控制流的可执行代码）。
   - `AstProto`、`IntrinsicProto`、`FfiProto`、`FfiBindPtrProto` 之所以存在，是为了跨进程序列化（Staging）以及向编译器/静态分析暴露内部结构（Defunctionalization）。但当前实现没有明确划分“描述层”和“物化层”以及各自的物化时机。
3. **`FfiProto` 隐式懒解析与 `FfiBindPtrProto` 显式两阶段割裂**：
   - `FfiBindPtrProto` 在运行期显式 `#evaluate` 产出已绑定地址的不可跨阶段原型；而 `FfiProto` 却把 `dlopen`/`dlsym` 解析藏在 `FfiDispatchCache::call_extern` 内部，每次调用都经过 `syms` / `cifs` 哈希查表，既模糊了“静态外部符号”与“运行期动态加载”的边界，也阻碍了 LLVM 后端的直接 `declare @sym` 优化。
4. **`BoundFfiProto` 与 `NativeProto` 冗余重叠（及 `AstConstProp` 误判）**：
   - `BoundFfiProto` 与 `NativeProto` 同属“当前进程内已绑定真实地址、不可跨阶段嵌入 AST”的物化层原型；同时 `AstConstProp.cpp` 将 `FfiBindPtrProto` 的求值返回类型误判为 C 函数的 `ret_shape_addr`，而实际返回的是 `prototype_shape`。

---

## 2. 核心架构原则：描述层 vs 物化层

在语言表面，Lang 继续保留统一的 `Prototype` 抽象（保证 `#branch`、`#block` 及编译期/运行期同构多阶段编程的简洁性）；但在**编译器与运行时实现层**，严格区分**描述层（Stageable Specs）**与**物化层（Materialized Handles）**。

这一分层与 `Shape`、`Symbol` 在现有后端中的物化路径完全同构：

| 类别 | 描述层（AST / 可跨进程序列化） | 物化层（进程内句柄 / 不可再进 AST） | LLVM Backend 物化时机 | Interpreter / Stub Backend 物化时机 |
| :--- | :--- | :--- | :--- | :--- |
| **`Shape`** | `ShapeVal`（纯值 `AstShape` 树） | `ShapeLayout*`（`ShapeArena` 驻留句柄） | 编译期生成 `.rodata` + 启动期 `lang_module_const_init` 注册 | AST 加载/首次求值时 `intern_ast_shape` 驻留 |
| **`Symbol`** | `SymbolVal`（字符串名称） | 64-bit 内容哈希 `SymbolId` + 反查表 | 编译期算出哈希 + 启动期 `lang_rt_intern_sym` 登记 | AST 加载/首次求值时 `symbols.intern` 驻留 |
| **`AstProto`** | `AstProtoVal`（`ExprPtr`） | `NativeProto`（AOT 机器码）或解释器执行体 | 编译期降级为 `lang_proto_*` + 启动期 `lang_rt_register_aot_proto` | 由解释器直接解释（或加载期封装） |
| **`IntrinsicProto`** | `IntrinsicVal`（纯数据原语规格） | 内置 `NativeProto` / 原生指令 | 编译期直接内联 bitcode / 发射 `call`；逃逸成值时启动期注册为 `NativeProto` | 由 `eval_intrinsic` 直接分派至内置 C++ 实现 |
| **`FfiExternProto`** | `FfiExternVal`（`lib`, `sym`, `abi`） | **`NativeProto`**（见决策 1 & 2） | **启动期 / 链接期物化**（`declare @sym` 或 `lang_module_const_init` 一次性解析为 `NativeProto`） | **AST 加载启动期物化**（一次性解析为 `NativeProto`） |
| **`FfiBindPtrProto`** | `FfiBindPtrVal`（`fn_slot`, `abi`） | **`NativeProto`**（见决策 1 & 3） | **运行期物化**（`#evaluate(binder)` 读取 8B 函数指针，配对静态 trampoline / `PreparedCif*` 产出 `NativeProto`） | **运行期物化**（`#evaluate(binder)` 读取 8B 函数指针，产出 `NativeProto`） |

**核心不变量**：
- 跨阶段边界（`reify_ast_value`）仅允许描述层值进入 Standalone AST；
- 一切已物化、绑定当前进程地址的可执行体统一归口为 `NativeProto`，严格禁止回流 AST。

---

## 3. 核心设计决策

### 决策 1：删除 `BoundFfiProto`，将其合并入 `NativeProto`

- 将 `PrototypeObject::payload` 从 6 个变体精简为 **5 个变体**：
  - **描述层（4 个，全部可进 AST）**：`AstProto`、`IntrinsicProto`、`FfiProto`（`FfiExtern`）、`FfiBindPtrProto`
  - **物化层（1 个，唯一不可进 AST）**：`NativeProto`
- `BoundFfiProto` 本质上只是“因外部 C 函数无法直接接收 `RuntimeContext&` 而生的适配器”，其生命周期、stageability 与执行契约均属于 `NativeProto`。
- 物化 FFI 函数时，预先完成 `ffi_prep_cif` 并将 `(void* fn_ptr, const PreparedCif* cif)` 捕获进 `NativeProto`，热路径调用直接执行 `invoke_prepared(rt, *cif, fn_ptr)`，零哈希查表。
- **同步修正 `AstConstProp`**：对 `FfiBindPtrProto` 的 `#evaluate` 抽象求值应返回 `AbstractValue::shaped(prototype_shape)`（并仅读取槽位，不弱化无关可变槽或按规范保守处理），而非误返回 C 函数的 `ret_shape_addr`。

### 决策 2：确立 `FfiExternProto` 为“启动期 / 链接期物化”的外部符号语义

- `FfiExternProto`（`capabilities.ffi.extern_symbol`）的正式语义为**程序静态依赖的外部链接符号**（等价于 C `extern` / ELF 加载期符号解析），而非“隐式懒加载 `dlopen` 包装”。
- **各后端对齐策略**：
  - **LLVM AOT Backend**：支持两种等价实现——（近期）在 `lang_module_const_init` 中一次性 `dlopen`/`dlsym` + `ffi_prep_cif` 物化为 `NativeProto`；（进阶，对齐 ADR-0001 §3.2）直接发射 LLVM `declare @<sym>` 与原生 C ABI `call` 交由链接器 `ld` 静态/动态重定位，消除运行期 `dlsym` 与 `libffi` 开销。
  - **Stubbed Interpreter Backend（`lang_stub`）**：在反序列化加载 AST 的启动阶段，一次性将模块内的 `FfiExternVal` 解析并物化为 `NativeProto`。
  - **编译期解释器**：求值或加载时物化，之后执行路径不再出现 `FfiDispatchCache::call_extern` 隐式解析。
- 由此，程序启动完成后运行期不再残留未解析的 `FfiProto`，符号缺失错误在链接/启动阶段即刻暴露，热路径零符号表查找。

### 决策 3：运行期动态库加载由标准库组合实现，`FfiBindPtrProto` 保持编译期固定 ABI

- **为什么 `FfiBindPtrProto` 要求 ABI 在编译期固定（历史与架构依据）**：
  - 按 ADR-0001 §3.2 与旧设计文档 `10-ffi-and-capabilities.md`，固定 ABI 是为了让 LLVM AOT 后端能为间接函数指针静态生成原生机器码 trampoline（`call rax`），从而使独立 AOT 二进制**彻底摆脱 `libffi` 运行时依赖**。
  - 这与真实的动态加载场景（C 的 `dlsym` 强转函数指针、Rust 的 `libloading::Symbol<fn(...)>`、虚表/回调指针）完全一致：函数地址在运行期获取，但接口签名（ABI）在编译期已知。
  - 对于极少数“连 ABI 都必须在运行期动态构造”的纯反射场景（类似 Python `ctypes`），用户可通过 `FfiExternProto` 将 `libffi` 本身作为普通外部 C 库引入，无需污染核心原语的零依赖目标。
- **跨平台标准库 `dynlib` 实现方式（编译期条件 Staging）**：
  - 由于 `FfiExternProto` 在启动期物化，同一份目标 AST 不应同时包含不同操作系统的专有加载符号。
  - 标准库（如 `lib/std/dynlib.lang`）在**编译期**依据目标平台 `target.os`（`linux` / `macos` / `windows`）做条件 Staging：
    - `linux` / `macos`：仅 stage `dlopen`、`dlsym`、`dlclose`（`FfiExternProto`）及平台 `RTLD_LAZY` 常量；
    - `windows`：仅 stage `kernel32.dll` 的 `LoadLibraryA`、`GetProcAddress`、`FreeLibrary`（`FfiExternProto`）。
  - 两者向上暴露统一的 `dynlib.open` / `dynlib.sym` / `dynlib.close` 接口，获取 8B 裸函数指针后交由 `FfiBindPtrProto` 在运行期物化为 `NativeProto`。

### 决策 4：将 CLI `args` 迁入 `RuntimeIntrinsicKind`，恢复根帧闭世界

- 命令行参数是所有后端运行时（`lang`、`lang_stub`、`liblang_aot_rt`）共享的基础进程状态，本质上属于**内置 `NativeProto` 的可序列化编号（`RuntimeIntrinsicKind`）**，与 `SymbolByteLen`、`SymbolToBytes`、`InternShape` 同构。
- **具体方案**：
  1. 在 `lang_rt_core` 中保存进程启动时由各入口（`main.cpp`、`stub_main.cpp`、`AotBridge.cpp`）注入的 `(argc, argv)` 切片，彻底删除 `install_cli_args` 向根帧 `#this` 构造并绑定 `args` 结构体的逻辑。
  2. 新增两个 `RuntimeIntrinsicKind`（由编译期 `capabilities.cli` 暴露为 `IntrinsicProto`，可无损 stage 为 `IntrinsicVal`）：
     - `CliArgCount`：无输入槽，返回 `raw8`（`u64` 参数个数）；
     - `CliArgAt`：输入槽 `index: raw8`，返回 `RawBytes`（越界 trap，与 `BytesAt` / `FieldMapAt` 保持 `may_oob = true` 一致）。
  3. **`AstConstProp` 处理**：将 `CliArgCount` / `CliArgAt` 标记为**不可常量折叠（非纯/运行期输入）**，仅推导其返回 `Shape`（`raw8` / 未知长度 `RawBytes`），并**彻底删除 `AstConstProp.cpp` 中 `frame_id == 0 && *sym == "args"` 的名称特判**。
  4. **三端一致**：编译期解释器（`start.lang` / `build_llvm.lang`）、`lang_stub` 与 `LlvmBackend`（调用 `lang_rt_cli_argc` / `lang_rt_cli_arg_at`）共用完全一致的语义，零 `dlsym`、零 `libffi`、零启动期动态帧开销。

---

## 4. 实施路线图（可分步独立落地）

1. **Step 1（低风险清理）**：删除 `BoundFfiProto`，合并入 `NativeProto`；修复 `AstConstProp.cpp` 中 `FfiBindPtrProto` 的返回 Shape 推导。
2. **Step 2（闭世界修复）**：在 `RuntimeIntrinsicKind` 中引入 `CliArgCount` / `CliArgAt`，迁移 `start.lang`、`build_llvm.lang`、`tests/test_pack_exe.lang`，删除 `install_cli_args` 根帧注入及 `AstConstProp.cpp` 中的 `"args"` 特判。
3. **Step 3（FFI 启动期物化）**：将 `FfiExternVal` 在 `lang_module_const_init` 与 `lang_stub` 加载阶段统一物化为 `NativeProto`，移除运行期 `call_extern` 隐式解析。
4. **Step 4（跨平台动态加载）**：在编译期暴露目标 `target.os`，编写 `lib/std/dynlib.lang` 封装跨平台 `dlopen`/`LoadLibraryA` + `FfiBindPtrProto`，并推进 LLVM 后端对标量 `FfiExternVal` / `FfiBindPtrVal` 的零 `libffi` 原生降级。
