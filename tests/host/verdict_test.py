#!/usr/bin/env python3
"""Unit test of the host tests' verdict (hostlib.verdict, hostlib.course_deviation): a real offset error must FAIL
when the host clock only drifted at a steady frequency or wobbled a little, the same failures after a step as big
as the error must say HOST CLOCK MOVED, and no failures is PASS.

  python3 tests/host/verdict_test.py

Needs no build and no steady clock: the samples, the failures and the error are given. tests/lint.py runs it.
"""

from __future__ import annotations

import sys

from chrony_test import first_synced_at, log_tail_report, seconds_text, sync_failure
from hostlib import EXIT_CODE, FAIL, MOVED, PASS, course_deviation, verdict
from server_test import RELAY_LIMIT, judge_offset

OFFSET = ["raw offset 500.00 ms"]
ERROR_US = 500000.0


def trace(ppm: float, step_us: float = 0.0, wobble_us: float = 0.0) -> float:
    """course_deviation of 80 s of samples every 0.1 s: a frequency difference of ppm, a step of step_us half
    way, and a +-wobble_us alternation."""
    samples = []
    for i in range(800):
        t = i * 0.1
        d = (
            t * ppm
            + (step_us if t >= 40 else 0.0)
            + (wobble_us if i % 2 else -wobble_us)
        )
        samples.append((t, d))
    return course_deviation(samples)


def offset_failures(
    samples: list[tuple[float, float]],
    lost: int = 0,
    limit: float | None = None,
    kod: bool = False,
) -> int:
    """The number of failures judge_offset reports for (offset, round trip) samples in ms."""
    reply = bytes([0x24, 0 if kod else 3]) + bytes(10) + (b"RATE" if kod else b"LOCL")
    failures: list[str] = []
    given = [(reply, offset / 1e3, delay / 1e3) for offset, delay in samples]
    judge_offset("raw", given, lost, failures, limit)
    return len(failures)


def main() -> int:
    steady_ppm = trace(23.7)  # chronyd's +23.7 ppm: about 1.9 ms over the run, no jump
    wobble = trace(23.7, wobble_us=300.0)
    step = trace(23.7, step_us=209700.0)
    print(
        f"  deviation: steady 23.7 ppm {steady_ppm:.1f} us, +-300 us wobble {wobble:.1f} us, 209.7 ms step {step:.0f} us"
    )
    cases = [
        ("steady frequency offset alone", steady_ppm, 0.0, [], PASS),
        ("steady frequency offset, 500 ms error", steady_ppm, ERROR_US, OFFSET, FAIL),
        ("500 ms error, 0.6 ms wobble", wobble, ERROR_US, OFFSET, FAIL),
        ("500 ms error, step of 209.7 ms (under half)", step, ERROR_US, OFFSET, FAIL),
        ("step of 209.7 ms, 400 ms error (over half)", step, 400000.0, OFFSET, MOVED),
        ("step of 209.7 ms, error of 156 ms", step, 156000.0, OFFSET, MOVED),
        ("step, no failures", step, 0.0, [], PASS),
        ("step, failure that is no offset", step, 0.0, ["no reply"], FAIL),
        ("steady, no failures", steady_ppm, 0.0, [], PASS),
    ]
    bad = 0
    for what, moved, error, failures, want in cases:
        got = verdict(failures, moved, error)
        ok = got == want and EXIT_CODE[got] == EXIT_CODE[want]
        bad += not ok
        print(f"  {what}: {got} (exit {EXIT_CODE[got]}) {'ok' if ok else 'WRONG'}")
    sync_cases = [
        ("first SYNCED at 25 s", sync_failure(25.0), None),
        ("first SYNCED at 30 s", sync_failure(30.0), None),
        (
            "first SYNCED at 35 s",
            sync_failure(35.0),
            "not SYNCED within 30 s (first SYNCED: 35 s)",
        ),
        (
            "never SYNCED",
            sync_failure(None),
            "never synchronised within 30 s",
        ),
        ("never SYNCED, as text", seconds_text(None), "never"),
        ("time as text", seconds_text(12.0), "12 s"),
        (
            "log without a synced line",
            first_synced_at([{"t": 0.0, "state": "unsynced"}]),
            None,
        ),
        (
            "log with a synced line",
            first_synced_at(
                [{"t": 0.0, "state": "unsynced"}, {"t": 5.0, "state": "synced"}]
            ),
            5.0,
        ),
        ("no log lines", first_synced_at([]), None),
        ("log tail, no failure", log_tail_report([], "abc"), None),
        (
            "log tail, failure",
            log_tail_report(["x"], "abc"),
            "  end of the client log:\nabc",
        ),
        (
            "log tail is cut, length of the text",
            len(log_tail_report(["x"], "a" * 5000) or ""),
            len("  end of the client log:\n") + 3000,
        ),
        (
            "log without a synced line, the whole failure path",
            sync_failure(first_synced_at([{"t": 0.0, "state": "unsynced"}])),
            "never synchronised within 30 s",
        ),
    ]
    for what, got, want in sync_cases:
        bad += got != want
        print(f"  {what}: {got!r} {'ok' if got == want else 'WRONG'}")
    offset_cases = [
        ("offset of half the round trip", offset_failures([(0.40, 0.8)]), 0),
        ("offset above half the round trip", offset_failures([(0.42, 0.8)]), 1),
        ("negative offset above half", offset_failures([(-0.42, 0.8)]), 1),
        ("only the shortest round trip counts", offset_failures([(5, 8), (0, 0.8)]), 0),
        ("round trip over 9 ms", offset_failures([(0, 9.5)]), 1),
        ("a request without a reply", offset_failures([(0, 2)], lost=1), 1),
        ("no reply at all", offset_failures([], lost=1), 1),
        ("a KoD reply", offset_failures([(0, 0.8)], kod=True), 1),
        ("relay under its limit", offset_failures([(4.9, 0.8)], limit=RELAY_LIMIT), 0),
        ("relay over its limit", offset_failures([(5.1, 0.8)], limit=RELAY_LIMIT), 1),
    ]
    for what, got, want in offset_cases:
        bad += got != want
        print(f"  {what}: {got} failure(s) {'ok' if got == want else 'WRONG'}")
    bad += not (steady_ppm < 100 and wobble < 1000 < step)
    print("PASS" if not bad else f"FAIL: {bad} wrong")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
