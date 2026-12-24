#!/usr/bin/env python3
"""Host integration test: the real ntp component (ESPHome host build, BSD transport) against a local chrony.

  python3 tests/host/chrony_test.py                  build, run ~5-6 min, check, print the numbers
  python3 tests/host/chrony_test.py --steady-lines 60

chronyd runs unprivileged on 127.0.0.1:11123 (`chronyd -d -x -U -u $USER`: no clock control, no root) in a
temporary folder; set CHRONYD to its path if it is not on PATH. Without chronyd the test is skipped (exit 0,
"SKIPPED"). ESPHome comes from $ESPHOME, the repo's .venv, or PATH. No traffic leaves the machine.

Each phase waits for what it checks, with the check's limit as its deadline: the first SYNCED, the status lines
of the steady-state window (one every 5 s, from 60 s on), and HOLDOVER after chronyd stops.

Checks:
  - `min_poll: 3` (8 s, under RFC 5905's MINPOLL of 16 s) is a config error;
  - the client's source port is one of ours from 49152-65535 (RFC 9109);
  - SYNCED within 30 s of start;
  - from 60 s on, over --steady-lines status lines (default 24, 2 min), |model - system clock| p95 < 1 ms (the system clock is what chrony serves);
  - chronyd stopped after that window: HOLDOVER within 170 s (8 unanswered polls of 16-18 s), no step, error bound covering the drift
    (plus how far this machine's time daemon moved the system clock off its course meanwhile, see below).

The system clock is the reference here, and this machine's time daemon (chronyd, timesyncd, WSL's) may steer it
while the test runs: a frequency change, a slew (chrony's through the frequency and the tick, timesyncd's through the
kernel PLL's offset), or a step. The model can't know about that, so it is not the model's error. The test samples
system clock - CLOCK_MONOTONIC_RAW (the model's raw clock) every 0.1 s, fits a line to it over the steady-state
window (where the model learned its frequency), and charges the system clock's worst distance from that line after
chronyd stopped to this machine, not to the model.
"""

from __future__ import annotations

import argparse
import math
from pathlib import Path
import re
import signal
import statistics
import subprocess
import sys
import tempfile
import time

from hostlib import (
    Program,
    SystemClockTrace,
    find_chronyd,
    find_esphome,
    program,
    start_chronyd,
)

HERE = Path(__file__).resolve().parent
YAML = HERE / "ntp-host.yaml"
NAME = "ntp-host-test"
LINE = re.compile(
    r"state=(?P<state>\w+) offset=(?P<offset>[-+\d.]+)us error=(?P<error>[\d.]+)us jitter=(?P<jitter>[\d.]+)us "
    r"delay=(?P<delay>[\d.]+)us freq=(?P<freq>[-+\d.]+)ppm poll=(?P<poll>-?\d+) stratum=(?P<stratum>\d+) "
    r"updates=(?P<updates>\d+) model-system=(?P<vs>[-+\w.]+)us"
)
STEP_S = 5.0  # update_interval in ntp-host.yaml: one status line every 5 s
STEADY_FROM = 12  # the status line at 60 s
SYNC_LIMIT_S = 30
LOG_TAIL_CHARS = 3000


def seconds_text(t: float | None) -> str:
    """A time in seconds for the report: whole seconds, or "never" when the event did not happen."""
    return "never" if t is None else f"{t:.0f} s"


def first_synced_at(rows: list[dict]) -> float | None:
    """The time of the first status line in the state synced, or None when there is none."""
    return next((r["t"] for r in rows if r["state"] == "synced"), None)


def log_tail_report(failures: list[str], log: str) -> str | None:
    """The end of the client log to print after a failure, or None when nothing failed."""
    if not failures:
        return None
    return "  end of the client log:\n" + log[-LOG_TAIL_CHARS:]


def sync_failure(first_synced: float | None) -> str | None:
    """The failure line for the first SYNCED, or None when it came in time."""
    if first_synced is not None and first_synced <= SYNC_LIMIT_S:
        return None
    if first_synced is None:
        return f"never synchronised within {SYNC_LIMIT_S} s"
    return f"not SYNCED within {SYNC_LIMIT_S} s (first SYNCED: {seconds_text(first_synced)})"


def pct(values: list[float], p: float) -> float:
    v = sorted(abs(x) for x in values)
    return v[min(len(v) - 1, int(round((len(v) - 1) * p)))] if v else float("nan")


def main() -> int:
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    ap.add_argument(
        "--steady-lines",
        type=int,
        default=24,
        help="status lines in the steady-state window",
    )
    ap.add_argument("--port", type=int, default=11123)
    ap.add_argument("--no-build", action="store_true", help="reuse the last build")
    ap.add_argument("--log", default="", help="copy the client's log to this file")
    ap.add_argument(
        "--clock-trace",
        default="",
        help="write the system clock trace (raw clock s, system - raw us) to this file",
    )
    args = ap.parse_args()

    chronyd = find_chronyd()
    if not chronyd:
        print(
            "SKIPPED: chronyd not found (install chrony, or set CHRONYD=/path/to/chronyd)"
        )
        return 0
    esphome = find_esphome()
    if not esphome:
        print("esphome not found (set ESPHOME)", file=sys.stderr)
        return 2

    # RFC 5905's minimum poll interval is 2^4 = 16 s: a smaller min_poll is a config error.
    r = subprocess.run(
        [esphome, "-s", "min_poll", "3", "config", str(YAML)],
        cwd=HERE,
        capture_output=True,
        text=True,
        check=False,
    )
    if r.returncode == 0 or "MINPOLL" not in r.stdout + r.stderr:
        print("FAILED: min_poll: 3 (8 s) was not refused as under RFC 5905's MINPOLL")
        return 1
    print("  config with min_poll: 3: refused (RFC 5905 MINPOLL)")

    if not args.no_build:
        print(f"+ {esphome} compile {YAML.name}", flush=True)
        r = subprocess.run(
            [esphome, "-s", "ntp_port", str(args.port), "compile", str(YAML)],
            cwd=HERE,
            capture_output=True,
            text=True,
            check=False,
        )
        if r.returncode != 0:
            print(r.stdout[-4000:], r.stderr[-4000:])
            print("FAILED: build")
            return 1

    with tempfile.TemporaryDirectory(prefix="ntp-chrony-") as tmp:
        conf = Path(tmp) / "chrony.conf"
        conf.write_text(
            f"port {args.port}\nbindaddress 127.0.0.1\nallow 127.0.0.1\nlocal stratum 3\ncmdport 0\n"
            f"pidfile {tmp}/chronyd.pid\ndriftfile {tmp}/drift\n",
            encoding="utf-8",
        )
        chrony = start_chronyd(chronyd, conf, Path(tmp) / "chronyd.log", args.port)
        if chrony is None:
            print("FAILED: chronyd did not start")
            return 1
        client = Program(program(NAME), Path(tmp) / "client.log")
        chrony_stopped_line = None
        holdover_at = None
        holdover_line = 0
        trace = SystemClockTrace()
        steady_from = stopped_raw = None
        try:
            steady_end = STEADY_FROM + args.steady_lines
            ready = client.wait(
                "SYNCED", lambda log: "-> synced" in log, 30
            ) is not None and (
                client.wait(
                    f"{STEADY_FROM} status lines",
                    lambda log: len(LINE.findall(log)) >= STEADY_FROM,
                    STEADY_FROM * STEP_S + 30,
                )
                is not None
            )
            steady_from = trace.now()
            ready = ready and (
                client.wait(
                    f"{steady_end} status lines",
                    lambda log: len(LINE.findall(log)) >= steady_end,
                    steady_end * STEP_S + 30,
                )
                is not None
            )
            if ready:
                chrony.stop(signal.SIGTERM)
                chrony_stopped_line = len(LINE.findall(client.log()))
                stopped = time.monotonic()
                stopped_raw = trace.now()
                # HOLDOVER within 170 s, then two more status lines for the error bound in holdover.
                while (
                    time.monotonic() - stopped < 170 + 2 * STEP_S and client.running()
                ):
                    time.sleep(0.2)
                    now = time.monotonic()
                    log = client.log()
                    if holdover_at is None and "-> holdover" in log:
                        holdover_at = now - stopped
                        holdover_line = len(LINE.findall(log))
                    if (
                        holdover_at is not None
                        and len(LINE.findall(log)) >= holdover_line + 2
                    ):
                        break
        finally:
            log = client.stop()
            chrony.stop(signal.SIGTERM)
            trace.stop()
        if args.log:
            Path(args.log).write_text(log, encoding="utf-8")
        if args.clock_trace:
            marks = f"# steady_from {steady_from} chronyd_stopped {stopped_raw}\n"
            Path(args.clock_trace).write_text(
                marks + "".join(f"{t:.3f} {d:.3f}\n" for t, d in trace.samples),
                encoding="utf-8",
            )

    # Each status line comes every 5 s; index them by time since the first one.
    rows = [m.groupdict() for m in LINE.finditer(log)]
    if not rows:
        print(log[-3000:])
        print("FAILED: no status lines")
        return 1
    for i, r in enumerate(rows):
        r["t"] = i * STEP_S
    chrony_stopped = (
        chrony_stopped_line * STEP_S if chrony_stopped_line is not None else None
    )
    first_synced = first_synced_at(rows)
    steady = [
        r
        for r in rows
        if 60 <= r["t"] < (chrony_stopped or 1e9) and r["vs"] not in ("nan", "-nan")
    ]
    vs = [float(r["vs"]) for r in steady]
    offs = [float(r["offset"]) for r in steady]
    jit = [float(r["jitter"]) for r in steady]
    dly = [float(r["delay"]) for r in steady]
    err = [float(r["error"]) for r in steady]
    after = [r for r in rows if chrony_stopped is not None and r["t"] >= chrony_stopped]
    steps = log.count("System clock was stepped by")
    worst_vs_after = max((abs(float(r["vs"])) for r in after), default=float("nan"))
    bound_after = [float(r["error"]) for r in after]
    # How far this machine's time daemon moved the system clock off the course it had while the model learned it.
    host_moved_worst_us, host_resid_us = (
        trace.moved_off_course(steady_from, stopped_raw)
        if steady_from is not None and stopped_raw is not None
        else (float("nan"), float("nan"))
    )

    print(
        f"\nchrony test ({len(rows)} status lines, chronyd stopped at status line {chrony_stopped} s):"
    )
    print(
        f"  first SYNCED at {seconds_text(first_synced)} (limit {SYNC_LIMIT_S} s, status lines every 5 s); "
        f"model steps: {steps} (the first sync)"
    )
    print(f"  steady state ({len(steady)} samples, 60 s .. chronyd stop):")
    print(
        f"    |model - system| p50 {pct(vs, 0.5):.1f} us, p95 {pct(vs, 0.95):.1f} us, max {pct(vs, 1):.1f} us; "
        f"mean {statistics.fmean(vs):+.1f} us"
        if vs
        else "    no samples"
    )
    if vs:
        print(
            f"    last offset |p95| {pct(offs, 0.95):.1f} us; jitter mean {statistics.fmean(jit):.1f} us; "
            f"delay mean {statistics.fmean(dly):.1f} us; error bound mean {statistics.fmean(err):.1f} us; "
            f"freq {steady[-1]['freq']} ppm; "
            f"poll {steady[-1]['poll']}"
        )
    held = f"{holdover_at:.0f} s" if holdover_at is not None else "never"
    print(
        f"  after chronyd stopped: HOLDOVER after {held}; worst |model - system| {worst_vs_after:.1f} us, "
        f"bound at the end {bound_after[-1] if bound_after else float('nan'):.1f} us; "
        f"this machine's time daemon moved the system clock off its course by up to {host_moved_worst_us:.1f} us "
        f"meanwhile (off its line by up to {host_resid_us:.1f} us in the steady state)"
    )

    failures = []
    # RFC 9109: a socket per server, on a source port of our choosing from the dynamic range.
    port = re.search(r"Server slot 0: source port (\d+)", log)
    print(
        f"  source port: {port.group(1) if port else 'not logged'} (ours, 49152-65535)"
    )
    if not port or not 49152 <= int(port.group(1)) <= 65535:
        failures.append(
            "the client's source port is not a random ephemeral port (RFC 9109)"
        )
    failure = sync_failure(first_synced)
    if failure:
        failures.append(failure)
    if not vs or pct(vs, 0.95) >= 1000:
        failures.append(f"model - system p95 {pct(vs, 0.95):.1f} us >= 1000 us")
    if steps != 1:
        failures.append(f"{steps} model steps (expected 1)")
    if holdover_at is None or holdover_at > 170:
        failures.append(f"no HOLDOVER within 170 s of chronyd stopping ({holdover_at})")
    if bound_after and not worst_vs_after <= max(bound_after) + (
        0.0 if math.isnan(host_moved_worst_us) else host_moved_worst_us
    ):
        failures.append("model - system outside the error bound in holdover")
    tail = log_tail_report(failures, log)
    if tail:
        print(tail)
    print("PASS" if not failures else "FAIL: " + "; ".join(failures))
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
