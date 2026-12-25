#!/usr/bin/env python3
"""Unit test of the verdicts of baseline_gate.py: both gates compare means over the seeds, so one seed above the
limit passes when the mean is under it, a mean above the limit fails, and a seed with no number fails. Gate 2
allows a mean of ours up to MARGIN above the mean of chronyd.

  python3 tests/clknetsim/baseline_gate_test.py

Needs no build and no simulation: the numbers of each seed are given. tests/lint.py runs it.
"""

from __future__ import annotations

import contextlib
import io
import json
from pathlib import Path
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))

import baseline_gate as bg  # noqa: E402  (after the path)

SEEDS = (1, 2, 3, 4)


def run(p95: float | None, ours: float | None, chronyd: float) -> dict:
    """The numbers of baseline.py for one seed and one scenario."""
    return {
        "chronyd": "chronyd version",
        "chrony": {},
        "sim": {
            "eth_3": {
                "ours": {"p95": p95, "requests_h": ours},
                "chronyd": {"requests_h": chronyd},
            }
        },
    }


def passes(base: dict, runs: list[dict], sims: dict) -> bool:
    """The verdict of report() on given numbers."""
    with contextlib.redirect_stdout(io.StringIO()):
        return bg.report("base", "tip", base, (runs, sims), set(), SEEDS)


def verdict(p95s: list, ours: list, chronyd: float | list = 176.0) -> bool:
    """report() on one scenario with the given p95 and requests per hour of ours and of chronyd, per seed."""
    each = chronyd if isinstance(chronyd, list) else [chronyd] * len(ours)
    runs = [run(*numbers) for numbers in zip(p95s, ours, each, strict=True)]
    base = {"chrony": {}, "sim": {"eth_3": 100.0}, "ntp_sim": {}}
    return passes(base, runs, {})


def set_verdict(base: dict, sim: dict, model_p95: float = 40.0) -> bool:
    """report() with the scenarios sim on every seed and one ntp_sim scenario, whose base is 40."""
    runs = [{"chronyd": "chronyd version", "chrony": {}, "sim": sim}] * len(SEEDS)
    numbers = {"chrony": {}, "sim": base, "ntp_sim": {"eth_1": 40.0}}
    return passes(numbers, runs, {"eth_1": {"p95": model_p95}})


def main() -> int:
    over = 176.0 * (1 + bg.MARGIN)
    cases = [
        (
            "every seed under both limits",
            [100, 100, 100, 100],
            [175, 175, 175, 175],
            True,
        ),
        ("a mean equal to chronyd", [100] * 4, [176] * 4, True),
        (
            "a mean just above chronyd, inside the margin",
            [100] * 4,
            [177, 176, 177, 178],
            True,
        ),
        (
            "one seed far above, mean inside the margin",
            [100] * 4,
            [175, 175, 175, 190],
            True,
        ),
        ("a mean at the margin", [100] * 4, [over] * 4, True),
        ("a mean just over the margin", [100] * 4, [over + 0.1] * 4, False),
        ("every seed over the margin", [100] * 4, [185] * 4, False),
        ("one seed over 1.5x, mean under", [100, 100, 100, 190], [175] * 4, True),
        ("mean over 1.5x", [140, 150, 160, 170], [175] * 4, False),
        ("a seed without a p95", [100, 100, None, 100], [175] * 4, False),
        ("a seed without requests per hour", [100] * 4, [175, 175, None, 175], False),
    ]
    bad = 0
    for what, p95s, ours, want in cases:
        got = verdict(p95s, ours)
        bad += got != want
        shown, check = "PASS" if got else "FAIL", "ok" if got == want else "WRONG"
        print(f"  {what}: {shown} {check}")
    one = run(100, 175, 176.0)["sim"]["eth_3"]
    slow = run(160, 175, 176.0)["sim"]["eth_3"]
    no_ours = {"chronyd": one["chronyd"]}
    nothing = {"chrony": {}, "sim": {}, "ntp_sim": {}}
    model = {"eth_1": 40.0}
    both = {"eth_1": 100.0, "eth_3": 100.0}
    set_cases = [
        ("the same scenarios", set_verdict({"eth_3": 100.0}, {"eth_3": one}), True),
        ("a scenario only in the base", set_verdict(both, {"eth_3": one}), False),
        (
            "a scenario only at the tip",
            set_verdict({"eth_3": 100.0}, {"eth_1": one, "eth_3": one}),
            False,
        ),
        (
            "no numbers of ours",
            set_verdict({"eth_3": 100.0}, {"eth_3": no_ours}),
            False,
        ),
        (
            "a scenario that is not ported",
            set_verdict(
                {"eth_3": 100.0},
                {"eth_3": one, "eth_1": {**no_ours, "not_ported": "x"}},
            ),
            True,
        ),
        (
            "ntp_sim over 1.5x",
            set_verdict({"eth_3": 100.0}, {"eth_3": one}, 61.0),
            False,
        ),
        (
            "a scenario of chrony over 1.5x",
            passes(
                {**nothing, "chrony": {"defaults": 100.0}},
                [{**nothing, "chrony": {"defaults": slow}}] * len(SEEDS),
                {},
            ),
            False,
        ),
        (
            "ntp_sim scenario only in the base",
            passes({**nothing, "ntp_sim": model}, [nothing] * len(SEEDS), {}),
            False,
        ),
        (
            "ntp_sim scenario only at the tip",
            passes(nothing, [nothing] * len(SEEDS), {"eth_1": {"p95": 40.0}}),
            False,
        ),
        (
            "the mean of chronyd counts, not one seed",
            verdict([100] * 4, [184] * 4, [160, 180, 180, 184]),
            True,
        ),
    ]
    for what, got, want in set_cases:
        bad += got != want
        shown, check = "PASS" if got else "FAIL", "ok" if got == want else "WRONG"
        print(f"  {what}: {shown} {check}")
    # a base measured on several seeds is saved as the mean of the p95 per scenario
    seeds = [run(p, 175, 176.0) for p in (100, 110, 120, 130)]
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "base.json"
        bg.save(path, "abc", (seeds, {"s": {"p95": 5.0}}))
        saved = json.loads(path.read_text(encoding="utf-8"))
    want = {
        "commit": "abc",
        "chrony": {},
        "sim": {"eth_3": 115.0},
        "ntp_sim": {"s": 5.0},
    }
    bad += saved != want
    check = "ok" if saved == want else "WRONG"
    print(f"  base saved as the mean over the seeds: {check}")
    print("PASSED" if not bad else "FAILED")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
