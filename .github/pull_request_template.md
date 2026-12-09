## 关联 Issue
Closes #

## 改动摘要
- 

## 自检清单
- [ ] 遵循 `AGENTS.md` 与 `std/design/CORE_SPEC.md`（若修改了 Core 契约、模块边界或 ABI，已同步更新对应文档 / ADR）
- [ ] 无残留兼容胶水或死字段（内部 API 改动已同步更新全部调用点）
- [ ] 已完成**减法审计**（测试通过后复查 diff，清除了临时状态、冗余包装与死分支）
- [ ] `lib/std/syntax/` 中的纯运行时逻辑优先写为 `Prototype`（AST 仅作薄胶水）
- [ ] 本地已通过 `python3 scripts/check_arch.py`
- [ ] 本地已通过 `ctest --test-dir build --output-on-failure`（或对应 `build` 目录）
- [ ] 本地已通过 `tests/test_pack_exe.lang` 打包端到端验证（exit 42）
