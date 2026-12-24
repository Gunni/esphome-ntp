#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026  Gunnar Guðvarðarson
# Copyright (C) 2010-2014  Miroslav Lichvar <mlichvar@redhat.com>
#
# This file builds on tests/clknetsim/run.py, which is derived from chrony's test/simulation/test.common
# (chrony 4.8, Copyright (C) 2013-2014 Miroslav Lichvar) and clknetsim's clknetsim.bash (Copyright (C) 2010,
# 2011 Miroslav Lichvar), both GPL-2.0-or-later. This file is therefore GPL-2.0-or-later, unlike the rest of esphome-ntp (see LICENSE).
#
# This program is free software; you can redistribute it and/or modify it under the terms of the GNU
# General Public License as published by the Free Software Foundation; either version 2 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even
# the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public
# License for more details.
"""chronyd 4.8 as the client, in the scenarios our client runs: the yardstick to compare ours with.

  python3 esphome-ntp/tests/clknetsim/baseline.py                 everything (~10 min after the builds)
  python3 esphome-ntp/tests/clknetsim/baseline.py --list          the scenarios
  python3 esphome-ntp/tests/clknetsim/baseline.py --only eth_1,defaults
  python3 esphome-ntp/tests/clknetsim/baseline.py --no-ours       chronyd only (no ESPHome builds)
  python3 esphome-ntp/tests/clknetsim/baseline.py --json out.json the numbers, for comparing two commits
  python3 esphome-ntp/tests/clknetsim/baseline.py -j 4            4 simulations at a time (default: half the CPUs)
  python3 esphome-ntp/tests/clknetsim/baseline.py --seed 7        CLKNETSIM_RANDOM_SEED 7 (default: SEED in run.py)
  python3 esphome-ntp/tests/clknetsim/baseline.py --build-only    fetch and build only; --no-build then needs no network

Two sets of scenarios, each run with the same network, clocks and seed for every client:

- chrony's: the client scenarios of run.py (ported from chrony 4.8's test/simulation). The client node runs
  chronyd as `chronyd` (with our client's defaults: `iburst`, `makestep 1 3`; chrony's poll defaults are
  ours), as `chronyd-test` (chrony's test configuration: no iburst, no makestep) and our host build. The
  numbers are clknetsim's after max_sync_time: sync time, maximum and RMS time error.
- the simulator's (tests/sim/sim_main.cpp), ported to clknetsim. ntp_sim links our core directly and can't host
  a chronyd, so each scenario is rebuilt here from the same models: the oscillator (+20 ppm, a 0.5 ppm
  sine over 4 h, a random walk of 0.0005 ppm per sqrt(s)), the Ethernet and Wi-Fi paths (sim.cpp's delay
  distributions, loss, spikes, asymmetry and stamp noise, drawn here into files clknetsim reads), the servers'
  biases, the boot 3 days off, the link stalls, servers going away; and the simulator's client settings
  (polls 16 s to 64 s, makestep 1 s / 3, max_step where it sets one). The numbers are the simulator's: |error|
  p50 / p95 / max over its steady-state window, and in holdover the drift one hour after the servers went.
  What can't be ported is said per scenario (KoD: chronyd servers don't send one on cue; a driftfile for our
  host build).

The error measured is the node's system clock against true time (clknetsim's log.offset), for chronyd and for
ours alike; ntp_sim measures our model instead. Every run also counts the client's traffic (`requests_h`: the NTP
requests it sent, lost ones included, per hour of the whole run, from clknetsim's packet log), and chrony's
scenarios also get the p50 / p95 of |error| after max_sync_time. baseline_gate.py compares two commits with these.

Needs what run.py needs (it reuses run.py's clknetsim, shim and builds), and chronyd 4.8 ($CHRONYD or PATH).
"""

from __future__ import annotations

import argparse
import concurrent.futures
import contextlib
from dataclasses import dataclass, field
import json
import math
import os
from pathlib import Path
import random
import shutil
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import run as clk  # noqa: E402  pylint: disable=wrong-import-position

WORK = clk.WORK / "baseline"


# --- the simulator's models (tests/sim/sim.cpp) -------------------------------------------------------------


@dataclass
class Path_:
    """sim.cpp's PathConfig (µs)."""

    base_us: float = 100.0
    jitter_sd_us: float = 15.0
    lognormal_median_us: float = 0.0
    lognormal_sigma: float = 0.8
    spike_prob: float = 0.0
    spike_min_us: float = 10000.0
    spike_max_us: float = 100000.0
    forward_extra_us: float = 0.0
    cap_us: float = 100000.0
    loss: float = 0.0
    stamp_noise_mean_us: float = 10.0


ETHERNET = Path_(loss=0.001)
WIFI = Path_(
    base_us=1000.0,
    jitter_sd_us=100.0,
    lognormal_median_us=1500.0,
    spike_prob=0.10,
    forward_extra_us=500.0,
    loss=0.02,
    stamp_noise_mean_us=30.0,
)


def path_delay_us(p: Path_, rng: random.Random, forward: bool) -> float:
    """sim.cpp's path_delay() plus the stamp noise the simulator adds to each direction."""
    d = p.base_us + p.jitter_sd_us * rng.gauss(0.0, 1.0)
    if p.lognormal_median_us > 0.0:
        d += p.lognormal_median_us * math.exp(p.lognormal_sigma * rng.gauss(0.0, 1.0))
    if rng.random() < p.spike_prob:
        d += rng.uniform(p.spike_min_us, p.spike_max_us)
    if forward:
        d += p.forward_extra_us
    d = min(d, p.cap_us)
    d = max(d, p.base_us * 0.5)
    return d + rng.expovariate(1.0 / p.stamp_noise_mean_us)


@dataclass
class SimServer:
    name: str
    bias_us: float = 0.0
    path: Path_ = field(default_factory=lambda: ETHERNET)
    stratum: int = 2
    down_from_s: float = -1.0  # stops answering for good (0: never answers)
    prefer: bool = False


@dataclass
class SimScenario:
    """One of sim_main.cpp's scenarios, as clknetsim runs it."""

    name: str
    what: str
    servers: list[SimServer]
    freq_ppm: float = 20.0
    duration_s: float = 6 * 3600.0
    initial_error_s: float = -3 * 86400.0
    settle_s: float = 900.0
    disturb_at_s: float = -1.0
    # sim.cpp's SourceConfig defaults (min_poll NTP_MINPOLL, max_poll 6), not the component's (6, 10)
    min_poll: int = 4
    max_poll: int = 6
    max_step_s: float = 0.0  # chrony's maxchange (0: off)
    saved_freq_ppm: float | None = (
        None  # a driftfile: the crystal's rate, known to 1 ppm
    )
    stalls: tuple[float, float, float, float] | None = (
        None  # mean gap, min, max, until (s)
    )
    seed: int = 1
    ours: bool = (
        True  # False: our host build can't be set up for it (said in `not_ported`)
    )
    not_ported: str = ""


def eth(name: str, bias: float = 0.0, **kw) -> SimServer:
    return SimServer(name, bias, ETHERNET, **kw)


def wifi(name: str, bias: float = 0.0, **kw) -> SimServer:
    return SimServer(name, bias, WIFI, **kw)


SIM_SCENARIOS = [
    SimScenario("eth_1", "Ethernet, one server", [eth("ha")]),
    SimScenario(
        "eth_3",
        "Ethernet, three servers +15/-10/+5 us, -35 ppm",
        [eth("a", 15), eth("b", -10), eth("c", 5)],
        freq_ppm=-35.0,
        seed=2,
    ),
    SimScenario("wifi_1", "Wi-Fi, one server", [wifi("ha")], settle_s=1800, seed=3),
    SimScenario(
        "wifi_3",
        "Wi-Fi, three servers; the third goes away at 3 h",
        [wifi("a", 15), wifi("b", -10), wifi("c", 5, down_from_s=3 * 3600)],
        settle_s=1800,
        seed=4,
    ),
    SimScenario(
        "eth_falseticker",
        "Ethernet, three servers, one +50 ms off and marked prefer",
        [eth("a"), eth("liar", 50000, prefer=True), eth("c", 10)],
        seed=5,
    ),
    SimScenario(
        "eth_holdover",
        "Ethernet, two servers, both gone at 3 h",
        [eth("a", down_from_s=3 * 3600), eth("b", 5, down_from_s=3 * 3600)],
        duration_s=4.5 * 3600,
        disturb_at_s=3 * 3600,
        seed=6,
    ),
    SimScenario(
        "wifi_holdover",
        "Wi-Fi, one server, gone at 3 h",
        [wifi("ha", down_from_s=3 * 3600)],
        duration_s=4.5 * 3600,
        disturb_at_s=3 * 3600,
        settle_s=1800,
        seed=7,
    ),
    SimScenario(
        "eth_kod",
        "Ethernet, three servers, max_poll 5",
        [eth("a"), eth("b", 5), eth("c", -5)],
        max_poll=5,
        seed=8,
        not_ported="the KoD RATE and DENY: a chronyd server doesn't send one on cue (accuracy only here)",
    ),
    SimScenario(
        "eth_saved_freq",
        "Ethernet, one server, the frequency known from a driftfile",
        [eth("ha")],
        saved_freq_ppm=20.0,
        seed=9,
        ours=False,
        not_ported="ours: the host build has no driftfile to start from (save_frequency is off here)",
    ),
    SimScenario(
        "wifi_boot_stalls",
        "Wi-Fi stalling 4-16 s every few seconds for 25 min, boot 415 s off, one server never answers",
        [
            wifi("v4", stratum=1),
            wifi("v6", stratum=1),
            wifi("ha", 300),
            wifi("pool", down_from_s=0),
        ],
        stalls=(3.0, 4.0, 16.0, 1500.0),
        initial_error_s=-415.0,
        max_step_s=1000.0,
        duration_s=3600,
        settle_s=2400,
        seed=29,
    ),
]


def stall_windows(sc: SimScenario) -> list[tuple[float, float]]:
    """sim.cpp's Stalls (a separate generator, so not the same draws)."""
    if sc.stalls is None:
        return []
    mean_gap, lo, hi, until = sc.stalls
    rng = random.Random(sc.seed * 15485863 + 5)
    last = min(until, sc.duration_s)
    out = []
    t = rng.expovariate(1.0 / mean_gap)
    while t <= last:
        end = t + rng.uniform(lo, hi)
        out.append((t, end))
        t = end + rng.expovariate(1.0 / mean_gap)
    return out


STALL_STEPS = 100  # per second: the resolution of the stall lookup


def write_sim_port(sc: SimScenario, tmp: Path) -> str:
    """The clknetsim conf of a simulator scenario: the client is the last node."""
    n = len(sc.servers)
    client = n + 1
    rng = random.Random(sc.seed)
    lines = []
    stall = ""
    windows = stall_windows(sc)
    if windows:
        # (lookup) by the time in 1/STALL_STEPS s: the end of the stall at that time (0: none), so a packet
        # sent during a stall waits until it ends. A reply uses its send time too (the stalls last seconds).
        ends = [0.0] * (int(sc.duration_s) * STALL_STEPS + STALL_STEPS)
        for start, end in windows:
            for i in range(
                math.ceil(start * STALL_STEPS),
                min(len(ends), math.ceil(end * STALL_STEPS)),
            ):
                ends[i] = end
        (tmp / "stalls").write_text("".join(f"{e:.6f}\n" for e in ends))
        stall = f' (max 0 (+ (lookup (* {STALL_STEPS} time) (file "{tmp / "stalls"}")) (* -1 time)))'
    for k, sv in enumerate(sc.servers, start=1):
        # Each direction's delays, drawn with sim.cpp's models; lost packets are a negative delay. The server's
        # own 2 us noise (sim.cpp noise_sd_us) moves both its stamps: + on the way there, - on the way back.
        fwd, back = [], []
        for _ in range(20000):
            noise = 2.0 * rng.gauss(0.0, 1.0)
            f = path_delay_us(sv.path, rng, True) + noise
            b = path_delay_us(sv.path, rng, False) - noise
            fwd.append(-1e6 if rng.random() < sv.path.loss else f)
            back.append(-1e6 if rng.random() < sv.path.loss else b)
        for direction, values in (("fwd", fwd), ("back", back)):
            (tmp / f"delay{k}.{direction}").write_text(
                "".join(f"{v * 1e-6:.9f}\n" for v in values)
            )
        if sv.down_from_s == 0:
            down = " -1000"
        elif sv.down_from_s > 0:
            down = f" (* -1000 (equal 0.1 (min time {sv.down_from_s:g}) {sv.down_from_s:g}))"
        else:
            down = ""
        lines.append(
            f'node{client}_delay{k} = (+ (file "{tmp}/delay{k}.fwd"){stall}{down})'
        )
        lines.append(
            f'node{k}_delay{client} = (+ (file "{tmp}/delay{k}.back"){stall}{down})'
        )
        lines.append(f"node{k}_offset = {sv.bias_us * 1e-6:g}")
        # Between the servers (unused). clknetsim takes a delay as an expression only.
        lines.extend(
            f"node{k}_delay{j} = (+ 1e-4 0)" for j in range(1, n + 1) if j != k
        )
    walk = 0.0005e-6
    lines.append(
        f"node{client}_freq = (+ {sc.freq_ppm * 1e-6:g} (* 5e-7 (sine 14400)) (sum (* {walk:g} (normal))))"
    )
    lines.append(f"node{client}_offset = {sc.initial_error_s:g}")
    return "\n".join(lines) + "\n"


# --- running a clknetsim network ----------------------------------------------------------------------------


@dataclass
class Node:
    cmd: list[str]
    ours: bool


def simulate(
    name: str, conf: str, nodes: list[Node], tmp: Path, max_sync_time: int, limit: int
) -> tuple[dict[int, dict[str, float]], Path, list[str]] | None:
    """Runs one clknetsim network; returns clknetsim's stats per node, the folder, the node logs."""
    (tmp / "conf").write_text(conf)
    env = dict(os.environ)
    env.pop("LISTEN_FDS", None)
    env.pop("NOTIFY_SOCKET", None)
    sock_dir = tempfile.mkdtemp(prefix="clknetsim-")
    sock = str(Path(sock_dir) / "sock")
    env.update(
        LC_ALL="C",
        CLKNETSIM_SOCKET=sock,
        CLKNETSIM_START_DATE=str(clk.START_DATE),
        CLKNETSIM_RANDOM_SEED=str(clk.SEED),
    )
    sim_so = str(clk.WORK / "src" / "clknetsim.so")
    procs = []
    logs = contextlib.ExitStack()
    result = None
    try:
        for i, node in enumerate(nodes, start=1):
            node_env = dict(env, CLKNETSIM_NODE=str(i))
            node_env["LD_PRELOAD"] = (
                f"{clk.WORK / 'shim.so'}:{sim_so}" if node.ours else sim_so
            )
            log = logs.enter_context(clk.open_log(tmp / f"log.{i}"))
            procs.append(
                subprocess.Popen(
                    node.cmd,
                    cwd=tmp,
                    env=node_env,
                    stdin=subprocess.DEVNULL,
                    stdout=log,
                    stderr=subprocess.STDOUT,
                )
            )
        with (
            (tmp / "stats").open("w", encoding="utf-8") as out,
            (tmp / "log").open("w", encoding="utf-8") as err,
        ):
            r = subprocess.run(
                [
                    str(clk.WORK / "src" / "clknetsim"),
                    "-o", str(tmp / "log.offset"),
                    "-p", str(tmp / "log.packets"),
                    "-f", str(tmp / "log.freq"),
                    "-r", str(max_sync_time),
                    "-l", str(limit),
                    "-s", sock,
                    str(tmp / "conf"),
                    str(len(nodes)),
                ],
                env=env, stdout=out, stderr=err, timeout=1200, check=False,
            )  # fmt: skip
        if r.returncode == 0:
            result = clk.parse_stats(tmp / "stats")
        else:
            print(f"  {name}: clknetsim failed ({(tmp / 'log').read_text()[-300:]})")
    except subprocess.TimeoutExpired:
        print(f"  {name}: clknetsim did not finish in 20 min")
    finally:
        for p in procs:
            if p.poll() is None:
                p.terminate()
        for p in procs:
            try:
                p.wait(10)
            except subprocess.TimeoutExpired:
                p.kill()
        logs.close()
        shutil.rmtree(sock_dir, ignore_errors=True)
    if result is None:
        return None
    texts = [
        (tmp / f"log.{i}").read_text(errors="replace") for i in range(1, len(nodes) + 1)
    ]
    return result, tmp, texts


def requests_h(tmp: Path, node: int, duration_s: float) -> float:
    """The NTP requests the node sent per hour of the whole run: its packets to port 123 in clknetsim's
    log.packets, lost ones included."""
    sent = 0
    with (tmp / "log.packets").open(encoding="utf-8") as f:
        for line in f:
            x = line.split("	")
            if len(x) > 5 and x[1] == str(node) and x[5] == "123":
                sent += 1
    return sent * 3600.0 / duration_s


def offsets_of(tmp: Path, node: int) -> list[float]:
    """The node's clock error every second (clknetsim's log.offset), s."""
    with (tmp / "log.offset").open(encoding="utf-8") as f:
        return [float(line.split("\t")[node - 1]) for line in f]


def percentiles(values: list[float]) -> dict[str, float]:
    """sim_main.cpp's stats(): p50, p95 and max of |x|, and the mean (µs)."""
    if not values:
        return {}
    a = sorted(abs(v) for v in values)
    return {
        "p50": a[len(a) // 2] * 1e6,
        "p95": a[int((len(a) - 1) * 0.95)] * 1e6,
        "max": a[-1] * 1e6,
        "mean": sum(values) / len(values) * 1e6,
        "rms": math.sqrt(sum(v * v for v in values) / len(values)) * 1e6,
    }


def chronyd_cmd(chronyd: str, tmp: Path, node: int, lines: list[str]) -> list[str]:
    return [chronyd, "-d", "-f", str(clk.chronyd_conf(tmp, node, lines))]


# --- chrony's scenarios (run.py's) --------------------------------------------------------------------------


# The chronyd client: with our client's defaults (iburst, makestep 1 3), or as chrony's test runs it.
CHRONYD_CLIENTS = {
    "chronyd": ("iburst", ["makestep 1 3"]),
    "chronyd-test": ("", []),
}


def run_chrony_scenario(
    sc: clk.Scenario, who: str, chronyd: str, keep: bool
) -> dict | None:
    tmp = WORK / "run" / f"{sc.name}.{who}.s{clk.SEED}"
    shutil.rmtree(tmp, ignore_errors=True)
    tmp.mkdir(parents=True)
    nodes_n = sc.servers + 1
    conf_path = tmp / "conf"
    clk.write_sim_conf(sc, conf_path, nodes_n, nodes_n)
    conf = conf_path.read_text()
    nodes = [
        Node(chronyd_cmd(chronyd, tmp, i, ["local stratum 1"]), False)
        for i in range(1, nodes_n)
    ]
    if who == "ours":
        nodes.append(Node([str(clk.program_of(clk.client_name(sc)))], True))
    else:
        options, extra = CHRONYD_CLIENTS[who]
        servers = [
            f"server {clk.node_address(i)} {options}".rstrip()
            for i in range(1, nodes_n)
        ]
        nodes.append(
            Node(chronyd_cmd(chronyd, tmp, nodes_n, ["deny", *servers, *extra]), False)
        )
    t0 = time.monotonic()
    got = simulate(sc.name, conf, nodes, tmp, sc.max_sync_time, sc.limit)
    if got is None:
        return None
    stats, tmp, _ = got
    s = stats.get(nodes_n, {})
    sync = clk.find_sync(
        tmp / "log.offset",
        tmp / "log.freq",
        nodes_n,
        sc.time_max_limit,
        sc.freq_max_limit,
    )
    out = {
        "sync_s": sync,
        "max_us": s.get("Maximum absolute offset", math.inf) * 1e6,
        "rms_us": s.get("RMS offset", math.inf) * 1e6,
        "rms_freq_ppm": s.get("RMS frequency", math.inf) * 1e6,
        **{
            k: v
            for k, v in percentiles(
                [
                    o
                    for t, o in enumerate(offsets_of(tmp, nodes_n))
                    if sc.max_sync_time <= t < sc.limit
                ]
            ).items()
            if k in ("p50", "p95")
        },
        "requests_h": requests_h(tmp, nodes_n, sc.limit),
        "took_s": round(time.monotonic() - t0, 1),
    }
    if not keep:
        shutil.rmtree(tmp, ignore_errors=True)
    return out


# --- the simulator's scenarios ------------------------------------------------------------------------------


def our_sim_config(sc: SimScenario) -> tuple[str, str]:
    """The name and the time: body of our host build for a ported simulator scenario."""
    servers = []
    for i, sv in enumerate(sc.servers, start=1):
        line = f"      - address: {clk.node_address(i)}"
        if sv.prefer:
            line += "\n        prefer: true"
        servers.append(line)
    body = clk.CLIENT.format(servers="\n".join(servers))
    body += f"    min_poll: {sc.min_poll}\n    max_poll: {sc.max_poll}\n"
    suffix = f"-poll{sc.min_poll}{sc.max_poll}"
    if sc.max_step_s:
        body += f"    max_step: {sc.max_step_s:g}s\n"
        suffix += "-maxstep"
    if any(sv.prefer for sv in sc.servers):
        suffix += "-prefer" + "".join(
            str(i) for i, sv in enumerate(sc.servers, start=1) if sv.prefer
        )
    return f"ntp-sim-port{len(sc.servers)}{suffix}", body


def build_ours(esphome: str, configs: dict[str, str], no_build: bool) -> bool:
    for name, body in configs.items():
        path = clk.write_config(name, body)
        if no_build and clk.program_of(name).is_file():
            continue
        print(f"+ {esphome} compile {path.name}", flush=True)
        r = subprocess.run(
            [esphome, "compile", str(path)],
            cwd=path.parent,
            capture_output=True,
            text=True,
            check=False,
        )
        if r.returncode != 0:
            print(r.stdout[-4000:], r.stderr[-4000:])
            print(f"FAILED: build of {name}")
            return False
    return True


def run_sim_scenario(
    sc: SimScenario, who: str, chronyd: str, keep: bool
) -> dict | None:
    tmp = WORK / "run" / f"{sc.name}.{who}.s{clk.SEED}"
    shutil.rmtree(tmp, ignore_errors=True)
    tmp.mkdir(parents=True)
    conf = write_sim_port(sc, tmp)
    n = len(sc.servers)
    client = n + 1
    nodes = [Node(chronyd_cmd(chronyd, tmp, i, [f"local stratum {sv.stratum}"]), False) for i, sv in
             enumerate(sc.servers, start=1)]  # fmt: skip
    if who == "ours":
        nodes.append(Node([str(clk.program_of(our_sim_config(sc)[0]))], True))
    else:
        lines = ["deny"]
        for i, sv in enumerate(sc.servers, start=1):
            opts = ["iburst", f"minpoll {sc.min_poll}", f"maxpoll {sc.max_poll}"]
            if sv.prefer:
                opts.append("prefer")
            lines.append(f"server {clk.node_address(i)} {' '.join(opts)}")
        lines.append(
            "makestep 1 3"
        )  # sim.cpp's DisciplineConfig: step_threshold 1 s, step_limit 3
        if sc.max_step_s:
            lines.append(
                f"maxchange {sc.max_step_s:g} 1 2"
            )  # ... and max_step_start 1, max_step_ignore 2
        if sc.saved_freq_ppm is not None:
            # chronyd's driftfile: the clock's frequency error, positive when it runs fast (a run of eth_1
            # against the +20 ppm crystal leaves +19.9 in it), and the skew.
            (tmp / "drift").write_text(f"{sc.saved_freq_ppm:.3f} 1.000\n")
            lines.append(f"driftfile {tmp / 'drift'}")
        nodes.append(Node(chronyd_cmd(chronyd, tmp, client, lines), False))
    t0 = time.monotonic()
    got = simulate(sc.name, conf, nodes, tmp, int(sc.settle_s), int(sc.duration_s))
    if got is None:
        return None
    stats, tmp, _ = got
    offs = offsets_of(tmp, client)
    steady_end = sc.disturb_at_s if sc.disturb_at_s >= 0 else sc.duration_s + 1
    steady = [o for t, o in enumerate(offs) if sc.settle_s <= t < steady_end]
    out = percentiles(steady)
    # Converged: from when on |error| stays under 1 ms (2 ms on Wi-Fi) until steady_end, as sim_main.cpp's.
    limit = 1e-3 if sc.servers[0].path is ETHERNET else 2e-3
    conv = -1
    for t in range(min(len(offs), int(steady_end)) - 1, -1, -1):
        if abs(offs[t]) >= limit:
            break
        conv = t
    out["converged_s"] = conv
    if sc.disturb_at_s >= 0:
        th = int(sc.disturb_at_s)
        if th + 3600 < len(offs):
            out["drift_1h_us"] = (offs[th + 3600] - offs[th]) * 1e6
    s = stats.get(client, {})
    out["rms_us"] = s.get("RMS offset", math.inf) * 1e6
    out["requests_h"] = requests_h(tmp, client, sc.duration_s)
    out["took_s"] = round(time.monotonic() - t0, 1)
    if who != "ours" and sc.saved_freq_ppm is not None and (tmp / "drift").is_file():
        out["driftfile_at_end"] = (tmp / "drift").read_text().strip()
    if not keep:
        shutil.rmtree(tmp, ignore_errors=True)
    return out


# --- main ---------------------------------------------------------------------------------------------------


def fmt(v, spec: str) -> str:
    if v is None:
        return "-"
    if isinstance(v, float) and not math.isfinite(v):
        return "inf"
    return format(v, spec)


def main() -> int:
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    ap.add_argument("--list", action="store_true", help="list the scenarios and exit")
    ap.add_argument("--only", default="", help="comma-separated scenario names")
    ap.add_argument(
        "--no-ours", action="store_true", help="chronyd only (no ESPHome builds)"
    )
    ap.add_argument("--no-chronyd", action="store_true", help="ours only")
    ap.add_argument(
        "--no-build", action="store_true", help="reuse the host builds that exist"
    )
    ap.add_argument(
        "--build-only",
        action="store_true",
        help="fetch clknetsim and build the host builds, then stop",
    )
    ap.add_argument(
        "--keep",
        action="store_true",
        help="keep every run's logs in build/clknetsim/baseline/run/",
    )
    ap.add_argument("--json", help="also write the numbers to this file")
    ap.add_argument(
        "--seed",
        type=int,
        default=clk.SEED,
        help="CLKNETSIM_RANDOM_SEED: seeds the random numbers of clknetsim and the random bytes of every node "
        "(default: %(default)s)",
    )
    ap.add_argument(
        "-j",
        "--jobs",
        type=int,
        default=max(1, (os.cpu_count() or 2) // 2),
        help="simulations side by side (default: half the CPUs)",
    )
    args = ap.parse_args()
    clk.SEED = args.seed

    chrony_scs = [sc for sc in clk.SCENARIOS if sc.kind == "client"]
    if args.list:
        for sc in chrony_scs:
            print(f"{sc.name:<18} chrony    {sc.chrony:<22} {sc.what}")
        for sc in SIM_SCENARIOS:
            print(f"{sc.name:<18} sim       {'':<22} {sc.what}")
        return 0
    names = [n for n in args.only.split(",") if n]
    known = {sc.name for sc in chrony_scs} | {sc.name for sc in SIM_SCENARIOS}
    if set(names) - known:
        print(
            f"unknown scenario(s): {', '.join(sorted(set(names) - known))}",
            file=sys.stderr,
        )
        return 2
    chrony_scs = [sc for sc in chrony_scs if not names or sc.name in names]
    sim_scs = [sc for sc in SIM_SCENARIOS if not names or sc.name in names]

    if not sys.platform.startswith("linux"):
        print("SKIPPED: clknetsim is Linux only")
        return 0
    chronyd = os.environ.get("CHRONYD") or shutil.which("chronyd")
    if not chronyd:
        print("SKIPPED: chronyd not found (set CHRONYD=/path/to/chronyd 4.8)")
        return 0
    version = subprocess.run(
        [chronyd, "-v"], capture_output=True, text=True, check=False
    ).stdout.strip()
    print(f"chronyd: {chronyd}: {version}")
    if not clk.build_clknetsim():
        print("FAILED: clknetsim")
        return 1
    ours = not args.no_ours
    if ours:
        esphome = clk.find_esphome()
        if not esphome:
            print("esphome not found (set ESPHOME)", file=sys.stderr)
            return 2
        configs = {}
        for sc in chrony_scs:
            servers = "\n".join(
                f"      - address: {clk.node_address(i)}"
                for i in range(1, sc.servers + 1)
            )
            extra = "".join(f"    {line}\n" for line in sc.client_conf.splitlines())
            configs[clk.client_name(sc)] = clk.CLIENT.format(servers=servers) + extra
        for sc in sim_scs:
            if sc.ours:
                name, body = our_sim_config(sc)
                configs[name] = body
        if not build_ours(esphome, configs, args.no_build):
            return 1
    if args.build_only:
        return 0
    whos = ([] if args.no_chronyd else ["chronyd"]) + (["ours"] if ours else [])
    results: dict = {"chronyd": version, "chrony": {}, "sim": {}}

    # Every run is a separate network (a separate folder and socket): they go side by side.
    chrony_whos = (["chronyd-test"] if not args.no_chronyd else []) + whos
    jobs = [("chrony", sc, who) for sc in chrony_scs for who in chrony_whos]
    jobs += [
        ("sim", sc, who) for sc in sim_scs for who in whos if who != "ours" or sc.ours
    ]
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        futures = [
            pool.submit(
                run_chrony_scenario if kind == "chrony" else run_sim_scenario,
                sc,
                who,
                chronyd,
                args.keep,
            )
            for kind, sc, who in jobs
        ]
        done = [f.result() for f in futures]
    for (kind, sc, who), r in zip(jobs, done, strict=True):
        res = results[kind].setdefault(sc.name, {})
        if kind == "sim":
            res["not_ported"] = sc.not_ported
        res[who] = r

    print()
    print("chrony's scenarios (clknetsim's numbers after max_sync_time)")
    print(
        f"  {'scenario':<18} {'client':<13} {'sync s':>7} {'max us':>10} {'rms us':>10} {'rms freq ppm':>13}"
    )
    for (kind, sc, who), r in zip(jobs, done, strict=True):
        if kind != "chrony":
            continue
        if r is None:
            print(f"  {sc.name:<18} {who:<13} FAILED")
            continue
        print(
            f"  {sc.name:<18} {who:<13} {r['sync_s']:>7} {fmt(r['max_us'], '10.1f')} {fmt(r['rms_us'], '10.1f')}"
            f" {fmt(r['rms_freq_ppm'], '13.4f')}"
        )

    print()
    print("the simulator's scenarios, ported (|error| over the steady-state window)")
    print(f"  {'scenario':<18} {'client':<8} {'conv s':>7} {'p50 us':>9} {'p95 us':>9} {'max us':>9} {'mean us':>9}"
          f" {'rms us':>9} {'drift 1h us':>12}")  # fmt: skip
    for (kind, sc, who), r in zip(jobs, done, strict=True):
        if kind != "sim":
            continue
        if r is None:
            print(f"  {sc.name:<18} {who:<8} FAILED")
            continue
        print(
            f"  {sc.name:<18} {who:<8} {r['converged_s']:>7} {fmt(r.get('p50'), '9.1f')} {fmt(r.get('p95'), '9.1f')}"
            f" {fmt(r.get('max'), '9.1f')} {fmt(r.get('mean'), '+9.1f')} {fmt(r.get('rms_us'), '9.1f')}"
            f" {fmt(r.get('drift_1h_us'), '+12.1f')}"
        )
    for sc in sim_scs:
        if sc.not_ported:
            print(f"  {sc.name:<18} not ported: {sc.not_ported}")
    failed = sum(r is None for r in done)

    if args.json:
        Path(args.json).write_text(
            json.dumps(results, indent=1) + "\n", encoding="utf-8"
        )
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
