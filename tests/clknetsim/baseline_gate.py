#!/usr/bin/env python3
"""Release gates 1 and 2: the accuracy of a tree compared with a base commit, and its traffic compared with
chronyd, in the same simulated networks.

  python3 tests/clknetsim/baseline.py --build-only      fetch and build: the only step that needs the network
  python3 tests/clknetsim/baseline_gate.py --base-file tests/clknetsim/gate_base.json --tip . --no-build
  python3 tests/clknetsim/baseline_gate.py --base <commit> --tip HEAD --chronyd <chrony-4.8>/chronyd
  python3 tests/clknetsim/baseline_gate.py --base <commit> --chronyd ... --only defaults,eth_1 -j 8
  python3 tests/clknetsim/baseline_gate.py --base <tree> --tip . --chronyd ...   trees on disk, as they are

  gate 1  p95 of |error| at the tip <= 1.5x that at the base, per scenario (ours against ours): chrony's
          scenarios and the simulator's ports under clknetsim (baseline.py), and ntp_sim's scenarios
          (tests/run.py --only sim, which measures the model, not the system clock).
  gate 2  NTP requests per hour at the tip <= those of chronyd plus MARGIN in the same scenario (chronyd with
          the defaults of our client; the test configuration of chrony, chronyd-test, is shown for reference).

The clknetsim scenarios run once per seed (CLKNETSIM_RANDOM_SEED, which seeds the random numbers of clknetsim
and the random bytes every node reads), one seed after the other, each with all of -j. The seeds are SEEDS.
The p95 of one scenario and the requests per hour of one client change from seed to seed, in some scenarios by
more than the limit of gate 1. Gate 1 therefore compares the mean over the seeds of the tip with the base, and
gate 2 compares the mean of ours with the mean of chronyd plus MARGIN (5 percent of that mean, so 0.3 to 17.0
requests per hour). The tables also show the lowest and highest value of one seed, and for gate 2 the standard
deviation of ours.

--base-file is a file of base numbers (tests/clknetsim/gate_base.json): the mean over the seeds of the p95 of
|error| per scenario, measured with SEEDS, and the commit they were measured at. --base measures a base instead,
with the same seeds as the tip, and keeps its numbers as <label>.json in the work folder, in the same format.

--base and --tip each name a commit of this repo (exported with `git archive` into the work folder) or a
folder holding a tree. Both trees run this checkout's tests/clknetsim/baseline.py, so the two are measured
with the same code; the rest (run.py, the scenarios, the host builds) comes from each tree. baseline.py's seeds
are fixed, so both trees and chronyd see the same networks and clocks. A rerun gives the same numbers for the same
chronyd, clknetsim and ESPHome, if the tree pins the build time (SIM_BUILD_TIME in run.py).

Needs what baseline.py needs, in each tree: Linux, ESPHome ($ESPHOME or --esphome) for the host builds of ours,
CMake and a C++17 compiler (ntp_sim), and network access the first time (run.py fetches clknetsim). chronyd is
--chronyd, else $CHRONYD, else the one on PATH; the gates were measured with chronyd built from the 4.8 tarball.
--no-build reuses the host builds that baseline.py --build-only made, so the run needs no network.

Prints both gates as Markdown tables and exits 1 if a scenario fails. The logs and each tree's numbers
(baseline.py's --json) are kept in the work folder (default build/gates/). A scenario that has a number on only
one side of a comparison fails too. Only a scenario whose host build baseline.py does not port is left out.
"""

from __future__ import annotations

import argparse
import io
import json
import math
import os
from pathlib import Path
import re
import shutil
import statistics
import subprocess
import sys
import tarfile
import time

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
LIMIT = 1.5  # gate 1: the tip's p95 may be at most this times the base's
# CLKNETSIM_RANDOM_SEED of each run. The first is the default of baseline.py. gate_base.json is measured with all of
# SEEDS.
SEEDS = (101, 1, 2, 3)
MARGIN = 0.05  # gate 2: ours may be this much above chronyd, as a fraction of the mean of chronyd
SETS = {"chrony": "clknetsim, chrony's", "sim": "clknetsim, simulator's port"}


def tree_of(spec: str, work: Path) -> tuple[str, str | None, Path]:
    """The label, the commit (None for a folder) and the tree for --base / --tip: a folder as it is, or a commit
    exported into the work folder."""
    if Path(spec).is_dir():
        path = Path(spec).resolve()
        return path.name, None, path
    sha = subprocess.run(
        ["git", "-C", str(ROOT), "rev-parse", "--verify", f"{spec}^{{commit}}"],
        capture_output=True, text=True, check=True,
    ).stdout.strip()  # fmt: skip
    label = sha[:7]
    path = work / label
    if not (path / "tests" / "run.py").is_file():
        shutil.rmtree(path, ignore_errors=True)
        path.mkdir(parents=True)
        tar = subprocess.run(
            ["git", "-C", str(ROOT), "archive", "--format=tar", sha],
            capture_output=True, check=True,
        ).stdout  # fmt: skip
        with tarfile.open(fileobj=io.BytesIO(tar)) as t:
            t.extractall(path, filter="data")
    return label, sha, path


def run_logged(cmd: list[str], cwd: Path, env: dict[str, str], log: Path) -> int:
    print(f"+ (cd {cwd} && {' '.join(cmd)}) > {log}", flush=True)
    with log.open("w", encoding="utf-8") as out:
        return subprocess.run(
            cmd, cwd=cwd, env=env, stdout=out, stderr=subprocess.STDOUT, check=False
        ).returncode


def ntp_sim(log: Path) -> dict[str, dict[str, float]]:
    """ntp_sim's steady-state |error| per scenario, from tests/run.py's output (the first build that prints it)."""
    out: dict[str, dict[str, float]] = {}
    name = None
    for line in log.read_text(encoding="utf-8", errors="replace").splitlines():
        if m := re.match(r"== (\S+):", line):
            name = m.group(1)
        m = re.search(r"p50 ([\d.]+) us, p95 ([\d.]+) us", line)
        if m and name and name not in out:
            out[name] = {"p50": float(m.group(1)), "p95": float(m.group(2))}
    return out


def measure(
    label: str,
    tree: Path,
    args: argparse.Namespace,
    env: dict[str, str],
    seeds: tuple[int, ...],
    chronyd: bool,
) -> tuple[list[dict], dict] | None:
    """Runs ntp_sim, builds once, and then runs baseline.py once per seed in one tree; returns the numbers of
    baseline.py per seed and those of ntp_sim."""
    rc = run_logged(
        [sys.executable, "tests/run.py", "--only", "sim"],
        tree, env, args.work / f"{label}-sim.log",
    )  # fmt: skip
    if rc != 0:
        print(f"FAILED: tests/run.py --only sim in {tree} (exit {rc})")
        return None
    ours = HERE / "baseline.py"
    script = tree / "tests" / "clknetsim" / "baseline.py"
    copied = not (script.is_file() and script.read_bytes() == ours.read_bytes())
    if copied:  # this checkout's baseline.py, beside the tree's run.py
        script = script.with_name("baseline_gate_run.py")
        shutil.copyfile(ours, script)
    cmd = [sys.executable, str(script.relative_to(tree))]
    cmd += ["--only", args.only] if args.only else []
    cmd += [] if chronyd else ["--no-chronyd"]
    runs: list[dict] = []
    try:
        if not args.no_build:  # once, before the seeds: they all use the same builds
            rc = run_logged(
                [*cmd, "--build-only"], tree, env, args.work / f"{label}-build.log"
            )
            if rc != 0:
                print(f"FAILED: baseline.py --build-only in {tree} (exit {rc})")
                return None
        for seed in seeds:
            numbers = args.work / f"{label}-baseline-s{seed}.json"
            numbers.unlink(missing_ok=True)
            t0 = time.monotonic()
            rc = run_logged(
                [*cmd, "--no-build", "-j", str(args.jobs), "--seed", str(seed), "--json", str(numbers)],
                tree, env, args.work / f"{label}-baseline-s{seed}.log",
            )  # fmt: skip
            print(f"seed {seed}: {time.monotonic() - t0:.0f} s", flush=True)
            if rc != 0 or not numbers.is_file():
                print(f"FAILED: baseline.py --seed {seed} in {tree} (exit {rc})")
                return None
            runs.append(json.loads(numbers.read_text(encoding="utf-8")))
    finally:
        if copied:
            script.unlink(missing_ok=True)
    return runs, ntp_sim(args.work / f"{label}-sim.log")


def fmt(v: float | None, digits: int = 1) -> str:
    if v is None:
        return "-"
    if not math.isfinite(v):
        return "inf"
    return f"{v:.{digits}f}"


def p95s(baseline: dict, sims: dict) -> dict[str, dict[str, float]]:
    """The p95 of |error| per scenario and set: ours under clknetsim (the two sets of baseline.py) and ntp_sim."""
    out: dict[str, dict[str, float]] = {"chrony": {}, "sim": {}, "ntp_sim": {}}
    for kind in ("chrony", "sim"):
        for name, res in baseline[kind].items():
            if (ours := res.get("ours")) and ours.get("p95") is not None:
                out[kind][name] = round(ours["p95"], 3)
    out["ntp_sim"] = {name: round(res["p95"], 3) for name, res in sims.items()}
    return out


def save(path: Path, commit: str | None, measured: tuple[list[dict], dict]) -> dict:
    """Writes the mean over the seeds of the p95 numbers of a base in the format of --base-file, with the commit
    they were measured at. A scenario without a number on every seed is left out, so the gate fails on it."""
    per_seed = [p95s(run, measured[1]) for run in measured[0]]
    means: dict[str, dict[str, float]] = {
        "chrony": {},
        "sim": {},
        "ntp_sim": per_seed[0]["ntp_sim"],
    }
    for kind in ("chrony", "sim"):
        for name in per_seed[0][kind]:
            if (m := mean([p[kind].get(name) for p in per_seed])) is not None:
                means[kind][name] = round(m, 3)
    numbers = ({"commit": commit} if commit else {}) | means
    path.write_text(json.dumps(numbers, indent=1) + "\n", encoding="utf-8")
    return numbers


def mean(values: list[float | None]) -> float | None:
    """The mean, or None when a seed has no number."""
    if not values or any(v is None for v in values):
        return None
    return sum(values) / len(values)  # type: ignore[arg-type]


def spread(values: list[float | None], digits: int) -> str:
    """The lowest and highest of the values, as a table cell."""
    if not values or any(v is None for v in values):
        return "-"
    return f"{fmt(min(values), digits)} to {fmt(max(values), digits)}"  # type: ignore[type-var]


def deviation(values: list[float | None]) -> str:
    """The standard deviation of one seed, as a table cell."""
    if len(values) < 2 or any(v is None for v in values):
        return "-"
    return fmt(statistics.stdev(values), 2)  # type: ignore[type-var]


def report(
    base_label: str,
    tip_label: str,
    base: dict,
    tip: tuple[list[dict], dict],
    names: set[str],
    seeds: tuple[int, ...],
) -> bool:
    """Prints both gates as Markdown tables; True when every scenario passes."""
    runs, sims = tip
    p95_runs = [p95s(run, sims) for run in runs]
    g1 = [
        (
            f"| scenario | set | {base_label} p95 µs | {tip_label} mean p95 µs | limit ({LIMIT:g}x) µs "
            "| mean ratio | ratio, lowest to highest | result |"
        ),
        "|" + " --- |" * 8,
    ]
    g2 = [
        (
            "| scenario | set | ours req/h mean | ours, lowest to highest | ours, sd of one seed "
            f"| chronyd req/h mean | limit ({MARGIN:.0%} above) | chronyd-test req/h mean | result |"
        ),
        "|" + " --- |" * 9,
    ]
    failed = []

    def wanted(name: str) -> bool:
        return not names or name in names

    def gate1(name: str, kind: str, b: float | None, ts: list[float | None]) -> None:
        t = mean(ts)
        cells = f"| {name} | {kind} | {fmt(b)} | {fmt(t)} |"
        if b is None or t is None:
            failed.append(
                f"gate 1: {name} ({kind}): no number "
                + ("in the base" if b is None else "at the tip")
            )
            g1.append(f"{cells} - | - | - | FAIL |")
            return
        ratios = [x / b if b > 0 else math.inf for x in ts if x is not None]
        ratio = t / b if b > 0 else math.inf
        ok = t <= LIMIT * b
        if not ok:
            failed.append(f"gate 1: {name} ({kind})")
        result = "PASS" if ok else "FAIL"
        g1.append(
            f"{cells} {fmt(LIMIT * b)} | {fmt(ratio, 2)} | {spread(ratios, 2)} | {result} |"
        )

    def gate2(name: str, kind: str, rs: list[dict]) -> None:
        def req(who: str) -> list[float | None]:
            return [(r.get(who) or {}).get("requests_h") for r in rs]

        ours, chronyd, test = (
            mean(req("ours")),
            mean(req("chronyd")),
            mean(req("chronyd-test")),
        )
        limit = fmt(None if chronyd is None else chronyd * (1 + MARGIN))
        each = req("ours")
        cells = (
            f"| {name} | {kind} | {fmt(ours)} | {spread(each, 1)} | {deviation(each)} "
            f"| {fmt(chronyd)} | {limit} | {fmt(test)} |"
        )
        if ours is None or chronyd is None:
            failed.append(
                f"gate 2: {name} ({kind}): no number for "
                + ("ours" if ours is None else "chronyd")
            )
            g2.append(cells + " FAIL |")
            return
        ok = ours <= chronyd * (1 + MARGIN)
        if not ok:
            failed.append(f"gate 2: {name} ({kind})")
        g2.append(cells + (" PASS |" if ok else " FAIL |"))

    for kind, label in SETS.items():
        left_out = {
            n
            for n, res in runs[0][kind].items()
            if "ours" not in res and res.get("not_ported")
        }
        scenarios = set(base[kind]) | set(runs[0][kind])
        for name in sorted(scenarios):
            if wanted(name) and name not in left_out:
                gate1(
                    name,
                    label,
                    base[kind].get(name),
                    [p[kind].get(name) for p in p95_runs],
                )
        for name in runs[0][kind]:
            if wanted(name) and name not in left_out:
                gate2(name, label, [run[kind].get(name, {}) for run in runs])
    for name in sorted(set(base["ntp_sim"]) | set(p95_runs[0]["ntp_sim"])):
        if wanted(name):
            gate1(
                name,
                "ntp_sim (model)",
                base["ntp_sim"].get(name),
                [p95_runs[0]["ntp_sim"].get(name)],
            )
    version = runs[0].get("chronyd", "-")
    listed = ", ".join(str(s) for s in seeds)
    print(f"\nchronyd: {version}")
    print(f"seeds: {listed}\n")
    print("Gate 1: performance\n")
    print("\n".join(g1))
    print("\nGate 2: packets\n")
    print("\n".join(g2))
    print()
    for kind in SETS:
        for name, res in runs[0][kind].items():
            if "ours" not in res and res.get("not_ported"):
                print(f"{name}: left out, {res['not_ported']}")
    for f in failed:
        print(f"FAIL {f}")
    print("FAILED" if failed else "PASSED")
    return not failed


def main() -> int:
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    group = ap.add_mutually_exclusive_group(required=True)
    group.add_argument(
        "--base", help="measure the base: a commit of this repo, or a folder"
    )
    group.add_argument(
        "--base-file",
        type=Path,
        help="the base numbers, as tests/clknetsim/gate_base.json",
    )
    ap.add_argument(
        "--tip",
        default="HEAD",
        help="the tree measured: a commit or a folder (default: HEAD)",
    )
    ap.add_argument(
        "--no-build",
        action="store_true",
        help="reuse the host builds that baseline.py --build-only made",
    )
    ap.add_argument("--chronyd", help="chronyd 4.8 (default: $CHRONYD, else PATH)")
    ap.add_argument(
        "--esphome",
        help="ESPHome for the host builds (default: $ESPHOME, else what run.py finds)",
    )
    ap.add_argument(
        "--only", default="", help="comma-separated scenario names (baseline.py --list)"
    )
    ap.add_argument("-j", "--jobs", type=int, default=max(1, (os.cpu_count() or 2) // 2),
                    help="simulations side by side in each tree (default: half the CPUs)")  # fmt: skip
    ap.add_argument("--work", type=Path, default=ROOT / "build" / "gates",
                    help="the exported trees, logs and numbers (default: build/gates)")  # fmt: skip
    args = ap.parse_args()

    if not sys.platform.startswith("linux"):
        print("clknetsim is Linux only", file=sys.stderr)
        return 2
    chronyd = args.chronyd or os.environ.get("CHRONYD") or shutil.which("chronyd")
    if not chronyd or not os.access(chronyd, os.X_OK):
        print(
            "chronyd not found (--chronyd or CHRONYD=/path/to/chronyd 4.8)",
            file=sys.stderr,
        )
        return 2
    env = dict(os.environ, CHRONYD=str(Path(chronyd).resolve()))
    if args.esphome:
        env["ESPHOME"] = str(Path(args.esphome).resolve())
    args.work = args.work.resolve()
    args.work.mkdir(parents=True, exist_ok=True)

    tip_label, _, tip_tree = tree_of(args.tip, args.work)
    tip = measure(tip_label, tip_tree, args, env, SEEDS, chronyd=True)
    if tip is None:
        return 1
    if args.base_file:
        base = json.loads(args.base_file.read_text(encoding="utf-8"))
        commit = base.get("commit")
        base_label = commit[:7] if commit else args.base_file.stem
    else:
        base_label, base_commit, base_tree = tree_of(args.base, args.work)
        measured = measure(base_label, base_tree, args, env, SEEDS, chronyd=False)
        if measured is None:
            return 1
        base = save(args.work / f"{base_label}.json", base_commit, measured)
    names = {n for n in args.only.split(",") if n}
    return 0 if report(base_label, tip_label, base, tip, names, SEEDS) else 1


if __name__ == "__main__":
    sys.exit(main())
