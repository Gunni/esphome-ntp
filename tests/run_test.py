#!/usr/bin/env python3
"""Unit test of the verdict of tests/run.py: ALL PASSED only when every program was built and ran, none failed
and, with a filter, at least one case was selected.

  python3 tests/run_test.py

Needs no build. tests/lint.py runs it.
"""

from __future__ import annotations

import sys

from run import verdict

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


def main() -> int:
    bad = 0
    for what, args, want in CASES:
        got = verdict(*args)
        ok = got == want
        bad += not ok
        print(f"  {what}: {got} {'ok' if ok else 'WRONG, want ' + want}")
    print("PASS" if not bad else f"FAIL: {bad} wrong")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
