#!/usr/bin/env python3
"""Differential test runner for reverSilly/Lang.

Compares observable behavior (exit code + stdout) across execution paths:
  Path 1 (Oracle): Pure Interpreter (`lib/std/run.lang`)
  Path 2:          Opt + Interpreter (`tests/run_opt.lang`)
  Path 3 (opt-in): LLVM AOT (`lib/std/build_llvm.lang` + link + execute)
"""

from __future__ import annotations

import argparse
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def run_cmd(cmd: list[str], cwd: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(cmd, cwd=cwd, text=True, capture_output=True)


def report_mismatch(
    test_path: str,
    other_name: str,
    oracle: subprocess.CompletedProcess[str],
    other: subprocess.CompletedProcess[str],
) -> None:
    print(f"DIFF FAILURE on {test_path}: Pure Interpreter vs {other_name}", file=sys.stderr)
    print(f"  [Oracle] rc={oracle.returncode}", file=sys.stderr)
    if oracle.stdout:
        print(f"  [Oracle stdout]\n{oracle.stdout}", file=sys.stderr)
    if oracle.stderr:
        print(f"  [Oracle stderr]\n{oracle.stderr}", file=sys.stderr)
    print(f"  [{other_name}] rc={other.returncode}", file=sys.stderr)
    if other.stdout:
        print(f"  [{other_name} stdout]\n{other.stdout}", file=sys.stderr)
    if other.stderr:
        print(f"  [{other_name} stderr]\n{other.stderr}", file=sys.stderr)


def main() -> int:
    ap = argparse.ArgumentParser(description="Run multi-backend differential test for a .lang file.")
    ap.add_argument("--lang", required=True, help="Path to lang compiler executable")
    ap.add_argument("--test", required=True, help="Path to target .lang test file")
    ap.add_argument("--expect-rc", type=int, default=0, help="Expected exit code (default: 0)")
    ap.add_argument("--aot", action="store_true", help="Also compile and run LLVM AOT path")
    ap.add_argument("--cxx", default="g++", help="C++ compiler for linking AOT object")
    ap.add_argument("--aot-rt", default="", help="Path to liblang_aot_rt.a")
    ap.add_argument("--rt-core", default="", help="Path to liblang_rt_core.a")
    args = ap.parse_args()

    lang_bin = str(Path(args.lang).resolve())
    test_path = str(Path(args.test).resolve())

    # Path 1: Oracle — Pure Interpreter
    p_interp = run_cmd([lang_bin, "lib/std/start.lang", "lib/std/run.lang", test_path], ROOT)
    if p_interp.returncode != args.expect_rc:
        print(
            f"ORACLE FAILURE on {args.test}: expected rc={args.expect_rc}, got {p_interp.returncode}\n"
            f"stdout:\n{p_interp.stdout}\nstderr:\n{p_interp.stderr}",
            file=sys.stderr,
        )
        return 1

    # Path 2: Opt + Interpreter
    p_opt = run_cmd([lang_bin, "lib/std/start.lang", "tests/run_opt.lang", test_path], ROOT)
    if p_opt.returncode != p_interp.returncode or p_opt.stdout != p_interp.stdout:
        report_mismatch(args.test, "Opt+Interpreter", p_interp, p_opt)
        return 1

    # Path 3: LLVM AOT (optional)
    if args.aot:
        if not args.aot_rt or not args.rt_core:
            print("ERROR: --aot requires --aot-rt and --rt-core", file=sys.stderr)
            return 2
        with tempfile.TemporaryDirectory(prefix="lang_diff_aot_") as tmp:
            tmp_dir = Path(tmp)
            stem = Path(test_path).stem
            obj_path = tmp_dir / f"{stem}.o"
            exe_path = tmp_dir / f"{stem}_aot"

            p_emit = run_cmd(
                [lang_bin, "lib/std/start.lang", "lib/std/build_llvm.lang", test_path, str(obj_path)],
                ROOT,
            )
            if p_emit.returncode != 0:
                print(
                    f"AOT EMIT FAILURE on {args.test} (rc={p_emit.returncode})\n"
                    f"stdout:\n{p_emit.stdout}\nstderr:\n{p_emit.stderr}",
                    file=sys.stderr,
                )
                return 1

            p_link = run_cmd(
                [args.cxx, str(obj_path), args.aot_rt, args.rt_core, "-lffi", "-ldl", "-o", str(exe_path)],
                ROOT,
            )
            if p_link.returncode != 0:
                print(
                    f"AOT LINK FAILURE on {args.test} (rc={p_link.returncode})\n"
                    f"stdout:\n{p_link.stdout}\nstderr:\n{p_link.stderr}",
                    file=sys.stderr,
                )
                return 1

            p_aot = run_cmd([str(exe_path)], ROOT)
            if p_aot.returncode != p_interp.returncode or p_aot.stdout != p_interp.stdout:
                report_mismatch(args.test, "LLVM AOT", p_interp, p_aot)
                return 1

    return 0


if __name__ == "__main__":
    sys.exit(main())
