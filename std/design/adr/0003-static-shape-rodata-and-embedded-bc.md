# ADR-0003: 64 位内容哈希 SymbolId、`.rodata` 静态 Shape、Embedded Bitcode Intrinsics 与 `__parent` 帧统一

- **状态**：Accepted（核心决策已确认，待按阶段实施）
- **日期**：2026-12-03
- **关联文档**：`std/design/CORE_SPEC.md`、`std/design/STATIC_ANALYSIS.md`、`std/design/adr/0001-phase2-llvm-aot.md`、`std/design/adr/0002-aot-value-abi-and-scratch-stack.md`
- **关联 Issue**：#62

---

## 1. 背景与动机

在评估 RAII（`lib/std/mem.lang`）及通用 `Shape`/`FieldMap` 反射优化，并结合 #56 后端重构审计后，我们识别出当前 AOT 架构中的四个根因性问题：

1. **静态 `Shape` 在运行期堆分配，阻断 LLVM 常量折叠与循环展开**：编译期已知的 `Shape` 目前在 `lang_module_const_init` 中通过 `lang_rt_make_shape_struct` 动态分配于 `ShapeArena` 堆上；堆内存对 LLVM 不透明，导致 `field_map.count` / `field_map.at` / `FieldMapInline::find` 无法常量传播或展开。
2. **多处“第二套事实（Second Source of Truth）”**：
   - `LlvmIntrinsics.cpp` 用 ~200 行手写 `IRBuilder` 重复实现了 CPU 基本运算，且 15 个 `AstRuntimeOp` 尚未降级，仍走 `lang_rt_eval_proto` → `Evaluator.cpp` `switch` 解释派发；
   - `LangRtCtx::sf_shapes` 是 AOT 侧独立于 `Runtime::ConstructingFrame` 维护的第二套帧追踪表，专门用于 `lang_rt_parent` 区分静态开放帧与闭合结构体，阻断了 LLVM 对 `#parent` 的特化与折叠。
3. **`SymbolId` 顺序编号阻塞 `.rodata`**：`SymbolPool` 当前按单进程插入顺序分配 `uint32_t`，编译期无法确定用户字段的 `SymbolId` 与哈希桶 `buckets[]`，导致 `FieldEntry[]` 无法作为只读常量直接落盘。
4. **现有代码中的隐蔽不一致与分析缺口**（见第 3 节）。

本 ADR 确立一套**单一真相源、零特殊胶水路径**的统一架构。

---

## 2. 核心设计决策

### 决策 1：`SymbolId` 改为确定性 64 位内容哈希

- **淘汰方案**：曾评估“唯一编译模块编号 + 顺序编号”，因 Lang 的 `Symbol` 为**按内容等价（structural identity）**（跨模块同名字段的 `SymbolId` 必须相等），该方案不可行。
- **采用方案**：
  - 新增约 15 行 `constexpr` 确定性 64 位内容哈希（`compiler/utility/SymbolHash.h`，如固定种子 xxHash64 或 FNV-1a + fmix64；`0` 保留作无效哨兵，哈希结果为 `0` 时映射为 `1`）。
  - `SymbolId` 由 `uint32_t` 升为 **`uint64_t`**；解释器、Soufflé、LLVM `.rodata` 与 Embedded `.bc` 共用同一哈希函数。
  - `SymbolPool` 内部将 `std::vector<std::string> names_` 改为 `std::unordered_map<SymbolId, std::string> names_`，仅服务于冷路径（`symbol.to_bytes` / 报错打印）；AOT 模块启动时将静态符号字符串表登记进反向表，热路径 `sym_a == sym_b` 与 `FieldMapInline::find` 零查表。
- **布局变更（同步更新 `CORE_SPEC.md`）**：
  - `symbol_shape`：`4B / align 4` → **`8B / align 8`**。
  - `FieldEntry`：`32B / align 8` → **`40B / align 8`**（`@0 sym: 8B, @8 state: 1B, @9 pad: 7B, @16 rel_ptr: PointerLayout 24B`）。

### 决策 2：静态 `ShapeLayout` / `FieldMapInline` 全面 `.rodata` 化（ODR `constant` + COMDAT）

- **12 个内置 `ShapeLayout`**：
  - `unit`, `raw1/2/4/8`, `field_map`, `shape_meta`, `symbol`, `pointer`, `field_entry`, `prototype`, `handle` 在 `liblang_runtime` 中改为静态只读全局对象（零启动期堆分配）。
  - LLVM Module 中将其声明为 **`available_externally constant`**：LLVM `-O2` 可见其全部常量内容并折叠，`.o` 不重复发射定义，链接时唯一解析到 `liblang_runtime`。
- **用户静态 Closed `ShapeLayout`**：
  - 将 `ShapeLayout`（40B）、`FieldEntry[]`（40B×N）与 `uint32_t[]` 哈希桶按规范结构内容哈希命名（如 `@.lang.shape.<hex16>`），以 **`linkonce_odr unnamed_addr constant`** + 同名 **COMDAT** 发射（不加 `dso_local`）。
  - **优化与链接协同**：ODR 保证同名定义内容必一致，LLVM `-O2` 可合法常量折叠与循环展开；静态链接多 `.o` 由 COMDAT 去重，`RTLD_GLOBAL` 动态加载由 `ld.so` 通过 GOT + `.data.rel.ro` 自动统一地址。
  - **与 `ShapeArena` 衔接**：在 `ShapeArena` 新增非拥有登记接口 `register_static_shape(const ShapeLayout*)`（写入 `intern_table_` 与 `owned_addrs_`，不进 `shapes_` 的 `unique_ptr` 容器，析构不 `delete`），保证运行期动态 `intern_shape` 构造同构 `Shape` 时返回同一个 `.rodata` 地址，`shape_a == shape_b` 语义不变。
- **动态加载（`dlopen`）边界**：
  - 本方案覆盖静态链接可执行文件与 `RTLD_GLOBAL` 动态库；不承诺“宿主先在堆上动态 `intern_shape` 出某 Shape 后，再热 `dlopen` 含同构静态 `.rodata` Shape 的 `.so`”场景下的地址自动合并（LLVM 无法对任意动态指针表达“内容按模板常量折叠”，不在当前引入手写运行时重定位或将 `Shape` 比较改为内容哈希）。

### 决策 3：单一真相源的 Embedded Bitcode（`.bc`）统一降级

彻底收口为两类边界，消除 `LlvmIntrinsics.cpp` 中的 ~200 行重复手写 IR：

- **纯计算 & 纯只读原语 → 单一 C++ 源码双重编译（Embedded `.bc`）**：
  - 将**全部 5 类 CPU 基本运算**（`AstIntBinOp` / `AstIntUnaryOp` / `AstFloatBinOp` / `AstCastOp` / `AstCmpOp`，含除零/溢出/移位检查）以及**纯只读运行时原语**（6 个 `FieldMap` 只读操作、`BytesAt`、`ShapeLayout::field_of`）统一写入一份无 STL、无异常、无平台头文件依赖的 C++ 源码（如 `compiler/runtime/PureOps.{h,cpp}`）。
  - **严格扁平 ABI**：所有导出函数仅使用定宽标量（`uint8_t/16/32/64`, `float/double`）与指针/out-param，**严禁按值传递或返回任何结构体**（规避 x86_64 SysV / aarch64 / Win64 结构体传参 ABI 差异）。
  - **双重编译**：`liblang_runtime` 直接编译该源码供解释器使用；启用 `LANG_ENABLE_LLVM=ON` 时，构建期调用同大版本 `clang++ -O1 -emit-llvm -fno-exceptions -fno-rtti -c` 生成 `embedded_ops.bc` 并嵌入 `lang_compiler`（类似 `embed_stub`）。
  - **链接与优化**：`LlvmBackend::emit_llvm` 在运行 `-O2` 前清除/对齐 `.bc` 的 `TargetTriple` 与 `DataLayout`，通过 `llvm::Linker::linkModules` 合并进用户 Module 并标为 `internal`，由 LLVM `-O2` 自主决定内联、常量折叠与 DCE。
  - `LlvmIntrinsics.cpp` 瘦身为极薄的槽位读取 + `call @lang_bc_*` 分发器。
- **Arena / 状态类 `AstRuntimeOp` → 直调 `AotBridge` C 函数**：
  - `FieldMapInsert`、`InternShape`、`Symbol*`、`BytesSlice`、`BytesConcat` 直接降级为 `AotBridge` 调用，绕开 `lang_rt_eval_proto` 与 `Evaluator.cpp` 的 `switch` 解释派发。
- **构建前提**：启用 `LANG_ENABLE_LLVM=ON` 时，CMake 查找并绑定与 `LLVM_VERSION_MAJOR` 同大版本的 `clang++`。

### 决策 4：删除 `#parent` Core Builtin，以 `#block(proto, is_mut, [sym, val, mut]...)` 统一帧播种模型

- **删除 `#parent` 原语（Core Builtins 21 → 20）**：
  - 不再保留独立的 `#parent(ptr)` Core Builtin；Core 层不再硬编码任何 `"__parent"` 魔术符号名。父帧导航统一为 Layer 1 / stdlib 约定的普通字段查找与解引用（`#deref(#field(ptr, __parent))`）。
- **`#block` 泛化为扁平变参帧播种（`2 + 3N` 参：`#block(proto, is_mut, sym_1, val_1, mut_1, ...)`）**：
  - 所有参数在**父帧**求值完毕后压入子帧；随后对每组 `(sym_i: Symbol, val_i: Any, mut_i: raw1)` 在子帧按顺序执行等价于 `#bind(sym_i, #allocate_val(val_i, mut_i))` 的初始播种（重复 `sym_i` 报错）。
  - **`N = 0`（隔离块 / 纯数据块：`#block(proto, is_mut)`）**：零注入、零 24B 槽位开销且天然与外层词法环境隔离；`{}` 天然闭合为 0B `Unit`，纯字面量结构体无需任何 `#drop`。
  - **`N = 1` 词法嵌套块（`#block(proto, is_mut, __parent, #this, F)`）**：进入子帧时注入只读绑定槽 `__parent: Pointer`（`offset 0`，24B，`mutability = 0`）。
  - **通用跨帧传参 / 空间复用**：支持同时注入多个正交上下文（如闭包 `env` + 函数单参 `arg`，或以 `mut_i = T` 注入可变参数槽位供子帧原地复用/直接 fallthrough 闭合为可变结构体字段），避免 Layer 1 单参函数在进入帧前额外构造临时包装结构体。
- **开放帧布局统一（offset 0，零负偏移头、零外部追踪表）**：
  - **静态开放帧**：取消 `-24B` 负偏移头与 `header_size`，直接作为普通 `alloca` 结构体排布（所有注入槽位按序当作常规静态槽位排布；注入 `__parent` 排首位时自然位于 `offset 0`）；其 `ShapeLayout` 走统一 `.rodata` 发射。
  - **动态开放帧（`ConstructingFrame`）**：以完全相同方式在 `live_shape` 中暴露所有注入槽位。
  - **收益**：彻底删除 `LangRtCtx::sf_shapes`、`lang_rt_make_sf_shape` 与 `lang_rt_parent` / `find_open_frame` 路径；父帧访问退化为唯一的纯只读 `#field` + `#deref`，LLVM 可透过 `.rodata` + `.bc` 直接折叠为单条 `load`（开放帧）或常量空指针（不含 `__parent` 的闭合结构体）。
- **闭合语义（Core 零隐式注入、零隐式删除）**：
  - Core `#block` 闭合规则保持极简且零特判：仅保留全部 `Live` 已绑定槽、丢弃 `Uninitialized` 与未绑定槽，**绝不隐式删除任何注入槽位**。
  - 走 `#break(v)` 退出的函数/循环/分支块本身不发生 fallthrough 闭合，无需 `#drop`；
  - 对注入了 `__parent` 且需要 fallthrough 闭合为干净结构体的块（例如捕获外层变量的 `{ x = a; y = 20 }`），由 Layer 1 语法 / stdlib 在块尾显式插入 `#drop(#field(#this, __parent))`（静态帧的 `StaticFallthroughPlan` 天然支持识别并剔除 `#drop` 槽位）。
- **淘汰方案记录（`ptr.addr - 24` + 外部标记）**：
  - 若将 `__parent` 藏在 `ptr.addr - 24` 且不作为 `FieldEntry` 暴露，则无法删除 `#parent` 原语，且仍需维护独立追踪表或额外标记位区分“有 `-24B` 头的开放帧”与“普通闭合结构体”，会重新引入第二套事实并阻碍 LLVM 特化。因此不采用。
- **后续可选演进：基于 `mmap` 的连续不搬家动态 `OpenFrame` 栈**：
  - Go 的连续可扩容栈依赖 GC Stack Map 重写栈内指针；Lang 的 `PointerLayout.addr` 为裸地址且支持 FFI，不能在扩容时移动已有槽位。
  - 若未来希望动态 `ConstructingFrame` 也具备紧密连续布局（无 `#drop` 空洞与未绑定槽时可与闭合结构体共享布局），可采用 **`mmap` 虚拟地址预留 + 按需缺页提交**的独立协程帧栈。该改造与 `__parent` 统一方案完全解耦，留作后续独立演进项。

---

## 3. 审计中发现的现有代码 Bug 与分析缺口

本次设计审计直接暴露出三处必须在实现中一并修复的问题：

1. **`compiler/backend/LlvmBackend.cpp:359`（严重 Bug）**：
   - `emit_runtime_shape_addr`（用于静态帧 fallthrough 闭合产生的闭合结构体 `TypedVal` 物化为 `DynVal`）错误地使用了 `ConstStaticFrameShapeSpec` → `lang_rt_make_sf_shape`。
   - **后果**：AOT 静态帧闭合出的结构体 Shape 既未进入 `ShapeArena::intern_table_`（导致 `#shape(aot_struct) != #shape(runtime_struct)`），又被错塞进 `ctx->sf_shapes`（导致 `#parent(&aot_struct)` 误将其当作静态开放帧去读 `addr - 24`，引发越界读/UB）。
2. **`compiler/analysis/StaticAnalysis.cpp:132–147`（分析缺口）**：
   - `emit_intrinsic_meta` 将全部 15 个 `AstRuntimeOp` 一刀切标为 `proto_may_escape_this`，且未发射任何 `intrinsic_reads_slot`。
   - **后果**：任何调用 `field_map.count` / `field_map.at` / `bytes.at` 的帧都会直接丧失 `StaticFrame` 资格，导致反射热路径（如 RAII `fn_destroy`）无法进入静态帧优化。需为纯只读 `AstRuntimeOp` 移除 `proto_may_escape_this` 并补齐读槽元数据。
3. **`compiler/backend/LlvmConstTable.cpp:230`（开放帧 Shape 语义不一致）**：
   - `emit_sf_shape_addr` 将静态开放帧的 `sh.size` 设为 `layout.body_size`（`>= 1`），而解释器 `ConstructingFrame::live_shape.size` 为 `0`；随决策 4 统一 `__parent` 与开放帧语义时应一并梳理对齐。

---

## 4. 建议实施路线

1. **PR 1（基础数据与分析层，零外部工具链变动）**：
   - 落地 64 位确定性内容哈希 `SymbolId`（`SymbolHash.h`、`SymbolPool`、`FieldEntry` 40B、`CORE_SPEC.md` 同步）；
   - 修复 `LlvmBackend.cpp:359` `emit_runtime_shape_addr` 错用 `sf_shape` 的 bug；
   - 补齐 `StaticAnalysis.cpp` 对 15 个 `AstRuntimeOp` 的 `intrinsic_reads_slot`、`proto_return_shape` 与纯只读逃逸放开。
2. **PR 2（删除 `#parent`，落地 `#block(proto, is_mut, [sym, val, mut]...)` 统一帧播种模型）**：
   - 移除 Core `#parent` Builtin（21 → 20），`#block` 泛化为 `2 + 3N` 变参显式注入 `(sym_i, val_i, mut_i)`；
   - 更新 Layer 1 语法 / stdlib（隔离块用 2 参 `#block(proto, is_mut)`，词法嵌套块显式注入 `(__parent, #this, F)`，需 fallthrough 闭合为干净结构体的块在块尾显式 `#drop(#field(#this, __parent))`）；
   - 删除 `LangRtCtx::sf_shapes`、`lang_rt_make_sf_shape`、`find_open_frame` 与 `-24B` 负偏移头，同步更新 `CORE_SPEC.md` 与 `static_analysis.dl`。
3. **PR 3（`.rodata` 静态 Shape + 单一真相源 Embedded `.bc`）**：
   - 12 个内置 `ShapeLayout` 静态化 + `ShapeArena::register_static_shape` + `linkonce_odr` COMDAT 发射；
   - 抽取 `PureOps.{h,cpp}` + CMake 集成同大版本 `clang++` 生成 `embedded_ops.bc` + `llvm::Linker::linkModules`；
   - 清理 `LlvmIntrinsics.cpp` 重复手写 IR，Arena 类 `AstRuntimeOp` 直调 `AotBridge`。
