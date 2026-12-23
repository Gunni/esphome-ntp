#!/usr/bin/env python3
"""Unit test of the verdict of tests/run.py: ALL PASSED only when every program was built and ran, none failed
and, with a filter, at least one case was selected. Also the comparison of two simulator runs: equal only when
both exit with status 0 and print the same.

  python3 tests/run_test.py

Needs no build. tests/lint.py runs it.
"""

from __future__ import annotations

import contextlib
import io
from pathlib import Path
import sys
import tempfile

from run import same_output, verdict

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
    bad = check_runs()
    for what, args, want in CASES:
        got = verdict(*args)
        ok = got == want
        bad += not ok
        print(f"  {what}: {got} {'ok' if ok else 'WRONG, want ' + want}")
    print("PASS" if not bad else f"FAIL: {bad} wrong")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
