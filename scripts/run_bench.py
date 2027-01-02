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


HARNESS_CPP = r"""
#include <chrono>
#include <cstdint>
#include <cstdio>

struct LangRtCtx;
extern "C" const uint64_t lang_root_frame_bytes;
extern "C" const uint64_t lang_root_scratch_bytes;
extern "C" LangRtCtx* lang_rt_ctx_create_with_stacks(
    int argc, const char* const* argv, uint64_t fb, uint64_t sb);
extern "C" void lang_rt_ctx_destroy(LangRtCtx* ctx);
struct LangVal { uint64_t a, b; };
extern "C" LangVal lang_user_main(LangRtCtx* ctx, uint8_t* out_is_break);
extern "C" int lang_rt_extract_exit_code(LangRtCtx* ctx, LangVal v);

extern "C" int __wrap_main(int argc, char** argv) {
    LangRtCtx* ctx = lang_rt_ctx_create_with_stacks(
        argc, argv, lang_root_frame_bytes, lang_root_scratch_bytes);
    uint8_t is_break = 0;
    const auto t0 = std::chrono::steady_clock::now();
    LangVal res = lang_user_main(ctx, &is_break);
    const auto t1 = std::chrono::steady_clock::now();
    const int rc = lang_rt_extract_exit_code(ctx, res);
    lang_rt_ctx_destroy(ctx);
    if (rc != 0) return rc;
    const double main_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    std::printf("LANG_BENCH_MAIN_MS=%.6f\n", main_ms);
    return 0;
}
"""


def run_checked(cmd: list[str], cwd: Path) -> subprocess.CompletedProcess[str]:
    proc = subprocess.run(cmd, cwd=cwd, text=True, capture_output=True)
    if proc.returncode != 0:
        raise RuntimeError(
            f"Command failed (exit {proc.returncode}): {' '.join(cmd)}\n"
            f"stdout:\n{proc.stdout}\nstderr:\n{proc.stderr}"
        )
    return proc


def measure_executable(exe: Path, runs: int, cwd: Path) -> tuple[float, float]:
    """Run executable `runs` times (plus 1 warmup), return median (main_ms, wall_ms).

    Each sample runs in its own process so `lang_module_const_init` cannot observe a
    recycled `LangRtCtx*` address from a previous destroy/create cycle.
    """
    run_checked([str(exe)], cwd=cwd)
    main_samples_ms: list[float] = []
    wall_samples_ms: list[float] = []
    for _ in range(runs):
        t0 = time.perf_counter()
        proc = run_checked([str(exe)], cwd=cwd)
        wall_samples_ms.append((time.perf_counter() - t0) * 1000.0)
        m = re.search(r"LANG_BENCH_MAIN_MS=([\d.]+)", proc.stdout)
        if not m:
            raise RuntimeError(f"Missing LANG_BENCH_MAIN_MS in output of {exe}:\n{proc.stdout}")
        main_samples_ms.append(float(m.group(1)))
    return statistics.median(main_samples_ms), statistics.median(wall_samples_ms)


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
        harness_src = work_dir / "bench_harness.cpp"
        harness_obj = work_dir / "bench_harness.o"
        harness_src.write_text(HARNESS_CPP)
        run_checked([args.cxx, "-O2", "-c", str(harness_src), "-o", str(harness_obj)], cwd=ROOT)

        empty_src = work_dir / "empty.lang"
        empty_src.write_text("${}\n")
        bench_specs = [("empty", str(empty_src)), *LANG_BENCHMARKS]

        cpp_refs = run_cpp_reference(args.cxx, work_dir)
        rows: list[tuple[str, float, float, float, float | None]] = []

        for name, rel_src in bench_specs:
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
                [
                    args.cxx,
                    str(obj_path),
                    str(harness_obj),
                    str(aot_rt),
                    str(rt_core),
                    "-lffi",
                    "-ldl",
                    "-Wl,--wrap=main",
                    "-o",
                    str(exe_path),
                ],
                cwd=ROOT,
            )
            compile_ms = (time.perf_counter() - t_compile0) * 1000.0
            main_ms, wall_ms = measure_executable(exe_path, args.runs, ROOT)
            rows.append((name, compile_ms, main_ms, wall_ms, cpp_refs.get(name)))

    if args.markdown:
        print(f"## LLVM AOT Benchmarks (median of {args.runs} runs)\n")
        print("| Benchmark | AOT Build+Link (ms) | Lang Main (ms) | Wall (ms) | C++ `-O2` Ref (ms) | Ratio (Main / C++) |")
        print("| :--- | ---: | ---: | ---: | ---: | ---: |")
        for name, compile_ms, main_ms, wall_ms, cpp_ms in rows:
            if cpp_ms is not None and cpp_ms > 0:
                cpp_str = f"{cpp_ms:.4f}"
                ratio_str = f"{main_ms / cpp_ms:.1f}x"
            else:
                cpp_str = "—"
                ratio_str = "—"
            print(f"| `{name}` | {compile_ms:.1f} | {main_ms:.3f} | {wall_ms:.2f} | {cpp_str} | {ratio_str} |")
        print()
    else:
        print(f"LLVM AOT Benchmarks (median of {args.runs} runs):")
        for name, compile_ms, main_ms, wall_ms, cpp_ms in rows:
            ref = f" | C++ -O2: {cpp_ms:.4f} ms ({main_ms / cpp_ms:.1f}x)" if cpp_ms else ""
            print(f"  {name:<18} build+link: {compile_ms:7.1f} ms | main: {main_ms:7.3f} ms | wall: {wall_ms:6.2f} ms{ref}")

    return 0


if __name__ == "__main__":
    sys.exit(main())
