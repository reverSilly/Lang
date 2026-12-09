#!/usr/bin/env python3
"""Compile and run Lang LLVM AOT benchmarks and compare against C++ -O2 reference.

Usage:
  python3 scripts/run_bench.py --build-dir build-llvm --cxx g++-14 --runs 5 --markdown
"""

from __future__ import annotations

import argparse
import re
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

LANG_BENCHMARKS = [
    ("bench_loop", "tests/benchmarks/bench_loop.lang"),
    ("bench_calls", "tests/benchmarks/bench_calls.lang"),
    ("bench_mem_struct", "tests/benchmarks/bench_mem_struct.lang"),
]


def run_checked(cmd: list[str], cwd: Path) -> subprocess.CompletedProcess[str]:
    proc = subprocess.run(cmd, cwd=cwd, text=True, capture_output=True)
    if proc.returncode != 0:
        raise RuntimeError(
            f"Command failed (exit {proc.returncode}): {' '.join(cmd)}\n"
            f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}"
        )
    return proc


def measure_executable(exe: Path, runs: int, cwd: Path) -> float:
    """Run executable `runs` times (plus 1 warmup), verify exit 0, return median ms."""
    run_checked([str(exe)], cwd=cwd)
    samples_ms: list[float] = []
    for _ in range(runs):
        t0 = time.perf_counter()
        run_checked([str(exe)], cwd=cwd)
        samples_ms.append((time.perf_counter() - t0) * 1000.0)
    return statistics.median(samples_ms)


def run_cpp_reference(cxx: str, work_dir: Path) -> dict[str, float]:
    cpp_src = ROOT / "tests/benchmarks/bench_cpp.cpp"
    cpp_exe = work_dir / "bench_cpp"
    run_checked([cxx, "-std=c++23", "-O2", str(cpp_src), "-o", str(cpp_exe)], cwd=ROOT)
    proc = run_checked([str(cpp_exe)], cwd=ROOT)
    refs: dict[str, float] = {}
    for line in proc.stdout.splitlines():
        m = re.search(r"(bench_\w+)\s+per-run:\s+([\d.]+)\s+us", line)
        if m:
            refs[m.group(1)] = float(m.group(2)) / 1000.0
    return refs


def main() -> int:
    ap = argparse.ArgumentParser(description="Run Lang LLVM AOT benchmarks.")
    ap.add_argument("--build-dir", default="build-llvm", help="CMake build directory containing lang and runtime libs")
    ap.add_argument("--cxx", default="g++", help="C++ compiler used to link AOT objects and compile bench_cpp")
    ap.add_argument("--runs", type=int, default=5, help="Measured runs per benchmark (median reported)")
    ap.add_argument("--markdown", action="store_true", help="Emit GitHub-flavored Markdown summary table")
    args = ap.parse_args()

    build_dir = (ROOT / args.build_dir).resolve()
    lang_bin = build_dir / "lang"
    aot_rt = build_dir / "liblang_aot_rt.a"
    rt_core = build_dir / "liblang_rt_core.a"

    for req in (lang_bin, aot_rt, rt_core):
        if not req.is_file():
            print(f"ERROR: missing required build artifact: {req}", file=sys.stderr)
            return 1

    with tempfile.TemporaryDirectory(prefix="lang_bench_") as tmp:
        work_dir = Path(tmp)
        cpp_refs = run_cpp_reference(args.cxx, work_dir)
        rows: list[tuple[str, float, float, float | None]] = []

        for name, rel_src in LANG_BENCHMARKS:
            obj_path = work_dir / f"{name}.o"
            exe_path = work_dir / f"{name}_aot"

            t_compile0 = time.perf_counter()
            run_checked(
                [
                    str(lang_bin),
                    "lib/std/start.lang",
                    "lib/std/build_llvm.lang",
                    rel_src,
                    str(obj_path),
                ],
                cwd=ROOT,
            )
            run_checked(
                [args.cxx, str(obj_path), str(aot_rt), str(rt_core), "-lffi", "-ldl", "-o", str(exe_path)],
                cwd=ROOT,
            )
            compile_ms = (time.perf_counter() - t_compile0) * 1000.0
            run_ms = measure_executable(exe_path, args.runs, ROOT)
            rows.append((name, compile_ms, run_ms, cpp_refs.get(name)))

    if args.markdown:
        print(f"## LLVM AOT Benchmarks (median of {args.runs} runs)\n")
        print("| Benchmark | AOT Build+Link (ms) | Lang AOT Run (ms) | C++ `-O2` Ref (ms) | Ratio (Lang / C++) |")
        print("| :--- | ---: | ---: | ---: | ---: |")
        for name, compile_ms, run_ms, cpp_ms in rows:
            if cpp_ms is not None and cpp_ms > 0:
                cpp_str = f"{cpp_ms:.4f}"
                ratio_str = f"{run_ms / cpp_ms:.1f}x"
            else:
                cpp_str = "—"
                ratio_str = "—"
            print(f"| `{name}` | {compile_ms:.1f} | {run_ms:.2f} | {cpp_str} | {ratio_str} |")
        print()
    else:
        print(f"LLVM AOT Benchmarks (median of {args.runs} runs):")
        for name, compile_ms, run_ms, cpp_ms in rows:
            ref = f" | C++ -O2: {cpp_ms:.4f} ms ({run_ms / cpp_ms:.1f}x)" if cpp_ms else ""
            print(f"  {name:<18} build+link: {compile_ms:7.1f} ms | run: {run_ms:7.2f} ms{ref}")

    return 0


if __name__ == "__main__":
    sys.exit(main())
