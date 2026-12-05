# RFC-003: AOT 动态加载（AOT 加载 AOT）与跨模块 Shape 统一规划

- **状态**：Draft（远期规划留底，暂不实施）
- **日期**：2026-12-05
- **关联文档**：`std/design/CORE_SPEC.md`、`std/design/adr/0001-phase2-llvm-aot.md`、`std/design/adr/0003-static-shape-rodata-and-embedded-bc.md`、`std/design/adr/0004-mmap-linear-stacks-and-unified-value.md`
- **关联 Issue**：#62（ADR-0003）、#27（Phase 2 LLVM AOT）

---

## 1. 背景与问题根因

解释器版可执行文件（`lang_stub`）运行序列化 `Ast`（`LANGAST\0`），不存在编译期写死的 `.rodata` `ShapeLayout` 地址。动态加载的外部 `Ast` 在同一个 `RuntimeContext` 中统一经由 `ShapeArena::intern_struct` 按结构归并，`SymbolId` 亦为确定性 64 位内容哈希，因此天然支持运行期动态加载。

而当前 LLVM AOT 后端存在三处架构约束，阻塞了“AOT 宿主运行期热加载 AOT 子模块（`.so` / `.dll`）”：

1. **ADR-0003 `.rodata` 静态 `ShapeLayout` 与热 `dlopen` 的地址分裂（核心阻塞）**：
   - ADR-0003 决策 2 将编译期已知的闭合 `ShapeLayout` 按结构哈希（`@.lang.shape.<hex16>`）发射为 `linkonce_odr unnamed_addr constant` + COMDAT，并在模块初始化时调用 `ShapeArena::register_static_shape(layout)` 登记地址，以维持 `shape_a == shape_b` 的 O(1) 指针等价语义与 LLVM `-O2` 常量折叠。
   - 若宿主在运行期**先通过 `intern_shape` 在堆上动态构造出某个 `Shape`**，之后再热 `dlopen` 一个内置了同构 `.rodata` `Shape` 的 AOT `.so`：`ShapeArena::register_static_shape` 中的 `intern_table_.emplace(key, addr)` 不会覆盖已有堆地址，但子模块机器码及常量数据里写死的 `.rodata` 常量指针仍指向子模块本地副本。结果同构 `Shape` 出现两个不同地址，`eq_shape` / 反射 / FFI 类型校验直接失真。
   - ADR-0003（§2 决策 2）明确将此场景列为当时未覆盖的边界。
2. **`liblang_runtime` 静态链接**：
   - 当前 `liblang_runtime` 静态链入最终可执行文件（见 ADR-0001 §2.2），尚未拆出进程唯一的共享库 `liblang_runtime.so`，导致宿主与动态加载的子 `.so` 无法共享同一份 `ShapeArena` / `SymbolPool` / `CoroutinePool` 与 12 个内置 `ShapeLayout`。
3. **单一可执行入口写死**：
   - 当前 AOT 产物固定导出 `lang_user_main` 并将常量初始化函数标记为 `internal lang_module_const_init`，缺少面向动态模块的标准导出入口与元数据协议。

---

## 2. 跨模块 Shape 统一的两条候选路线

### 方案 A：子模块 Shape 重定位表（Shape GOT）+ `module_init` 回填（推荐，保留 O(1) 指针等价）

通过**分离“布局内容”与“类型身份”**，在不牺牲 LLVM `-O2` 常量折叠的前提下，用模块初始化期重定位解决地址分裂：

1. **编译期附加元数据与重定位表**：
   - 子模块照常将每个静态 `ShapeLayout` 模板（`size`、`align`、`FieldEntry[]`、`buckets[]`）发射到只读 `.rodata`；
   - 额外发射一张模块内可写指针表 `@.lang_shape_table[N]`（存放权威 `ShapeLayout*`，可按需配合 `mprotect` / RELRO 只读化），以及只读模块描述符（列出 `N` 个静态 Shape 模板指针、常量结构体中嵌套 `ShapeVal` / `PointerLayout` 的重定位偏移条目、静态符号字符串表）。
2. **加载初始化（`lang_module_init(LangRtCtx*)`）**：
   - 宿主 `dlopen` 子 `.so` 后调用导出的 `lang_module_init(ctx)`；
   - 初始化例程按依赖顺序遍历子模块描述符，将每个模板交给宿主的 `ShapeArena`（同构已存在则返回宿主权威地址，否则登记或复制入 `ShapeArena`），并将返回的**权威地址**写入 `@.lang_shape_table[i]`；
   - 同步按重定位条目 patch 子模块常量区中嵌套的 `Shape` 指针（如 `StructVal` 内的 `ShapeVal`），并登记子模块符号名到宿主 `SymbolPool`。
3. **保留 LLVM `-O2` 常量折叠的关键边界**：
   - **只读布局查询**（`#field`、`field_map.count` / `field_map.at`、RAII 字段遍历等）：继续直接读取子模块本地 `.rodata` 常量模板——同构 `Shape` 的字节布局、字段偏移与哈希桶 100% 一致，读本地模板语义完全合法，LLVM `-O2` 的常量折叠与循环展开零损失；
   - **身份构造与比较**（构造 `Value{shape_addr, ptr}`、`PointerLayout.shape_ptr`、`#shape(x)`、`eq_shape`）：改为从 `@.lang_shape_table[i]` 加载宿主权威地址，严格维持 `shape_a == shape_b` 的 O(1) 指针等价语义。

### 方案 B：`Shape` 身份升级为 64 位规范结构哈希（零重定位表替代方案）

沿用 ADR-0003 对 `SymbolId` 的内容哈希思路，在 `ShapeLayout` 头部增加 64 位规范结构哈希字段 `shape_hash`：

- `eq_shape(a, b)` 语义调整为：`a == b || (a->hash == b->hash && structural_eq(a, b))`（热路径同模块指针相等直接短路，跨 `.so` 慢路径仅多一次 8B 哈希读取与防碰撞兜底）；
- **优点**：完全不需要 `@.lang_shape_table` 与常量区 patch，任意 `.so` 按任意顺序热 `dlopen` 零初始化开销，且 100% 保留 `.rodata` 常量折叠；
- **权衡**：`ShapeLayout` 体积由 40B 增至 48B；且所有将 `shape_addr` 用作相等判断或哈希键的路径（如运行期缓存或用户反射代码）必须统一走 `eq_shape` / `shape_hash` 语义，不能再假设全局指针唯一。

---

## 3. 配套基础设施改造

1. **进程唯一共享运行时 `liblang_runtime.so`**：
   - 新增动态运行时链接模式，宿主可执行文件与所有可动态加载的 AOT `.so` 均动态链接同一份 `liblang_runtime.so`，共享唯一 `ShapeArena`、`SymbolPool`、`CoroutinePool`、`FfiDispatchCache` 以及 12 个内置 `ShapeLayout` 符号。
2. **AOT 后端支持共享库产物（`shared_lib`）**：
   - 复用 ADR-0001 §2.3 预留的 `options` 扩展槽（如 `output_kind = "shared_lib"`），开启 PIC 代码生成并链接为 `.so` / `.dylib` / `.dll`；
   - 导出统一模块初始化与求值 ABI（例如 `extern "C" Value lang_module_init(LangRtCtx* ctx, uint8_t* out_is_break)`），返回模块顶层闭合结构体（与解释器执行独立 `Ast` 返回模块值保持同构）。
3. **目标程序侧加载方式**：
   - 不引入新的 Core Builtin；目标程序通过现有声明式 FFI（`dlopen` / `dlsym` + `ffi.bind_ptr`）或薄封装标准库模块加载器即可完成加载、初始化并获取模块导出值。
4. **模块卸载（`dlclose`）生命周期边界**：
   - 若未来需要支持安全热卸载子 `.so`，`ShapeArena` 登记子模块新 `Shape` 时不可直接借用子模块 `.rodata` 地址（需在 `ShapeArena` 堆上深拷贝持久副本），且需确保无活指针/闭包原型指向已卸载代码段；首期可明确约定动态加载的 AOT 模块随进程生命周期存活（不支持 `dlclose`）。

---

## 4. 建议分阶段路线

1. **Phase 1（共享运行时与共享库产出）**：拆出 `liblang_runtime.so`，在 `LlvmBackend` 打通 PIC + `shared_lib` 编译选项与导出 `lang_module_init` ABI。
2. **Phase 2（跨模块 Shape 统一）**：在方案 A（布局/身份分离 + Shape GOT 重定位）与方案 B（64 位结构哈希）间按基准测试实测开销拍板并落地。
3. **Phase 3（端到端验证）**：补齐跨模块 E2E 测试，重点覆盖“宿主先动态 `intern_shape` 构造某结构，再热 `dlopen` 含同构 `.rodata` Shape 的 AOT `.so`”，验证 `eq_shape`、反射字段遍历、跨模块闭包调用与 RAII 析构一致。
