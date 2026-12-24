#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026  Gunnar Guðvarðarson
# Copyright (C) 2010-2014  Miroslav Lichvar <mlichvar@redhat.com>
#
# Parts of this file (the simulation set-up, sync detection and chronyd configuration helpers, and the
# pass checks) are derived from chrony's test/simulation/test.common (chrony 4.8, Copyright (C) 2013-2014
# Miroslav Lichvar) and clknetsim's clknetsim.bash (Copyright (C) 2010, 2011 Miroslav Lichvar), both
# GPL-2.0-or-later. This file is therefore GPL-2.0-or-later, unlike the rest of esphome-ntp (see LICENSE).
#
# This program is free software; you can redistribute it and/or modify it under the terms of the GNU
# General Public License as published by the Free Software Foundation; either version 2 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even
# the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public
# License for more details.
"""Our host builds under clknetsim, in scenarios ported from chrony's test/simulation.

  python3 esphome-ntp/tests/clknetsim/run.py                 fetch + build clknetsim, build ours, run everything
  python3 esphome-ntp/tests/clknetsim/run.py --list          the scenarios
  python3 esphome-ntp/tests/clknetsim/run.py --only defaults,packetloss
  python3 esphome-ntp/tests/clknetsim/run.py --no-build      reuse the last builds
  python3 esphome-ntp/tests/clknetsim/run.py --keep          leave every run's logs in build/clknetsim/run/

clknetsim (Miroslav Lichvar's clock and network simulator, the one behind chrony's simulation tests) runs
unmodified programs with their clock and socket calls redirected to a simulated network of nodes, each with its
own clock error, thousands of times faster than real time. Here the nodes are the real ESPHome host builds
(the ntp client with the BSD transport, or ntp_server) and real chronyd processes: our client against chronyd
servers, chronyd clients against our server, and our server on a clock that starts at 1970 until our client
sets it. What is measured is the node's simulated system clock, which
our client steps and slews as on a device (settimeofday + adjtime).

Each scenario takes its network, clock errors and pass limits from the chrony test named in it
(test/simulation/NNN-name in chrony 4.8, with test.common's defaults): maximum and RMS time and frequency
error of the node's clock after max_sync_time, and the time until it was in sync. chrony's lower bound on the
sync time is not ported (it pins chronyd's start-up timing), nor are checks of chronyd's log messages.

Needs git, make, a C/C++ compiler, ESPHome ($ESPHOME, the repo's .venv, or PATH) and chronyd ($CHRONYD or
PATH; without it: SKIPPED). clknetsim is fetched from GitHub at the pinned commit below into
esphome-ntp/build/clknetsim/ (gitignored) and built there; nothing of it is in this repo. shim.c explains the
small preload that sits between ESPHome's loop and clknetsim. Linux only. Nothing here needs root or touches
the real clock or network.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import contextlib
from dataclasses import dataclass
import math
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
PROJECT = HERE.parents[1]
WORK = PROJECT / "build" / "clknetsim"

CLKNETSIM_URL = "https://github.com/mlichvar/clknetsim.git"
CLKNETSIM_COMMIT = "f2ea05bd2e2bc1e02336527788a2539f02eedd32"  # 2026-11-10

# The simulated time starts here (2030-01-01 UTC).
START_DATE = 1893456000
# The build time the simulator builds report (2026-01-01 UTC). The client refuses a time before its build time
# (RFC 8633), so it is before START_DATE. It is the same on every day, so that a build does not move the numbers
# of a run.
SIM_BUILD_TIME = 1767225600
SEED = 101  # CLKNETSIM_RANDOM_SEED: the same network noise on every run
# Kind setclock: our node's clock starts a day after 1970-01-01, as a device without an RTC boots.
SETCLOCK_OFFSET = -float(START_DATE - 86400)
SETCLOCK_STRATUM = 10


@dataclass
class Scenario:
    """One simulation. The names and defaults are test.common's (chrony 4.8)."""

    name: str
    chrony: str  # the chrony test it is ported from
    what: str
    # client: chronyd servers + our client; server: our ntp_server + chronyd clients; setclock: a chronyd server,
    # our client + ntp_server (local clock only) on a clock at 1970, and a chronyd client that only watches it
    kind: str = "client"
    servers: int = 1
    clients: int = 1
    falsetickers: int = 0  # the first N servers are wrong by 1 s, 2 s, ...
    limit: int = 10000  # simulated seconds
    time_offset: float = 1e-1  # the clients' initial clock error, s
    freq_offset: float = 1e-4  # ... and frequency error (100 ppm)
    wander: float = 1e-9  # random-walk frequency noise per second
    base_delay: str = "1e-4"  # network delay, s (a clknetsim expression; negative: the packet is lost)
    jitter: float = 1e-4  # exponential jitter on top
    jitter_asymmetry: float = 0.0
    client_step: str = ""  # a clknetsim expression stepping the client's clock
    chronyd_client_conf: str = ""  # kind server: extra lines for the chronyd clients
    chronyd_server_options: str = (
        ""  # kind server: options on the clients' `server` line
    )
    time_max_limit: float = 1e-3
    freq_max_limit: float = 5e-4
    time_rms_limit: float = 3e-4
    freq_rms_limit: float = 1e-5
    max_sync_time: int = 210
    expect_sync: bool = (
        True  # False: chrony's "these checks are expected to fail" (no majority)
    )
    check_selection: bool = True  # check_source_selection (014 and 125 don't run it)
    client_conf: str = ""  # kind client: extra options of our time platform (a separate build, named ...)
    build: str = ""  # ... by this suffix
    log_count: tuple[str, int, int] | None = (
        None  # check_log_messages on our client: text, min, max
    )
    server_conf: str = ""  # kind setclock: extra ntp_server options (a separate build, named by `build`)


# A step of the client's clock by `step` seconds in second `at` (005-externalstep).
def step_at(step: float, at: int) -> str:
    return f"(* {step:g} (equal 0.1 (sum 1.0) {at}))"


SCENARIOS = [
    Scenario(
        "defaults",
        "001-defaults",
        "one server; client 0.1 s and 100 ppm off, 100 us delay + 100 us jitter",
    ),
    *(
        Scenario(
            f"largetimeoffset{sign}",
            "004-largetimeoffset",
            f"client {offset:+g} s off",
            time_offset=offset,
            max_sync_time=1400,
        )
        for sign, offset in (("-", -1e2), ("+", 1e2))
    ),
    *(
        Scenario(
            f"externalstep{sign}",
            "005-externalstep",
            f"the client's clock is stepped by {step:+g} s in second 150",
            client_step=step_at(step, 150),
            max_sync_time=1550,
        )
        for sign, step in (("-", -1e2), ("+", 1e2))
    ),
    Scenario(
        "largejitter",
        "006-largejitter",
        "client 1 s off, 100 ms jitter",
        time_offset=1e0,
        jitter=1e-1,
        time_max_limit=5e-1,
        freq_max_limit=2e-1,
        time_rms_limit=1e-1,
        freq_rms_limit=5e-3,
    ),
    Scenario(
        "largewander",
        "007-largewander",
        "frequency wander 0.1 ppm per second",
        wander=1e-7,
        time_max_limit=5e-3,
        freq_max_limit=5e-3,
        time_rms_limit=1e-3,
        freq_rms_limit=1e-4,
    ),
    *(
        Scenario(
            f"sourceselection{n}",
            "009-sourceselection",
            f"five servers, {n} of them wrong by whole seconds, 1 ms delay",
            servers=5,
            falsetickers=n,
            base_delay="1e-3",
        )
        for n in (1, 2)
    ),
    Scenario(
        "sourceselection3",
        "009-sourceselection",
        "five servers, 3 of them wrong: no majority, must not synchronise",
        servers=5,
        falsetickers=3,
        base_delay="1e-3",
        expect_sync=False,
        # chrony: "Can't synchronise: no majority" once and no "Selected source"; here: never synced, though
        # the falsetickers answer first.
        log_count=("-> synced", 0, 0),
    ),
    Scenario(
        "asymjitter",
        "011-asymjitter",
        "500 us jitter, 97 % of it on the way to the client; 100000 s",
        jitter=5e-4,
        jitter_asymmetry=0.47,
        limit=100000,
        max_sync_time=2000,
    ),
    Scenario(
        "intermittent",
        "014-intermittent",
        "the network is there for the first 1200 s of every 10000 s only; 100000 s",
        base_delay="(+ 1e-4 (* -1 (equal 0.1 (min (% time 10000) 1200) 1200)))",
        time_max_limit=1e-1,
        freq_max_limit=1e-2,
        time_rms_limit=2e-3,
        freq_rms_limit=2e-5,
        limit=100000,
        check_selection=False,
        # The 8800 s without a server outlast `holdover` (1 h): the client is unsynced by then, and the clock
        # keeps the last frequency, as chronyd's. chrony: "Selected source" 9..10 times; here, synced that often.
        log_count=("-> synced", 9, 10),
    ),
    Scenario(
        "packetloss",
        "125-packetloss",
        "a third of the packets lost, 10 us jitter; 20000 s (chrony's has two peered clients; one client here)",
        base_delay="(+ 1e-4 (* -1 (equal 0.33 (uniform) 1.0)))",
        jitter=1e-5,
        limit=20000,
        max_sync_time=10000,
        check_selection=False,
    ),
    Scenario(
        "server_defaults",
        "001-defaults",
        "our ntp_server at stratum 1; a chronyd client 0.1 s and 100 ppm off",
        kind="server",
    ),
    Scenario(
        "clock_set",
        "-",
        "our ntp_server's clock starts at 1970: LI 3 / stratum 16 until our client sets it, then LOCL",
        kind="setclock",
        time_offset=SETCLOCK_OFFSET,
        limit=2000,
        max_sync_time=900,  # the client's server is out of reach for the first 30 s, and it backs off
    ),
]


def open_log(path: Path):
    """A node's log file for writing; the caller closes it (an ExitStack)."""
    return path.open("w", encoding="utf-8")


def run(cmd: list[str], **kw) -> int:
    print("+", shlex.join(cmd), flush=True)
    return subprocess.call(cmd, **kw)


def find_esphome() -> str | None:
    """$ESPHOME, else the nearest .venv/bin/esphome up the tree (a worktree sits under the main checkout), else PATH."""
    env = os.environ.get("ESPHOME")
    if env:
        return env
    for parent in [PROJECT, *PROJECT.parents]:
        cand = parent / ".venv/bin/esphome"
        if cand.is_file():
            return str(cand)
    return shutil.which("esphome")


# --- clknetsim and the shim ---------------------------------------------------------------------------------


def build_clknetsim() -> bool:
    """Fetch clknetsim at the pinned commit into build/clknetsim/src and build it and the shim."""
    src = WORK / "src"
    head = ""
    if (src / ".git").is_dir():
        head = subprocess.run(
            ["git", "-C", str(src), "rev-parse", "HEAD"],
            capture_output=True,
            text=True,
            check=False,
        ).stdout.strip()
    if head != CLKNETSIM_COMMIT:
        shutil.rmtree(src, ignore_errors=True)
        src.mkdir(parents=True)
        for cmd in (
            ["git", "-C", str(src), "init", "-q"],
            [
                "git",
                "-C",
                str(src),
                "fetch",
                "-q",
                "--depth",
                "1",
                CLKNETSIM_URL,
                CLKNETSIM_COMMIT,
            ],
            [
                "git",
                "-C",
                str(src),
                "-c",
                "advice.detachedHead=false",
                "checkout",
                "-q",
                "FETCH_HEAD",
            ],
        ):
            if run(cmd) != 0:
                return False
    if (
        not (src / "clknetsim").is_file() or not (src / "clknetsim.so").is_file()
    ) and run(["make", "-C", str(src), "-j4"], stdout=subprocess.DEVNULL) != 0:
        return False
    shim = WORK / "shim.so"
    if not shim.is_file() or shim.stat().st_mtime < (HERE / "shim.c").stat().st_mtime:
        cc = os.environ.get("CC", "cc")
        if (
            run(
                [
                    cc,
                    "-O2",
                    "-Wall",
                    "-Wextra",
                    "-fPIC",
                    "-shared",
                    "-o",
                    str(shim),
                    str(HERE / "shim.c"),
                    "-ldl",
                ]
            )
            != 0
        ):
            return False
    return True


# --- our host builds ----------------------------------------------------------------------------------------

HEADER = """\
# Written by tests/clknetsim/run.py; not a device.
esphome:
  name: {name}
  build_flags:
    - -DNTP_SIM_BUILD_TIME_UNIX_S={build_time}
host:
network:
  enable_ipv6: false   # clknetsim's network is IPv4 (or IPv6 only, with CLKNETSIM_IP_FAMILY=6)
logger:
  level: DEBUG
external_components:
  - source:
      type: local
      path: {components}
    components: [ntp, ntp_server]
"""

# The defaults of the component everywhere a scenario doesn't say otherwise: that is what is being tested.
CLIENT = """\
time:
  - platform: ntp
    update_interval: 60s
    save_frequency: false   # no state from one run to the next
    set_system_time: true
    servers:
{servers}
"""

SERVER = """\
ntp_server:
  local_stratum: 1
"""

# Kind setclock: our client sets the clock, and ntp_server serves only that clock.
SETCLOCK = """\
ntp_server:
  local_stratum: {stratum}
{extra}"""


def node_address(node: int) -> str:
    return f"192.168.123.{node}"


def client_name(sc: Scenario) -> str:
    if sc.kind == "setclock":
        return f"ntp-sim-setclock{sc.build}"
    return f"ntp-sim-client{sc.servers}{sc.build}"


def write_config(name: str, body: str) -> Path:
    cfg = WORK / "cfg"
    cfg.mkdir(parents=True, exist_ok=True)
    path = cfg / f"{name}.yaml"
    text = (
        HEADER.format(
            name=name, components=PROJECT / "components", build_time=SIM_BUILD_TIME
        )
        + body
    )
    if not path.is_file() or path.read_text() != text:
        path.write_text(text)
    return path


def program_of(name: str) -> Path:
    return WORK / "cfg" / ".esphome/build" / name / ".pioenvs" / name / "program"


def build_programs(esphome: str, scenarios: list[Scenario], no_build: bool) -> bool:
    wanted: dict[str, str] = {}
    for sc in scenarios:
        if sc.kind in ("client", "setclock"):
            servers = "\n".join(
                f"      - address: {node_address(i)}" for i in range(1, sc.servers + 1)
            )
            extra = "".join(f"    {line}\n" for line in sc.client_conf.splitlines())
            wanted[client_name(sc)] = CLIENT.format(servers=servers) + extra
            if sc.kind == "setclock":
                wanted[client_name(sc)] += SETCLOCK.format(
                    stratum=SETCLOCK_STRATUM,
                    extra="".join(
                        f"  {line}\n" for line in sc.server_conf.splitlines()
                    ),
                )
        else:
            wanted["ntp-sim-server"] = SERVER
    for name, body in wanted.items():
        path = write_config(name, body)
        if no_build and program_of(name).is_file():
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


# --- one simulation -----------------------------------------------------------------------------------------


def delay_expr(sc: Scenario, direction: str) -> str:
    """test.common's get_delay_expr: up is towards the lower node number."""
    if sc.jitter_asymmetry == 0.0:
        asym = ""
    elif direction == "up":
        asym = f"{1 - 2 * sc.jitter_asymmetry:g}"
    else:
        asym = f"{1 + 2 * sc.jitter_asymmetry:g}"
    return f"(+ {sc.base_delay} (* {asym} {sc.jitter:g} (exponential)))"


def write_sim_conf(sc: Scenario, path: Path, nodes: int, first_client: int) -> None:
    """test.common's run_test: every pair of nodes is connected; the clients' clocks are off and wander."""
    lines = []
    for i in range(1, nodes + 1):
        for j in range(1, nodes + 1):
            lines.append(f"node{i}_delay{j} = {delay_expr(sc, 'up')}")
            lines.append(f"node{j}_delay{i} = {delay_expr(sc, 'down')}")
    if sc.kind == "setclock":
        # Our client reaches its server only after 30 s, so the watching chronyd sees a clock that is not set for a while.
        late = "(* -1 (equal 0.1 (max time 30) 30))"
        lines.append(f"node1_delay2 = (+ {delay_expr(sc, 'up')} {late})")
        lines.append(f"node2_delay1 = (+ {delay_expr(sc, 'down')} {late})")
    for node in range(1, nodes + 1):
        if node < first_client or (sc.kind == "setclock" and node > first_client):
            # A server, or setclock's watching chronyd client, which never touches its clock.
            offset = float(node) if node <= sc.falsetickers else 0.0
            lines.append(f"node{node}_offset = {offset}")
        else:
            lines.append(
                f"node{node}_freq = (+ {sc.freq_offset:g} (sum (* {sc.wander:g} (normal))))"
            )
            if sc.client_step:
                lines.append(f"node{node}_step = {sc.client_step}")
            lines.append(f"node{node}_offset = {sc.time_offset:g}")
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def parse_stats(path: Path) -> dict[int, dict[str, float]]:
    stats: dict[int, dict[str, float]] = {}
    node = 0
    for line in path.read_text(encoding="utf-8").splitlines():
        m = re.match(r"-+ Node (\d+) -+", line)
        if m:
            node = int(m.group(1))
            stats[node] = {}
        elif ":" in line and node:
            key, _, value = line.partition(":")
            with contextlib.suppress(ValueError):
                stats[node][key.strip()] = float(value)
    return stats


def find_sync(
    offsets: Path, freqs: Path, node: int, off_limit: float, freq_limit: float
) -> int:
    """clknetsim.bash's find_sync with smooth=1.0 (as check_sync calls it): the second after the last one in
    which the node's time or frequency error was over its limit; -1 if it was at the very end."""
    last = -1
    count = 0
    with (
        Path(offsets).open(encoding="utf-8") as fo,
        Path(freqs).open(encoding="utf-8") as ff,
    ):
        for lo, lf in zip(fo, ff, strict=False):
            off = abs(float(lo.split("\t")[node - 1]))
            freq = abs(float(lf.split("\t")[node - 1]))
            if off > off_limit or freq > freq_limit:
                last = count
            count += 1
    return last + 1 if last < count - 1 else -1


def chronyd_conf(tmp: Path, node: int, lines: list[str]) -> Path:
    """clknetsim.bash's start_client for chronyd, without the command socket."""
    path = tmp / f"conf.{node}"
    path.write_text(
        "\n".join([f"pidfile {tmp}/pidfile.{node}", "cmdport 0", "allow", *lines])
        + "\n"
    )
    return path


def simulate(sc: Scenario, chronyd: str, keep: bool, out: list[str]) -> bool:
    """Run one scenario; its report lines are appended to out (printed in order by the caller)."""
    tmp = WORK / "run" / sc.name
    shutil.rmtree(tmp, ignore_errors=True)
    tmp.mkdir(parents=True)
    if sc.kind == "client":
        nodes, first_client = sc.servers + 1, sc.servers + 1
    elif sc.kind == "setclock":
        # 1: chronyd server, 2: ours, 3: chronyd watching ours
        nodes, first_client = 3, 2
    else:
        nodes, first_client = 1 + sc.clients, 2
    measured = list(range(first_client, nodes + 1))
    if sc.kind == "setclock":
        measured = [first_client]
    write_sim_conf(sc, tmp / "conf", nodes, first_client)

    env = dict(os.environ)
    env.pop("LISTEN_FDS", None)
    env.pop("NOTIFY_SOCKET", None)
    # A Unix socket path holds 107 characters: not under a deep build folder.
    sock_dir = tempfile.mkdtemp(prefix="clknetsim-")
    sock = str(Path(sock_dir) / "sock")
    env.update(
        LC_ALL="C",
        CLKNETSIM_SOCKET=sock,
        CLKNETSIM_START_DATE=str(START_DATE),
        CLKNETSIM_RANDOM_SEED=str(SEED),
    )
    sim_so = str(WORK / "src" / "clknetsim.so")
    ours = []  # node numbers running our build
    procs: list[subprocess.Popen] = []
    node_logs = contextlib.ExitStack()
    try:
        for node in range(1, nodes + 1):
            node_env = dict(env, CLKNETSIM_NODE=str(node))
            if sc.kind == "setclock":
                is_ours = node == first_client
            else:
                is_ours = (node >= first_client) == (sc.kind == "client")
            if is_ours:
                ours.append(node)
                name = client_name(sc) if sc.kind != "server" else "ntp-sim-server"
                cmd = [str(program_of(name))]
                node_env["LD_PRELOAD"] = f"{WORK / 'shim.so'}:{sim_so}"
            else:
                if sc.kind == "client" or (sc.kind == "setclock" and node == 1):
                    conf = chronyd_conf(tmp, node, ["local stratum 1"])
                elif sc.kind == "setclock":
                    # Polls ours every 4 s (within its rate limit) without ever following it, and logs what each
                    # reply says.
                    conf = chronyd_conf(
                        tmp,
                        node,
                        [
                            "deny",
                            f"server {node_address(first_client)} noselect iburst minpoll 2 maxpoll 2",
                            f"logdir {tmp}",
                            "log rawmeasurements",  # also the replies that fail chronyd's tests (LI 3)
                        ],
                    )
                else:
                    conf = chronyd_conf(
                        tmp,
                        node,
                        [
                            "deny",
                            f"server {node_address(1)} {sc.chronyd_server_options}".rstrip(),
                            *sc.chronyd_client_conf.splitlines(),
                        ],
                    )
                cmd = [chronyd, "-d", "-f", str(conf)]
                node_env["LD_PRELOAD"] = sim_so
            node_log = node_logs.enter_context(open_log(tmp / f"log.{node}"))
            procs.append(
                subprocess.Popen(
                    cmd,
                    cwd=tmp,
                    env=node_env,
                    stdin=subprocess.DEVNULL,
                    stdout=node_log,
                    stderr=subprocess.STDOUT,
                )
            )
        t0 = time.monotonic()
        with (
            Path(tmp / "stats").open("w", encoding="utf-8") as stats_out,
            Path(tmp / "log").open("w", encoding="utf-8") as err,
        ):
            server = subprocess.run(
                [
                    str(WORK / "src" / "clknetsim"),
                    "-o", str(tmp / "log.offset"),
                    "-f", str(tmp / "log.freq"),
                    "-p", str(tmp / "log.packets"),
                    "-r", str(sc.max_sync_time),
                    "-l", str(sc.limit),
                    "-s", sock,
                    str(tmp / "conf"),
                    str(nodes),
                ],
                env=env,
                stdout=stats_out,
                stderr=err,
                timeout=600, check=False,
            )  # fmt: skip
        took = time.monotonic() - t0
    except subprocess.TimeoutExpired:
        out.append("  the simulation did not finish in 10 min")
        server = None
        took = 600.0
    finally:
        exits = []
        for p in procs:
            if p.poll() is None:
                p.terminate()
        for p in procs:
            try:
                exits.append(p.wait(10))
            except subprocess.TimeoutExpired:
                p.kill()
                exits.append(None)
        node_logs.close()
        shutil.rmtree(sock_dir, ignore_errors=True)

    ok = True

    def check(passed: bool, text: str) -> None:
        nonlocal ok
        ok = ok and passed
        out.append(f"    {text:<76} {'OK' if passed else 'BAD'}")

    out.append(f"  {sc.name} ({sc.chrony}): {sc.what}; {sc.limit} s in {took:.1f} s")
    if server is None or server.returncode != 0:
        check(False, "clknetsim ran to the end")
        return False
    stats = parse_stats(tmp / "stats")
    logs = {
        n: (tmp / f"log.{n}").read_text(errors="replace") for n in range(1, nodes + 1)
    }

    # check_chronyd_exit, and its like for ours: still running at the end, ended by clknetsim, no assert.
    for node in range(1, nodes + 1):
        if node in ours:
            good = (
                exits[node - 1] is not None
                and "Assertion" not in logs[node]
                and "clknetsim:" not in logs[node]
            )
            check(good, f"node {node} (ours) ran to the end (exit {exits[node - 1]})")
        else:
            good = "chronyd exiting" in logs[node] and "Assertion" not in logs[node]
            check(good, f"node {node} (chronyd) exited properly")

    # check_source_selection: a source was selected and is still there (chronyd: "Selected source" and no "no
    # majority" or "no selectable sources"; ours: synced, and synced at the end).
    for node in measured if sc.check_selection else []:
        if node in ours:
            states = re.findall(r"-> (\w+)", logs[node])
            good = bool(states) and states[-1] == "synced"
            if sc.expect_sync:
                check(good, f"node {node} (ours) selected a source")
            else:
                check(not good, f"node {node} (ours) did not keep a source")
        else:
            good = "Selected source" in logs[node] and not re.search(
                "no majority|no selectable sources", logs[node]
            )
            check(good, f"node {node} (chronyd) selected our server")

    # check_packet_interval: the intervals are sane, a client sends no more than it gets answers for (within
    # 10 jitters), and never two packets within 1.8 s to one server (the burst spacing).
    # Not for setclock: our node is a client and a server at once.
    for node in range(1, nodes + 1) if sc.kind != "setclock" else []:
        s = stats.get(node, {})
        mean_in = s.get("Mean incoming packet interval", 0.0)
        mean_out = s.get("Mean outgoing packet interval", 0.0)
        min_out = s.get("Minimum outgoing packet interval", 0.0)
        good = mean_in >= 0.1 and mean_out >= 0.1
        if (
            node < first_client
            and sc.kind == "client"
            or node == 1
            and sc.kind == "server"
        ):
            good = good and mean_in <= mean_out + 10 * sc.jitter
        else:
            good = good and mean_out <= mean_in + 10 * sc.jitter
            if (sc.servers if sc.kind == "client" else 1) == 1:
                good = good and min_out >= 1.8
        check(
            good,
            f"node {node} packet intervals: mean in {mean_in:.1f} s, out {mean_out:.1f} s, min out {min_out:.2f} s",
        )

    # check_sync.
    for node in measured:
        s = stats.get(node, {})
        sync = find_sync(
            tmp / "log.offset",
            tmp / "log.freq",
            node,
            sc.time_max_limit,
            sc.freq_max_limit,
        )
        values = [
            (sync, "sync", 0 <= sync <= sc.max_sync_time, "{:d} s"),
            (s.get("Maximum absolute offset", math.inf), "max", None, "{:.2e}"),
            (s.get("Maximum absolute frequency", math.inf), "max freq", None, "{:.2e}"),
            (s.get("RMS offset", math.inf), "rms", None, "{:.2e}"),
            (s.get("RMS frequency", math.inf), "rms freq", None, "{:.2e}"),
        ]
        limits = [
            None,
            sc.time_max_limit,
            sc.freq_max_limit,
            sc.time_rms_limit,
            sc.freq_rms_limit,
        ]
        parts = []
        good = True
        for (value, label, passed, fmt), limit in zip(values, limits, strict=False):
            if passed is None:
                passed = value <= limit
            good = good and passed
            parts.append(f"{label} {fmt.format(value)}{'' if passed else '!'}")
        who = "ours" if node in ours else "chronyd"
        if sc.expect_sync:
            check(good, f"node {node} ({who}) clock: " + ", ".join(parts))
        else:
            check(
                not good, f"node {node} ({who}) clock left alone: " + ", ".join(parts)
            )

    if sc.kind == "setclock":
        setclock_checks(sc, tmp, logs[first_client], check, out)

    if sc.log_count is not None:
        text, low, high = sc.log_count
        for node in ours:
            n = logs[node].count(text)
            check(
                low <= n <= high,
                f'node {node} (ours) logged "{text}" {n} times ({low}..{high})',
            )

    if ok and not keep:
        shutil.rmtree(tmp, ignore_errors=True)
    elif not ok:
        out.append(f"    logs kept in {tmp}")
    return ok


def setclock_checks(sc: Scenario, tmp: Path, log: str, check, out: list[str]) -> None:
    """What ntp_server served while its clock was not yet set and after: from its log and from the watching chronyd."""
    served = re.findall(r"Serving (\w+) \(stratum (\d+)\)", log)
    out.append(f"    ours served: {' -> '.join(f'{w} {n}' for w, n in served)}")
    local = ("local", str(SETCLOCK_STRATUM))
    check(
        served[:1] == [("unsynchronized", "16")] and served[1:] == [local],
        "ours served unsynchronized until the clock was set, then the local clock",
    )
    # chronyd's raw measurements log, one line per reply: date, time, address, leap (N, +, -, ?), stratum, the
    # tests, ..., the offset (column 11, 0 when a test failed) and the reference ID (column 16).
    path = tmp / "measurements.log"
    rows = []
    if path.is_file():
        for line in path.read_text(encoding="utf-8").splitlines():
            f = line.split()
            if len(f) > 16 and f[2] == node_address(2):
                rows.append(((f[3], int(f[4]), f[16]), float(f[11])))
    states = [s for i, (s, _) in enumerate(rows) if i == 0 or rows[i - 1][0] != s]
    # Replies that chronyd took as synchronized, with the 1970 clock.
    far = sum(1 for _, off in rows if abs(off) > 1e6)
    seen = " -> ".join(map(str, states))
    out.append(
        f"    chronyd saw {len(rows)} replies, {far} synchronized at 1970: {seen}"
    )
    locl = ("N", SETCLOCK_STRATUM, "4C4F434C")
    check(
        states == [("?", 16, "00000000"), locl] and far == 0,
        "chronyd: LI 3 and stratum 16 until the clock was set, then LOCL",
    )


def main() -> int:
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    ap.add_argument("--list", action="store_true", help="list the scenarios and exit")
    ap.add_argument("--only", default="", help="comma-separated scenario names")
    ap.add_argument(
        "--no-build", action="store_true", help="reuse the host builds that exist"
    )
    ap.add_argument(
        "--keep", action="store_true", help="keep the logs of passing runs too"
    )
    ap.add_argument(
        "-j",
        "--jobs",
        type=int,
        default=1,
        help="scenarios simulated at a time (default 1); the report keeps the scenario order",
    )
    args = ap.parse_args()

    if args.list:
        for sc in SCENARIOS:
            print(f"{sc.name:<18} {sc.kind:<7} {sc.chrony:<22} {sc.what}")
        return 0
    names = [n for n in args.only.split(",") if n]
    unknown = set(names) - {sc.name for sc in SCENARIOS}
    if unknown:
        print(f"unknown scenario(s): {', '.join(sorted(unknown))}", file=sys.stderr)
        return 2
    scenarios = [sc for sc in SCENARIOS if not names or sc.name in names]

    if not sys.platform.startswith("linux"):
        print("SKIPPED: clknetsim is Linux only")
        return 0
    chronyd = os.environ.get("CHRONYD") or shutil.which("chronyd")
    if not chronyd:
        print(
            "SKIPPED: chronyd not found (install chrony, or set CHRONYD=/path/to/chronyd)"
        )
        return 0
    esphome = find_esphome()
    if not esphome:
        print("esphome not found (set ESPHOME)", file=sys.stderr)
        return 2
    if not build_clknetsim():
        print("FAILED: clknetsim")
        return 1
    if not build_programs(esphome, scenarios, args.no_build):
        return 1

    # Each scenario has a separate run folder and socket folder, and its simulation is a separate set of
    # processes seeded with SEED, so the numbers do not depend on what runs beside it. The reports are printed
    # in scenario order whatever the order of completion. The width is at least 1, so -j 0 runs one at a time.
    reports: list[list[str]] = [[] for _ in scenarios]
    failed = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        futures = [
            pool.submit(simulate, sc, chronyd, args.keep, rep)
            for sc, rep in zip(scenarios, reports, strict=True)
        ]
        for sc, rep, fut in zip(scenarios, reports, futures, strict=True):
            ok = fut.result()
            print("\n".join(rep), flush=True)
            if not ok:
                failed.append(sc.name)
    if failed:
        print(f"\nFAILED: {', '.join(failed)}")
        return 1
    print(f"\nALL PASSED ({len(scenarios)} scenarios)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
