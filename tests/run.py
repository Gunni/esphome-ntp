#!/usr/bin/env python3
"""Build and run the core's host tests and the simulator.

  python3 tests/run.py              unit tests + simulator (release-ish build)
  python3 tests/run.py --sanitize address   the same under ASan + UBSan
  python3 tests/run.py --sanitize thread    the same under TSan (the seqlock test)
  python3 tests/run.py --only tests|sim     unit tests (core, gps_pps, ntp_server, ntp_info, transport) or the simulator
  python3 tests/run.py --sim-args "--scenario wifi_1 --verbose"
  python3 tests/run.py --families dual   only the dual-stack build (default: dual, then the core
                                         tests again IPv4-only and IPv6-only)

Needs CMake and a C++17 compiler (g++ or clang++); no network, no ESPHome. The build goes to
build/<sanitizer>/<families>/ (gitignored). Exit status is non-zero when anything fails.
"""

from __future__ import annotations

import argparse
from pathlib import Path
import shlex
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
PROJECT = HERE.parent


def run(cmd: list[str]) -> int:
    print("+", shlex.join(cmd), flush=True)
    return subprocess.call(cmd)


def same_output(first: Path, second: Path) -> int:
    """Both programs print the same: 0, else 1 and the first line that differs."""
    print(f"+ {first.name} and {second.name}: the same output", flush=True)
    outs = [
        subprocess.run([str(p)], capture_output=True, text=True, check=False).stdout
        for p in (first, second)
    ]
    if outs[0] and outs[0] == outs[1]:
        return 0
    lines = [o.splitlines() for o in outs]
    at = next(
        (i for i, (a, b) in enumerate(zip(*lines, strict=False)) if a != b),
        min(len(lines[0]), len(lines[1])),
    )
    print(f"FAILED: the outputs differ from line {at + 1}")
    for name, out in zip((first.name, second.name), lines, strict=True):
        print(f"  {name}: {out[at] if at < len(out) else '(ends)'}")
    return 1


def main() -> int:
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    ap.add_argument("--sanitize", choices=["address", "thread"], default=None)
    ap.add_argument("--only", choices=["tests", "sim"], default=None)
    ap.add_argument("--sim-args", default="", help="extra arguments for ntp_sim")
    ap.add_argument(
        "--test-filter", default="", help="substring of the unit test names to run"
    )
    ap.add_argument(
        "--families",
        choices=["all", "dual", "v4", "v6"],
        default="all",
        help="address families to build: dual (everything), v4 / v6 (core tests only), or all three",
    )
    args = ap.parse_args()

    if shutil.which("cmake") is None:
        print("cmake not found on PATH", file=sys.stderr)
        return 2
    gen = ["-G", "Ninja"] if shutil.which("ninja") else []

    def configure(families: str) -> Path | None:
        build = PROJECT / "build" / (args.sanitize or "default") / families
        if (
            run(
                [
                    "cmake",
                    "-S",
                    str(HERE),
                    "-B",
                    str(build),
                    *gen,
                    f"-DNTP_SANITIZE={args.sanitize or ''}",
                    f"-DNTP_FAMILIES={families}",
                ]
            )
            != 0
        ):
            return None
        return build

    status = 0
    # IPv4-only and IPv6-only: the core tests (addresses, refids); the rest doesn't depend on the families.
    for families in ("v4", "v6"):
        if args.families not in ("all", families) or args.only == "sim":
            continue
        build = configure(families)
        if (
            build is None
            or run(
                ["cmake", "--build", str(build), "--parallel", "--target", "core_tests"]
            )
            != 0
        ):
            return 1
        cmd = [str(build / "core_tests")]
        if args.test_filter:
            cmd.append(args.test_filter)
        status |= run(cmd)
    if args.families not in ("all", "dual"):
        print("\nALL PASSED" if status == 0 else "\nFAILED")
        return 0 if status == 0 else 1
    build = configure("dual")
    if build is None or run(["cmake", "--build", str(build), "--parallel"]) != 0:
        return 1

    if args.only in (None, "tests"):
        cmd = [str(build / "core_tests")]
        if args.test_filter:
            cmd.append(args.test_filter)
        status |= run(cmd)
    for extra in (
        "gps_pps_tests",
        "ntp_server_tests",
        "ntp_info_tests",
        "transport_tests",
    ):
        if args.only in (None, "tests") and (build / extra).exists():
            cmd = [str(build / extra)]
            if args.test_filter:
                cmd.append(args.test_filter)
            status |= run(cmd)
    if args.only in (None, "sim") and (build / "ntp_sim").exists():
        status |= run([str(build / "ntp_sim"), *shlex.split(args.sim_args)])
    if args.only in (None, "tests") and (build / "ntp_sim_client_only").exists():
        status |= same_output(build / "ntp_sim", build / "ntp_sim_client_only")
    print("\nALL PASSED" if status == 0 else "\nFAILED")
    return 0 if status == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
