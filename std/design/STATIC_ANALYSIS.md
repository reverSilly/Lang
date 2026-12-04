# Lang Core Static Analysis (`compiler/analysis/static_analysis.dl`)

本文档说明静态分析器的架构、EDB/IDB 关系表定义、分层（Stratification）结构、统一静态帧 ABI（负偏移 `parent` 胖指针 + 编译期 `ShapeLayout`）与健全性保证。实现位于 `compiler/analysis/static_analysis.dl`、`compiler/analysis/StaticAnalysis.h/.cpp`、`compiler/backend/LlvmStaticFrame.cpp` 与 `compiler/runtime/AotBridge.h/.cpp`。

## 1. 设计原则与管线定位

```text
Standalone Core AST (3 Expr / 8 AstValue / 21 Builtin)
   │
   ▼
[FactExtractor (C++)]      — 遍历去重 DAG，分配稠密 int32 ID，产出纯整数 EDB 表
   │
   ▼
[Soufflé Datalog Engine]   — 构建期 `souffle -g` 编译为 C++ 嵌入 `lang_compiler`
   │
   ▼
[AnalysisResult (C++)]     — 只读 IDB 查询表 + 确定性 fallthrough 闭合计划，供 `LlvmBackend` 直接消费
```

1. **零 Layer 1 假设**：所有规则仅面向 `CORE_SPEC.md` 冻结的 Core AST，严禁硬编码 Layer 1 语法糖或标准库符号名。
2. **对称处理 8 种 `AstValue`**：所有编译期常量统一编号为 `ValId`，嵌套 `StructVal` 仅抽取单跳边 `struct_field(v, field_sym, child_v)`，不预先拍平，由 Datalog 规则自然递归穿透任意层数。
3. **单一判定源（Single Source of Truth）**：所有静态帧准入条件（单态调用、槽位合法性、确定性 fallthrough、always-breaks、单态父帧）全部在 Soufflé + `StaticAnalysis` 完成，`LlvmBackend` / `LlvmStaticFrame` 不再维护独立的二次 AST 遍历判定器。
4. **健全性优先（Soundness-First）**：凡无法静态证明的动态值或动态布局，一律通过 `unknown` 标记阻断优化并回退到 `lang_runtime` Hybrid 桥接；静态帧内静态非良构 `#bind` 发射 `lang_rt_trap` 以保持死分支与解释器 100% 等价。

---

## 2. ID 域与预留常量

所有 EDB/IDB 关系均使用稠密 32 位整数（`number` / `souffle::RamSigned`）：

| ID 域 | 含义 | 约定 |
| :--- | :--- | :--- |
| `ExprId` (`e`) | 去重后的 `Ast::Expr` 节点 | `1..N`（`0` 保留给 root `FrameId` 避免根 `#block` 撞号） |
| `ProtoId` (`p`) | 唯一 `Prototype` | `0` 为顶层入口；`1..N` 为每个 `AstProtoVal` / `IntrinsicVal` / `FfiExternVal` / `FfiBindPtrVal` |
| `FrameId` (`f`) | 抽象栈帧（0-CFA 按 `#block` 站点划分） | `0` 为根帧；每个 `#block` 节点用自身的 `ExprId` 作为它创建的帧 ID |
| `ValId` (`v`) | 唯一 `AstValue` 常量 | `1..N` |
| `SymId` (`sym`) | 驻留符号名（复用 `Utility::SymbolPool`） | `1..N`（`0` 为无效哨兵） |
| `ShapeId` (`sh`) | 布局 Shape（由 `Ast::ShapeInterner` 统一管理） | `1..9` 为预留原语，自定义/复合 Shape 从 `10` 起连续分配，可反查 `Ast::AstShape` |

预留 `ShapeId` 常量（与 `StaticAnalysis.h` 中 `ReservedShapeId` 保持一致）：

| 常量 | 值 | 含义 |
| :--- | :---: | :--- |
| `SH_UNIT` | `1` | `size=0, align=1` 空单元 |
| `SH_RAW1` / `SH_RAW2` / `SH_RAW4` / `SH_RAW8` | `2..5` | 1/2/4/8 字节对齐原生标量 |
| `SH_SYMBOL` / `SH_POINTER` / `SH_PROTOTYPE` / `SH_HANDLE` | `6..9` | Core 四大内置原语类型 |

---

## 3. EDB 输入事实表（`.input`）

由 `FactExtractor` 在单次去重 DAG 遍历中填充：

| 关系名与列 | 含义 |
| :--- | :--- |
| `in_proto(e, p)` | 表达式 `e` 位于原型 `p` 的 AST 体内 |
| `proto_root(p, root_e)` | AST 原型 `p` 的根表达式为 `root_e` |
| `expr_builtin(e, kind)` | `e` 是编号为 `kind` 的 `BuiltinExpr`（与 `Ast::BuiltinKind` 枚举值一致） |
| `expr_arg(e, idx, arg_e)` | `BuiltinExpr` `e` 的第 `idx` 个参数表达式为 `arg_e` |
| `expr_arg_count(e, cnt)` | `BuiltinExpr` `e` 的参数个数 |
| `expr_seq_last(seq_e, last_e)` | `SequenceExpr` `seq_e` 的最后一个子表达式为 `last_e` |
| `expr_seq_item(seq_e, idx, item_e)` | `SequenceExpr` `seq_e` 的第 `idx` 个子表达式 |
| `expr_seq_len(seq_e, len)` | `SequenceExpr` `seq_e` 的长度 |
| `expr_const_val(e, v)` | `ValueExpr` `e` 持有常量 `ValId` `v` |
| `val_type_shape(v, sh)` | 常量 `v` 求值后对应的 `Runtime::Value` 静态布局 Shape 为 `sh` |
| `val_sym(v, sym)` | 常量 `v` 是 `SymbolVal(sym)` |
| `val_proto(v, p)` | 常量 `v` 是 `Prototype` `p` |
| `val_shape(v, sh)` | 常量 `v` 是指向布局 `sh` 的 `ShapeVal`（即 `Pointer(Shape)`） |
| `val_raw1(v, byte_val)` | 常量 `v` 是 1 字节 `RawBytes`（用于追踪 `#allocate`/`#allocate_val` 的常量 `mut`） |
| `struct_field(v, field_sym, child_v)` | `StructVal` `v` 的直接子字段 `field_sym` 持有常量 `child_v`（单跳） |
| `shape_field(sh, field_sym, child_sh)` | 复合 Shape `sh` 的直接子字段布局 |
| `is_ast_proto(p)` | 原型 `p` 是 `AstProtoVal`（含入口 `0`） |
| `proto_return_shape(p, sh)` | 非 AST 原型（Intrinsic / FFI）的已知返回值 Shape 为 `sh` |
| `proto_may_escape_this(p)` | 原型 `p` 可能以黑盒方式反射或操作 `ConstructingFrame`（如 FFI / RuntimeIntrinsic） |
| `intrinsic_reads_slot(p, sym)` | 原生 Intrinsic 原型 `p` 需从当前 `#this` 帧读取的槽位符号名 |

---

## 4. 分层推导规则（Stratification）

Soufflé 要求所有否定（`!`）与聚合（`count`）必须满足**分层否定（Stratified Negation）**，不能出现在递归环内。本规则集严格分为 4 层：

### Stratum 1：纯正规则不动点（无 `!`、无 `count`）

1. **调用图与帧绑定（`proto_runs_in(p, f)` / `frame_parent(child_f, parent_f)`）**：
   - 入口：`proto_runs_in(0, 0)`。
   - `#block(p_e, _)`：创建新帧 `b`，记录 `frame_parent(b, caller_f)`，并使目标原型 `callee_p` 运行在新帧 `b` 上。
   - `#evaluate(p_e)` 与 `#branch(c, t_e, e_e)`：目标原型与调用者共享同一个 `#this` 帧 `f`。
2. **指针追踪与单跳 `StructVal` 字段投影**：
   - `#this` 产出 `ptr_frame(f, e, f)`；`#parent(x)` 沿 `frame_parent` 上溯。
   - `#field(frame_ptr, const_sym)` 产出 `ptr_slot(f, e, target_f, sym)`。
   - `#field(slot_ptr | const_val_ptr, const_sym)` 沿 `struct_field` 单跳递归产出 `ptr_const_val(f, e, child_v)`，自然支持 `iops.types.i64` 等任意深度嵌套常量结构体读取。
3. **双轨 Shape 推导、`#deref(#block)` 语义区分与 `#write` 形状不变性**：
   - `expr_type_shape(f, e, sh)` 追踪表达式求值结果本身的布局；`expr_shape_val(f, e, sh)` 追踪 `Pointer(Shape)` 指向的目标布局；`#shape(x)` 桥接两者。
   - **`#deref(#block)` 与 `#evaluate` 严格区分**：`#block` 在 fallthrough 时丢弃根表达式的值并闭合帧内绑定槽位（空 `{}` 即 `proto { #this }` 闭合为 `SH_UNIT`），仅 `#break(v)` 产出提前返回值（`frame_break_val` / `frame_break_shape`）。
   - **`#write` 形状不变性**：`#write` 将目标槽标记为 `slot_unknown_val`，但保留 `slot_type_shape` 不变。
4. **控制流可达性（最小不动点 `expr_may_fallthrough` / `proto_may_fallthrough`）**：
   - 纯正规则计算表达式/原型是否可能正常落穿（不经 `#break` 退出）；其补集 `!proto_may_fallthrough` 在 Stratum 2 精确等价于“必 `#break`”（最大不动点，递归回边自动不落穿）。
   - `proto_runs_in_branch(p, f)` 标记在 `#branch` 分支内执行的代码，从而检测条件 `#bind` / `#drop`（`frame_has_conditional_bind_or_drop`）。
5. **非持有型 `#this` 与精确阻断**：
   - 依 `CORE_SPEC.md` §4，`#this` / `#parent` 返回的胖指针不持有帧生命周期，裸 `#this` 传递、存入槽位或跨帧使用**不再**触发 `frame_escapes` 阻断；仅 `#resume` 跨协程、黑盒 `proto_may_escape_this` 与协程/运行时帧原语（`#caller`/`#in`/`#touch`/`#new`/`#destroy`/`#coro_root_frame`）阻断静态帧化。

### Stratum 2：唯一常量、单态调用与 `frame_always_breaks`

对 Stratum 1 的结果做 `count` 聚合与 `!unknown` 过滤：
- `expr_const_sym(e, sym)` / `expr_const_raw1(e, b)`：唯一且无 `unknown` 的常量 `Symbol` / `Raw1`。
- `expr_static_shape(e, sh)` / `expr_const_shape_val(e, sh)`：唯一且无 `unknown` 的静态布局 Shape / `ShapeVal`。
- `monomorphic_eval(ev, p)` / `monomorphic_block(b, p)` / `monomorphic_branch(br, idx, p)`：单态调用与分支点。
- `expr_static_frame(e, target_f)` / `expr_static_slot(e, target_f, sym)`：静态唯一指针目标。
- `frame_always_breaks(f)`：`is_block_frame(f)` 且 `!proto_may_fallthrough(p, f)`。

### Stratum 3 & 4：规则下沉、开放/闭合静态性解耦与 `StaticFrame`

- **Stratum 3**：判定 `frame_dynamic_field`（仅 `#bind` 动态键；`#field` 动态键可由静态帧只读 `ShapeLayout` 在运行期处理）、`frame_has_non_mono_call`（仅限本帧就地 `#evaluate` / `#branch`，子 `#block` 不再连坐父帧）、`frame_has_bad_bind`（允许 `#bind(sym, #allocate | #allocate_val | #block)`）、`frame_has_bad_intrinsic`、`frame_has_bad_fallthrough`（非 always-breaks 帧存在条件 `#bind`/`#drop` 或非常量 `mut`）以及**跨帧 `#drop` 守卫**（任意后代帧若可能 `#drop` 到本帧槽位或未知目标，则否决本帧静态化）。
- **Stratum 3→4（无 `transitive_from_child` 连坐）**：动态子帧不再向上否决静态父帧；仅在父帧自身违规或子帧返回值 shape 未知（非闭合静态）时才否决父帧。同时导出 `frame_anon_slot_expr(f, expr_id)`，为静态帧内的未绑定 `#block` / `#allocate` / `#allocate_val` 统一预留匿名槽（`StaticAnonSlot{expr_id, shape_id}`）。
- **开放静态性 vs 闭合静态性解耦（`StaticAnalysis.cpp`）**：对**所有** `is_block_frame`（含“开放动态、闭合静态”的子帧）计算 `StaticFallthroughPlan`（含 `closed_shape_id`）与统一求值结果形状 `frame_eval_shape(f)`（覆盖 `#break` 唯一 shape 与确定性 fallthrough 闭合 shape）。

---

## 5. 统一 `frame_stack` 静态帧 ABI 与 `dst_ptr` 返回协议（RFC-002）

所有 `static_frame` 与动态 `OpenFrame` 统一在当前协程的 `coro->frame_stack` 栈顶分配并压入 `Coroutine::frames`（见 `std/design/rfcs/002-unified-frame-stack-and-return-protocol.md`）：

1. **统一 `frame_stack` 压帧/退帧**：进入静态帧调用 `lang_rt_push_static_frame(ctx, body_size, max_align, &rodata_open_shape)`，在 `frame_stack` 上分配 `body_size` 字节并压入 `FrameDesc{StaticFrame{base, saved_sp, &rodata_open_shape}}`；退出直接复用 `lang_rt_pop_frame(ctx)` 或 `finish_frame_break` / `finish_static_frame_close`。静态帧不再使用 C 栈 `alloca` 或 `this.addr - 24` 负偏移头。
2. **`.rodata` 只读 `open_shape` 与 `closed_shape`**：每个静态帧在编译期 `.rodata` 生成开放帧 `ShapeLayout`（`size = body_size`，含绑定槽与 `sym == 0` 匿名槽，fallthrough 存活字段排在前面以保证 `src_offsets` 严格递增）及 fallthrough `closed_shape`。静态帧开放槽中 ZST 占 0B，且静态帧字段的 `#drop` 为运行期 no-op。
3. **单参数 `@lang_sf_proto_<N>`**：签名统一为 `(ptr %ctx, ptr %out_is_break, [ptr %out_val], ptr %this_sf)`；内部对本帧槽位做直接 `GEP` 读写，对嵌套静态子块采用统一 `dst_ptr` 返回协议（静态父帧传预留槽指针 `parent_slot_ptr`，动态父帧传 `frame_stack.mark()`）与两阶段原地闭合算法（零 `#deref(#block)` 特判）。

---

## 6. IDB 输出表与下游优化映射

| IDB `.output` 关系 | 供 `LlvmBackend` 驱动的优化 |
| :--- | :--- |
| `static_frame(f)` + `frame_static_slot(f, sym, sh)` | 统一 `frame_stack` 静态帧布局、槽位直接 `GEP` 读写与 `.rodata` `open_shape` |
| `is_block_frame(f)` + `frame_slot_unique_shape` + `frame_has_break` + `frame_break_unique_shape` | 计算所有 block 帧的 `StaticFallthroughPlan` 与统一 `frame_eval_shape(f)`（支持静态父帧调用动态子帧） |
| `frame_anon_slot_expr(f, e)` | 为静态帧内未绑定 `#block` / `#allocate` / `#allocate_val` 预留 `StaticAnonSlot` |
| `frame_always_breaks(f)` + `StaticFallthroughPlan` | 消除不可达 fallthrough 分支或驱动两阶段原地闭合 `lang_rt_finish_static_frame_close` |
| `frame_static_parent(child_f, parent_f)` | 单态静态父帧跨帧访问优化 |
| `monomorphic_eval` / `monomorphic_block` / `monomorphic_branch` | 单态 `Prototype` 去虚化、直调与单参数 `@lang_sf_proto_<N>` |
| `expr_const_sym(e, sym)` / `expr_const_raw1(e, b)` | 常量 `#field` 静态偏移 `GEP` 与常量 `mut` 折叠 |
| `expr_static_shape(e, sh)` + `expr_const_shape_val(e, sh)` | `sret` 无装箱返回、同质 `#branch` 合并与标量去装箱 |

---

## 7. 当前精度边界（0-CFA）与后续演进

当前分析器为 **0-CFA（上下文不敏感）**：同一个 `Prototype` 在多处被 `#evaluate` 或 `#block` 调用时，其内部槽位按所在 `#block` 帧合并；因此标准库中在多类型调用点复用的多态包装帧（如携带不同类型 `__pa` / `a` / `b` 的算术/比较 helper 或 `bench_calls.lang` 中的 `apply_twice`）在 0-CFA 下仍因槽位多 Shape 回退到动态帧。

后续引入 **1-CFA / 调用点上下文特化**（为 `proto_runs_in`、`expr_*`、`slot_*` 增加调用点上下文列 `ctx`）即可在不改动静态帧 ABI 的前提下进一步静态化剩余多态包装帧。
