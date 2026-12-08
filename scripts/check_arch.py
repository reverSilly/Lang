#!/usr/bin/env python3
"""Repository architecture & guardrail checks for reverSilly/Lang.

Designed as a fast, deterministic CI gate (zero third-party dependencies):
  1. Acyclic module dependency DAG assertion (Kahn topological sort)
  2. Module #include dependency boundary enforcement under compiler/
  3. Soufflé .output relation consumption check (static_analysis.dl -> StaticAnalysis.cpp)
  4. AGENTS.md relative path link integrity (anti-rot)
  5. Source file line-count guardrail under compiler/
"""

from __future__ import annotations

import os
import re
import sys
from collections import deque
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# Explicit allow-list of cross-module #include edges inside compiler/ (strict acyclic DAG).
ALLOWED_DEPS: dict[str, set[str]] = {
    "utility":  set(),
    "ast":      {"utility"},
    "parser":   {"ast", "utility"},
    "runtime":  {"ast", "utility"},
    "eval":     {"ast", "runtime", "utility"},
    "opt":      {"ast", "runtime", "utility"},
    "analysis": {"ast", "opt", "runtime", "utility"},
    "aot":      {"ast", "runtime", "utility"},
    "backend":  {"analysis", "aot", "ast", "opt", "runtime", "utility"},
    "caps":     {"ast", "backend", "eval", "opt", "parser", "runtime", "utility"},
}

MAX_SOURCE_LINES = 1500
INCLUDE_RE = re.compile(r'^\s*#include\s+"([^"]+)"', re.MULTILINE)
MD_LINK_RE = re.compile(r'\[[^\]]+\]\(([^)#]+)(?:#[^)]+)?\)')


def check_dag_acyclic() -> list[str]:
    in_degree: dict[str, int] = {m: 0 for m in ALLOWED_DEPS}
    adj: dict[str, list[str]] = {m: [] for m in ALLOWED_DEPS}
    for src, deps in ALLOWED_DEPS.items():
        for dst in deps:
            if dst not in ALLOWED_DEPS:
                return [f"[arch/dag] Unknown dependency '{dst}' referenced by '{src}'."]
            adj[dst].append(src)
            in_degree[src] += 1

    q = deque(m for m, deg in in_degree.items() if deg == 0)
    visited = 0
    while q:
        node = q.popleft()
        visited += 1
        for nxt in adj[node]:
            in_degree[nxt] -= 1
            if in_degree[nxt] == 0:
                q.append(nxt)

    if visited != len(ALLOWED_DEPS):
        cyclic = sorted(m for m, deg in in_degree.items() if deg > 0)
        return [f"[arch/dag] ALLOWED_DEPS contains a dependency cycle involving: {cyclic}."]
    return []


def check_module_deps() -> list[str]:
    errors: list[str] = []
    compiler_dir = ROOT / "compiler"
    for src_mod, allowed in ALLOWED_DEPS.items():
        mod_dir = compiler_dir / src_mod
        if not mod_dir.is_dir():
            continue
        for path in sorted(mod_dir.rglob("*")):
            if path.suffix not in {".h", ".hpp", ".cpp", ".cc"}:
                continue
            text = path.read_text(encoding="utf-8", errors="replace")
            for lineno, line in enumerate(text.splitlines(), 1):
                m = INCLUDE_RE.match(line)
                if not m:
                    continue
                inc = m.group(1)
                target = Path(os.path.normpath(path.parent / inc))
                try:
                    rel = target.relative_to(compiler_dir)
                except ValueError:
                    continue
                if len(rel.parts) < 2:
                    continue
                dst_mod = rel.parts[0]
                if dst_mod == src_mod or dst_mod not in ALLOWED_DEPS:
                    continue
                if dst_mod not in allowed:
                    rel_src = path.relative_to(ROOT)
                    errors.append(
                        f"[arch/deps] {rel_src}:{lineno}: forbidden include '{inc}' "
                        f"({src_mod} -> {dst_mod}; allowed from {src_mod}: {sorted(allowed)}). "
                        f"Move shared types to a lower layer or invert the dependency."
                    )
    return errors


def check_souffle_outputs() -> list[str]:
    errors: list[str] = []
    dl_path = ROOT / "compiler/analysis/static_analysis.dl"
    cpp_path = ROOT / "compiler/analysis/StaticAnalysis.cpp"
    if not dl_path.is_file() or not cpp_path.is_file():
        return errors

    dl_text = dl_path.read_text(encoding="utf-8")
    cpp_text = cpp_path.read_text(encoding="utf-8")

    # Collect direct `.output <name>` declarations (skipping macro parameter `OUT`).
    outputs = set(re.findall(r"^\s*\.output\s+([a-z][a-z0-9_]*)\b", dl_text, re.MULTILINE))
    # Collect macro-generated `.output` relations from `UNIQUE_1_OUTPUT(name, ...)`.
    outputs.update(
        re.findall(r"^\s*UNIQUE_1_OUTPUT\(\s*([a-z][a-z0-9_]*)\s*,", dl_text, re.MULTILINE)
    )

    for rel in sorted(outputs):
        if f'"{rel}"' not in cpp_text:
            errors.append(
                f"[arch/souffle] compiler/analysis/static_analysis.dl outputs '{rel}', "
                f"but compiler/analysis/StaticAnalysis.cpp does not read rel(\"{rel}\"). "
                f"Either consume it in StaticAnalysis.cpp or remove the dead .output directive."
            )
    return errors


def check_agents_md_links() -> list[str]:
    errors: list[str] = []
    agents_md = ROOT / "AGENTS.md"
    if not agents_md.is_file():
        return ["[arch/docs] Missing root AGENTS.md."]

    text = agents_md.read_text(encoding="utf-8")
    for lineno, line in enumerate(text.splitlines(), 1):
        for target in MD_LINK_RE.findall(line):
            if target.startswith(("http://", "https://", "mailto:")):
                continue
            resolved = (ROOT / target).resolve()
            if not resolved.exists():
                errors.append(
                    f"[arch/docs] AGENTS.md:{lineno}: broken link '{target}'. "
                    f"Update AGENTS.md to match the current repository layout."
                )
    return errors


def check_file_sizes() -> list[str]:
    errors: list[str] = []
    compiler_dir = ROOT / "compiler"
    for mod in ALLOWED_DEPS:
        mod_dir = compiler_dir / mod
        if not mod_dir.is_dir():
            continue
        for path in sorted(mod_dir.rglob("*")):
            if path.suffix not in {".h", ".hpp", ".cpp", ".cc", ".dl"}:
                continue
            nlines = sum(1 for _ in path.open("rb"))
            if nlines > MAX_SOURCE_LINES:
                rel = path.relative_to(ROOT)
                errors.append(
                    f"[arch/size] {rel} has {nlines} lines (limit: {MAX_SOURCE_LINES}). "
                    f"Split responsibilities into focused translation units before adding more code."
                )
    return errors


def main() -> int:
    checks = [
        ("module dependency DAG acyclicity", check_dag_acyclic),
        ("module dependency boundaries", check_module_deps),
        ("Soufflé .output consumption", check_souffle_outputs),
        ("AGENTS.md link integrity", check_agents_md_links),
        ("source file size guardrail", check_file_sizes),
    ]
    all_errors: list[str] = []
    for name, fn in checks:
        errs = fn()
        if errs:
            all_errors.extend(errs)
        else:
            print(f"OK: {name}")

    if all_errors:
        print(f"\nFAILED ({len(all_errors)} violation(s)):", file=sys.stderr)
        for err in all_errors:
            print(f"  - {err}", file=sys.stderr)
        return 1

    print("\nAll architecture guardrail checks passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
