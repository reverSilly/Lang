# Lang Core Static Analysis (`compiler/analysis/static_analysis.dl`)

本文档说明 Phase 2 静态分析器的架构、EDB/IDB 关系表定义、分层（Stratification）结构与健全性保证。实现位于 `compiler/analysis/static_analysis.dl` 与 `compiler/analysis/StaticAnalysis.h/.cpp`。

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
[AnalysisResult (C++)]     — 只读 IDB 查询表，供 `LlvmBackend` 决定静态快路径或 Hybrid 兜底
```

1. **零 Layer 1 假设**：所有规则仅面向 `CORE_SPEC.md` 冻结的 Core AST，严禁硬编码 Layer 1 语法糖或标准库符号名。
2. **对称处理 8 种 `AstValue`**：所有编译期常量统一编号为 `ValId`，嵌套 `StructVal` 仅抽取单跳边 `struct_field(v, field_sym, child_v)`，不预先拍平，由 Datalog 规则自然递归穿透任意层数。
3. **健全性优先（Soundness-First）**：凡无法静态证明的动态值或动态布局，一律通过 `unknown` 标记阻断优化并回退到 `lang_runtime` Hybrid 桥接，确保 AOT 与解释器语义 100% 等价。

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
| `expr_seq_last(seq_e, last_e)` | `SequenceExpr` `seq_e` 的最后一个子表达式为 `last_e` |
| `expr_const_val(e, v)` | `ValueExpr` `e` 持有常量 `ValId` `v` |
| `val_type_shape(v, sh)` | 常量 `v` 求值后对应的 `Runtime::Value` 静态布局 Shape 为 `sh` |
| `val_sym(v, sym)` | 常量 `v` 是 `SymbolVal(sym)` |
| `val_proto(v, p)` | 常量 `v` 是 `Prototype` `p` |
| `val_shape(v, sh)` | 常量 `v` 是指向布局 `sh` 的 `ShapeVal`（即 `Pointer(Shape)`） |
| `struct_field(v, field_sym, child_v)` | `StructVal` `v` 的直接子字段 `field_sym` 持有常量 `child_v`（单跳） |
| `is_ast_proto(p)` | 原型 `p` 是 `AstProtoVal`（含入口 `0`） |
| `proto_return_shape(p, sh)` | 非 AST 原型（Intrinsic / FFI）的已知返回值 Shape 为 `sh` |
| `proto_may_escape_this(p)` | 原型 `p` 可能以黑盒方式反射或逃逸 `#this`（如 FFI / RuntimeIntrinsic） |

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
3. **双轨 Shape 推导与 `#write` 形状不变性**：
   - `expr_type_shape(f, e, sh)` 追踪表达式求值结果本身的布局（例如 `#bind` 恒为 `SH_RAW1`，`#this`/`#field`/`#block` 恒为 `SH_POINTER`）。
   - `expr_shape_val(f, e, sh)` 追踪 `Pointer(Shape)` 值所指向的目标布局；`#shape(x)` 将 `expr_type_shape(x, sh)` 桥接为 `expr_shape_val(#shape(x), sh)`。
   - **关键不变量**：Lang Core 规定 `#write(dst, val)` 不允许改变槽位的 Shape。因此 `#write` 会将目标槽标记为 `slot_unknown_val`（运行期值不再是单一常量），但**保留 `slot_type_shape` 不变**，确保可变循环变量（如 `bench_loop.lang` 的计数器）仍可维持静态类型与 `StaticFrame`。
4. **逃逸与健全性传播**：
   - 只要指向某帧或其槽位的指针被 `#break` 返回、绑定到其他帧、通过 `#write` 写出、通过 `#resume` 跨协程发送，或帧内运行了 `proto_may_escape_this` 原型，即标记 `frame_escapes(target_f)`。
   - 所有无法静态确定值的表达式/槽位同步传播 `expr_unknown_val` / `expr_unknown_shape`，防止后续聚合误判单态。

### Stratum 2：唯一常量与单态调用聚合

对 Stratum 1 的结果做 `count` 聚合与 `!unknown` 过滤：
- `expr_const_sym(e, sym)`：表达式 `e` 唯一且无 `unknown` 的常量 `Symbol`。
- `expr_static_shape(e, sh)`：表达式 `e` 唯一且无 `unknown` 的静态布局 Shape。
- `expr_const_shape_val(e, sh)`：表达式 `e`（含 `#shape(x)`）唯一指向的目标 Shape。
- `monomorphic_eval(ev, p)` / `monomorphic_block(b, p)` / `monomorphic_branch(br, idx, p)`：候选目标唯一（`count = 1`）且无 `unknown` 目标的调用与分支点。
- `expr_static_frame(e, target_f)` / `expr_static_slot(e, target_f, sym)`：静态唯一指向某帧或其固定槽位的指针表达式（驱动 1c 的直接 `alloca` 读写）。

### Stratum 3 & 4：动态键检测与 `StaticFrame`

- **Stratum 3 (`frame_dynamic_field`)**：若对某帧的 `#field` 或 `#bind` 的键表达式不满足 `expr_const_sym(key_e, _)`，则标记该帧存在动态键。
- **Stratum 3→4 (`frame_disqualified` 向上传递 & `static_frame`)**：汇总 5 类阻断条件（逃逸、动态键、动态 alloc、未知 eval、协程操作）并沿 `frame_parent(child_f, parent_f)` 向上传递（若子帧无法静态化而留在运行时 `FrameStack`，其父帧也必须留在运行时栈上以保证子帧 `#parent(#this)` 健全）；最终 `!frame_disqualified(f)` 的 `#block` 帧即为 `static_frame`，并导出 `frame_static_slot(f, sym, sh)`。

---

## 5. IDB 输出表与下游优化映射

| IDB `.output` 关系 | 供 `LlvmBackend` 驱动的优化 |
| :--- | :--- |
| `static_frame(f)` + `frame_static_slot(f, sym, sh)` + `expr_static_frame/slot` | 静态帧消除（LLVM `alloca` + `SROA`/寄存器提升 + 站点直接读写） |
| `monomorphic_eval` / `monomorphic_block` / `monomorphic_branch` | 单态 `Prototype` 去虚化、直调与内联 |
| `expr_const_sym(e, sym)` | 常量 `#field` 静态偏移 `GEP` |
| `expr_static_shape(e, sh)` + `expr_const_shape_val(e, sh)` | 折叠 `p_smart_bind` 与 `ops.lang` 的运行期 Shape 分发及标量去装箱 |

---

## 6. 当前精度边界（0-CFA）与后续演进

首版规则为 **0-CFA（上下文不敏感）**：同一个 `Prototype` 在多处被 `#evaluate` 时，其内部表达式的结果按所在 `#block` 帧合并；若高阶函数（例如 `tests/benchmarks/bench_calls.lang` 中的 `apply_twice`）在两个调用点分别接收不同函数 `inc` 和 `dbl`，0-CFA 下其 `eval_target` 基数为 2（非单态）。

后续 Slice 2 如需拆开多态高阶 helper，只需给 `proto_runs_in`、`expr_*`、`slot_*` 增加一列调用点上下文 `ctx`（1-CFA），EDB 抽取器与下游 `AnalysisResult` 接口无需大改。
