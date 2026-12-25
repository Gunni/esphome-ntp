#!/usr/bin/env python3
"""Unit test of the verdict of tests/run.py: ALL PASSED only when every program was built and ran, none failed
and, with a filter, at least one case was selected. Also the comparison of two simulator runs: equal only when
both exit with status 0 and print the same. And whole runs with a stand-in for cmake that hands out scripts as the
programs.

  python3 tests/run_test.py

Needs no build. tests/lint.py runs it.
"""

from __future__ import annotations

import contextlib
import io
import os
from pathlib import Path
import sys
import tempfile

import run
from run import SIM_PROGRAMS, UNIT_PROGRAMS, same_output, verdict

CASES = [
    ("everything ran", (0, [], 40, False), "ALL PASSED"),
    ("a program failed", (1, [], 40, False), "FAILED"),
    (
        "a program was not built",
        (0, ["gps_pps_tests"], 40, False),
        "FAILED: not built: gps_pps_tests",
    ),
    (
        "two programs were not built",
        (0, ["a", "b"], 0, False),
        "FAILED: not built: a, b",
    ),
    ("the filter selects cases", (0, [], 2, True), "ALL PASSED"),
    (
        "the filter selects nothing",
        (0, [], 0, True),
        "FAILED: the filter selects no test case",
    ),
    ("a filter with only the simulator", (0, [], 0, True, False), "ALL PASSED"),
    ("no filter, no case counted", (0, [], 0, False), "ALL PASSED"),
]


# (what, first program, second program, wanted result, text wanted in the report)
# A program is (output, error output, exit status), or a status of "SEGV" for a program that kills itself.
RUNS = [
    ("same output, both succeed", ("a\nb", "", 0), ("a\nb", "", 0), 0, ""),
    ("different output", ("a\nb", "", 0), ("a\nc", "", 0), 1, "differ from line 2"),
    (
        "both fail the same way",
        ("a", "", 3),
        ("a", "", 3),
        1,
        "ntp_a exited with status 3; ntp_b exited with status 3",
    ),
    (
        "only the first fails",
        ("a", "", 2),
        ("a", "", 0),
        1,
        "ntp_a exited with status 2",
    ),
    (
        "only the second fails",
        ("a", "", 0),
        ("a", "", 5),
        1,
        "ntp_b exited with status 5",
    ),
    ("both print nothing", ("", "", 0), ("", "", 0), 1, "differ"),
    (
        "a signal is named",
        ("a", "", "SEGV"),
        ("a", "", 0),
        1,
        "ntp_a killed by signal 11",
    ),
    (
        "the end of the error output is shown",
        ("a", "1\n2\n3\n4\n5\n6 100% it's", 1),
        ("a", "", 0),
        1,
        "  ntp_a: 6 100% it's",
    ),
    (
        "a finding above its stack trace is shown",
        ("a", "x.cpp:1:2: runtime error: overflow\n" + "    #0 frame\n" * 60, 1),
        ("a", "", 0),
        1,
        "  ntp_a: x.cpp:1:2: runtime error: overflow",
    ),
    (
        "the output stands in for an empty error output",
        ("only out", "", 1),
        ("a", "", 0),
        1,
        "  ntp_a: only out",
    ),
]


def program(folder: Path, name: str, out: str, err: str, status: int | str) -> Path:
    """A script that prints the texts (any characters) and exits with the status, or kills itself."""
    (folder / f"{name}.out").write_text(out)
    (folder / f"{name}.err").write_text(err)
    end = "kill -SEGV $$" if status == "SEGV" else f"exit {status}"
    path = folder / name
    path.write_text(
        f"#!/bin/sh\ncat '{folder}/{name}.out'\ncat '{folder}/{name}.err' >&2\n{end}\n"
    )
    path.chmod(0o755)
    return path


# (what, arguments of run.py, status of the build, programs that differ, wanted last line)
# A program that differs is (output, error output, exit status) as above, or None when the build does not make it.
# It differs in every build, or with a name such as v4/core_tests in the build of one address family.
UNIT_OK = ("2 test cases, 0 failed, 0 failed checks", "", 0)
MAINS = [
    ("a whole run", [], 0, {}, "ALL PASSED"),
    ("the build fails", ["--families", "dual"], 1, {}, "FAILED"),
    ("the first unit program fails", [], 0, {"core_tests": ("", "", 1)}, "FAILED"),
    (
        "the IPv4 core tests fail",
        ["--families", "v4"],
        0,
        {"core_tests": ("", "", 1)},
        "FAILED",
    ),
    (
        "the IPv4 core tests are not built",
        ["--families", "v4"],
        0,
        {"core_tests": None},
        "FAILED: not built: core_tests (v4)",
    ),
    ("the IPv4 build fails", ["--families", "v4"], 1, {}, "FAILED"),
    ("only IPv4 fails", [], 0, {"v4/core_tests": ("", "", 1)}, "FAILED"),
    ("only IPv6 fails", [], 0, {"v6/core_tests": ("", "", 1)}, "FAILED"),
    (
        "only the IPv4 core tests are not built",
        [],
        0,
        {"v4/core_tests": None},
        "FAILED: not built: core_tests (v4)",
    ),
    (
        "the simulator without the dual build",
        ["--only", "sim", "--families", "v4"],
        0,
        {},
        "no run",
    ),
    ("a unit program in the middle", [], 0, {"ntp_info_tests": ("", "", 1)}, "FAILED"),
    ("a signal", [], 0, {"gps_pps_tests": ("", "", "SEGV")}, "FAILED"),
    ("no summary line", [], 0, {"gps_pps_tests": ("ok", "", 0)}, "FAILED"),
    (
        "the simulator fails",
        ["--only", "sim"],
        0,
        {"ntp_sim": ("a\n", "", 1)},
        "FAILED",
    ),
    ("the simulators differ", [], 0, {"ntp_sim_client_only": ("b", "", 0)}, "FAILED"),
    (
        "a program is not built, a stale one is there",
        [],
        0,
        {"transport_tests": None},
        "FAILED: not built: transport_tests",
    ),
    (
        "the filter selects nothing",
        ["--test-filter", "x"],
        0,
        dict.fromkeys(UNIT_PROGRAMS, ("0 test cases, 0 failed", "", 0)),
        "FAILED: the filter selects no test case",
    ),
    ("a UBSan finding stops", ["--sanitize", "address"], 0, {}, "ALL PASSED"),
    (
        "a UBSan finding only prints",
        ["--sanitize", "address"],
        0,
        {"ubsan_must_fail": ("", "runtime error: overflow", 0)},
        "FAILED",
    ),
]


def check_mains() -> int:
    """main() with a cmake that copies the scripts of a folder into the build directory."""
    bad = 0
    for what, args, build_status, differ, want in MAINS:
        with tempfile.TemporaryDirectory() as tmp:
            made, tools = Path(tmp) / "made", Path(tmp) / "tools"
            tools.mkdir()
            programs = {
                **dict.fromkeys(UNIT_PROGRAMS, UNIT_OK),
                **dict.fromkeys(SIM_PROGRAMS, ("a\n", "", 0)),
                "ubsan_must_fail": ("", "runtime error: overflow", 1),
            }
            stale = Path(tmp) / "build" / "default" / "dual"
            stale.mkdir(parents=True)
            for family in ("v4", "v6", "dual"):
                (made / family).mkdir(parents=True)
                for name, usual in programs.items():
                    what_it_does = differ.get(
                        f"{family}/{name}", differ.get(name, usual)
                    )
                    if what_it_does is None:
                        program(stale, name, *UNIT_OK)
                    else:
                        program(made / family, name, *what_it_does)
            cmake = tools / "cmake"
            cmake.write_text(
                f"#!/bin/sh\n[ $1 = --build ] || exit 0\nmkdir -p $2\n"
                f"cp -p '{made}'/$(basename $2)/* $2/\nexit {build_status}\n"
            )
            cmake.chmod(0o755)
            report = io.StringIO()
            keep = run.PROJECT, os.environ.copy(), sys.argv
            run.PROJECT = Path(tmp)
            os.environ["PATH"] = f"{tools}:{os.environ['PATH']}"
            sys.argv = ["run.py", *args]
            try:
                with (
                    contextlib.redirect_stdout(report),
                    contextlib.redirect_stderr(io.StringIO()),
                ):
                    code = run.main()
            except SystemExit as stop:  # the arguments are refused
                code = stop.code
            finally:
                run.PROJECT, env, sys.argv = keep
                os.environ.clear()
                os.environ.update(env)
        last = (report.getvalue().splitlines() or ["no run"])[-1]
        ok = last == want and (code == 0) == (want == "ALL PASSED")
        bad += not ok
        print(f"  run.py, {what}: {last} {'ok' if ok else 'WRONG, want ' + want}")
    return bad


def check_runs() -> int:
    bad = 0
    with tempfile.TemporaryDirectory() as tmp:
        for what, first, second, want, text in RUNS:
            report = io.StringIO()
            with contextlib.redirect_stdout(report):
                got = same_output(
                    program(Path(tmp), "ntp_a", *first),
                    program(Path(tmp), "ntp_b", *second),
                )
            ok = got == want and text in report.getvalue()
            bad += not ok
            print(
                f"  {what}: {got} {'ok' if ok else 'WRONG, want ' + str(want) + ' and ' + repr(text)}"
            )
    return bad


def main() -> int:
    bad = check_runs() + check_mains()
    for what, args, want in CASES:
        got = verdict(*args)
        ok = got == want
        bad += not ok
        print(f"  {what}: {got} {'ok' if ok else 'WRONG, want ' + want}")
    print("PASS" if not bad else f"FAIL: {bad} wrong")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
