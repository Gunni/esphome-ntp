#!/usr/bin/env python3
"""Build and run the core's host tests and the simulator.

  python3 tests/run.py              unit tests + simulator (release-ish build)
  python3 tests/run.py --sanitize address   the same under ASan + UBSan
  python3 tests/run.py --sanitize thread    the same under TSan (data races, memory orders)
  python3 tests/run.py --only tests|sim     unit tests (core in two forms, gps_pps, ntp_server, ntp_info,
                                            transports, flash hook) or the simulator
  python3 tests/run.py --sim-args "--scenario wifi_1 --verbose"
  python3 tests/run.py --families dual   only the dual-stack build (default: dual, then the core
                                         tests again IPv4-only and IPv6-only). The dual build runs the core
                                         tests twice: in full, and as a client alone (no reference clocks)

Needs CMake and a C++17 compiler (g++ or clang++); no network, no ESPHome. The build goes to
build/<sanitizer>/<families>/ (gitignored). Exit status is non-zero when anything fails.

The programs of a run are removed before the build, so none is stale. A program the build did not make
is a failure, and so is a run of the unit tests where --test-filter selects no case in any program. A filter
with --only sim selects nothing in the simulator and is not an error.
"""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
PROJECT = HERE.parent


UNIT_PROGRAMS = (
    "core_tests",
    "core_tests_client_only",
    "gps_pps_tests",
    "ntp_server_tests",
    "ntp_info_tests",
    "transport_tests",
    "flash_ops_tests",
    "bsd_transport_tests",
)
SIM_PROGRAMS = ("ntp_sim", "ntp_sim_client_only")


def run(cmd: list[str]) -> int:
    print("+", shlex.join(cmd), flush=True)
    return subprocess.call(cmd)


def run_unit(cmd: list[str]) -> tuple[int, int]:
    """Run a unit test program: its exit status and the number of cases it ran. A program that ends with status 0
    before its summary line did not run all its cases: status 1."""
    print("+", shlex.join(cmd), flush=True)
    selected = 0
    summary = False
    with subprocess.Popen(cmd, stdout=subprocess.PIPE, text=True) as proc:
        assert proc.stdout is not None
        for line in proc.stdout:
            print(line, end="", flush=True)
            found = re.match(r"(\d+) test cases", line)
            if found:
                selected += int(found.group(1))
                summary = True
    if proc.returncode == 0 and not summary:
        print(f"FAILED: {Path(cmd[0]).name} ended without its summary line")
        return 1, selected
    return proc.returncode, selected


def verdict(
    status: int,
    missing: list[str],
    selected: int,
    filtered: bool,
    unit_tests: bool = True,
) -> str:
    """The last line of a run: ALL PASSED only when every program ran, none failed and, when the unit tests
    run with a filter, a case ran."""
    if missing:
        return "FAILED: not built: " + ", ".join(missing)
    if status != 0:
        return "FAILED"
    if filtered and unit_tests and selected == 0:
        return "FAILED: the filter selects no test case"
    return "ALL PASSED"


def how_it_ended(returncode: int) -> str:
    """Words for a non-zero return code: a signal when negative, else the exit status."""
    if returncode < 0:
        return f"killed by signal {-returncode}"
    return f"exited with status {returncode}"


def same_output(first: Path, second: Path) -> int:
    """Both programs exit with status 0 and print the same: 0, else 1 and every failing run (with the last
    lines of its output) or the first line that differs."""
    print(f"+ {first.name} and {second.name}: the same output", flush=True)
    runs = [
        subprocess.run([str(p)], capture_output=True, text=True, check=False)
        for p in (first, second)
    ]
    failed = [
        (p, r) for p, r in zip((first, second), runs, strict=True) if r.returncode != 0
    ]
    if failed:
        print(
            "FAILED: "
            + "; ".join(f"{p.name} {how_it_ended(r.returncode)}" for p, r in failed)
        )
        for p, r in failed:
            # Long enough for a sanitizer report, which has the finding at its top.
            tail = (r.stderr.strip() or r.stdout.strip()).splitlines()[-80:]
            for line in tail:
                print(f"  {p.name}: {line}")
        return 1
    outs = [r.stdout for r in runs]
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


def ubsan_must_fail(exe: Path) -> int:
    """The program with a signed overflow, built like the tests, must abort: UBSan findings are fatal. The
    options of the caller are left out: halt_on_error=1 would stop the program without the compile flag."""
    print(f"+ {exe.name}: a UBSan finding must exit non-zero", flush=True)
    env = {**os.environ, "UBSAN_OPTIONS": "halt_on_error=0"}
    r = subprocess.run([str(exe)], capture_output=True, text=True, check=False, env=env)
    if r.returncode != 0 and "runtime error" in r.stderr:
        return 0
    print(
        f"FAILED: exit status {r.returncode}, a UBSan finding did not stop the program"
    )
    print(r.stderr[-3000:])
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
    if args.only == "sim" and args.families in ("v4", "v6"):
        ap.error("the simulator needs --families dual")
    if args.sanitize == "address":
        # A finding aborts the program (-fno-sanitize-recover=undefined); the trace says where it comes from.
        os.environ.setdefault("UBSAN_OPTIONS", "print_stacktrace=1")

    if shutil.which("cmake") is None:
        print("cmake not found on PATH", file=sys.stderr)
        return 2
    gen = ["-G", "Ninja"] if shutil.which("ninja") else []

    def configure(families: str, programs: tuple[str, ...]) -> Path | None:
        build = PROJECT / "build" / (args.sanitize or "default") / families
        for name in programs:
            (build / name).unlink(missing_ok=True)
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

    def finish(status: int, missing: list[str], selected: int) -> int:
        text = verdict(status, missing, selected, bool(args.test_filter), do_tests)
        print("\n" + text)
        return 0 if text == "ALL PASSED" else 1

    status = 0
    selected = 0
    missing: list[str] = []
    do_tests = args.only in (None, "tests")
    do_sim = args.only in (None, "sim")
    # IPv4-only and IPv6-only: the core tests (addresses, refids); the rest doesn't depend on the families.
    for families in ("v4", "v6"):
        if args.families not in ("all", families) or args.only == "sim":
            continue
        build = configure(families, ("core_tests",))
        if (
            build is None
            or run(
                ["cmake", "--build", str(build), "--parallel", "--target", "core_tests"]
            )
            != 0
        ):
            return finish(1, [], selected)
        if not (build / "core_tests").exists():
            missing.append(f"core_tests ({families})")
            continue
        cmd = [str(build / "core_tests")]
        if args.test_filter:
            cmd.append(args.test_filter)
        code, count = run_unit(cmd)
        status |= code
        selected += count
    if args.families not in ("all", "dual"):
        return finish(status, missing, selected)
    checks = ("ubsan_must_fail",) if args.sanitize == "address" else ()
    build = configure("dual", UNIT_PROGRAMS + SIM_PROGRAMS + checks)
    if build is None or run(["cmake", "--build", str(build), "--parallel"]) != 0:
        return finish(1, [], selected)

    wanted = (UNIT_PROGRAMS + SIM_PROGRAMS) if do_tests else SIM_PROGRAMS[:1]
    missing += [name for name in wanted + checks if not (build / name).exists()]
    if checks and checks[0] not in missing:
        status |= ubsan_must_fail(build / checks[0])
    if do_tests:
        # core_tests runs the core with 4 reference clock slots and the loop detection; core_tests_client_only
        # runs the cases outside the guards on the core as a device with the ntp client alone builds it (no
        # reference clocks, no loop detection).
        for name in UNIT_PROGRAMS:
            if name in missing:
                continue
            cmd = [str(build / name)]
            if args.test_filter:
                cmd.append(args.test_filter)
            code, count = run_unit(cmd)
            status |= code
            selected += count
    if do_sim and "ntp_sim" not in missing:
        status |= run([str(build / "ntp_sim"), *shlex.split(args.sim_args)])
    if do_tests and not missing:
        status |= same_output(build / "ntp_sim", build / "ntp_sim_client_only")
    return finish(status, missing, selected)


if __name__ == "__main__":
    sys.exit(main())
