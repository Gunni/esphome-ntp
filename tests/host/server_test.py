#!/usr/bin/env python3
"""Host integration test of ntp_server: our server (ESPHome host build, local system clock at stratum 3) answers
the phase-2 ntp client over IPv4, an IPv6 relay (ntp-relay-host.yaml: our client over ::1 plus a second
ntp_server serving it), raw NTP packets from this script over IPv4 and IPv6, and (if CHRONYD is set or chronyd is
on PATH) `chronyd -Q`.

  python3 tests/host/server_test.py              build both, run ~80 s, check
  python3 tests/host/server_test.py --steady-lines 30 --no-build

Everything is on loopback (127.0.0.1 and ::1), unprivileged, ports 11124 (server) and 11125 (relay). ESPHome comes from $ESPHOME, the repo's .venv, or PATH.

Checks:
  - a raw client-mode request: mode 4, stratum 3, refid LOCL, origin echoed, |offset to this PC| below half the
    round trip of the best of up to 4 requests plus 10 us (every request answered, a round trip under 9 ms;
    on a busy machine this script reads its clock late, after the server has stamped the reply, see offset_limit);
  - no reply to mode 6 (control), mode 1 (symmetric), 47 or 68 bytes;
  - 20 requests at once from 127.0.0.2: 8 replies, 1 KoD RATE (stratum 0), the rest dropped;
  - a request sent to 127.0.0.5 is answered from 127.0.0.5 (the request's destination, not the kernel's pick);
  - the same request over IPv6 ([::1]): the same reply and offset check;
  - the same check on the replies of the IPv6 relay, which serves the model of its client: |offset| < 5 ms;
  - the ntp client SYNCED within 30 s with stratum 4 (ours + 1), |model - system| p95 < 1 ms after 30 s;
  - the IPv6 relay's client: the same, over ::1; the relay's replies (over IPv6): stratum 4 (its
    client's), and the refid of an IPv6 upstream: the first 4 bytes of MD5(::1) (RFC 5905);
  - ntp_info on the relay's client (its entity states, from the log): stratum 4, reference ID = that refid with
    the server's name "(::1)", a reference time within a minute of now, leap status Normal, server 0 selected,
    reachable, stratum 3, poll 4, mode server, the octal reach, offsets under 5 ms, an update interval;
  - chronyd -Q (when available): finds our server and an offset under 5 ms.

The reference is this PC's system clock. When it moves during the run (a time daemon's step, WSL's jumps) and a
check fails on an offset the move could explain (at least half of it), the test prints HOST CLOCK MOVED and exits
3 instead of FAIL; rerun. A steady frequency difference to the raw clock does not count as moving. A failure with a
steady clock stays FAIL (`--fake-offset 0.5` makes one, to see that).
"""

from __future__ import annotations

import argparse
import calendar
import hashlib
import ipaddress
import os
from pathlib import Path
import re
import socket
import struct
import subprocess
import sys
import tempfile
import time

from hostlib import (
    EXIT_CODE,
    MOVED,
    PASS,
    Program,
    SystemClockTrace,
    find_chronyd,
    find_esphome,
    ntp_answers,
    program,
    verdict,
    wait_until,
)

HERE = Path(__file__).resolve().parent
SERVER_YAML = HERE / "ntp-server-host.yaml"
CLIENT_YAML = HERE / "ntp-host.yaml"
RELAY_YAML = HERE / "ntp-relay-host.yaml"
STEADY_FROM = 6  # the status line at 30 s (one every 5 s)
LINE = re.compile(
    r"state=(?P<state>\w+) .*?stratum=(?P<stratum>\d+) .*?model-system=(?P<vs>[-+\w.]+)us"
)
NTP_UNIX = 2208988800
# seconds added to every server timestamp read: --fake-offset, to prove a real offset still FAILs
CLOCK_BIAS = {"s": 0.0}
# The offsets (us) the checks failed on: the host's clock moving by half of the worst one could explain it.
ERRORS_US: list[float] = []
SAMPLES = 4  # requests per offset check, at most
QUIET_DELAY = 0.001  # s: a shorter round trip needs no further request
MAX_DELAY = 0.009  # s: a longer round trip says nothing about the offset (half of it would exceed 4.5 ms)
# s: the offset limit besides half the round trip. The server builds T2 from five values truncated to 1 us (up
# to 3 us early), and on a warm machine the gap between the send and the kernel receive stamp is under 2 us, so
# a correct server can show T2 a few microseconds before the send. BASE covers that.
BASE = 10e-6
# s: the offset limit of the relay, which serves the model of its client, not the system clock: the model may
# differ from the system clock by up to 1 ms (p95, checked below) and more at a single reply, so half the
# round trip is no bound for it.
RELAY_LIMIT = 0.005
Sample = tuple[bytes, float, float]  # reply, offset (s), round trip (s)


def build(esphome: str, yaml: Path, subst: list[str]) -> bool:
    print(f"+ esphome compile {yaml.name}", flush=True)
    r = subprocess.run(
        [esphome, *subst, "compile", str(yaml)],
        cwd=HERE,
        capture_output=True,
        text=True,
        check=False,
    )
    if r.returncode != 0:
        print(r.stdout[-4000:], r.stderr[-4000:])
    return r.returncode == 0


def request(
    mode: int = 3, version: int = 4, size: int = 48, xmt: int = 0x0123456789ABCDEF
) -> bytes:
    pkt = bytearray(max(size, 48))
    pkt[0] = (version << 3) | mode
    pkt[2] = 6
    pkt[40:48] = struct.pack("!Q", xmt)
    return bytes(pkt[:size])


def to_unix(ts: int) -> float:
    return (ts >> 32) - NTP_UNIX + (ts & 0xFFFFFFFF) / 2**32 + CLOCK_BIAS["s"]


def ask(
    sock: socket.socket,
    port: int,
    pkt: bytes,
    timeout: float = 0.5,
    host: str = "127.0.0.1",
):
    sock.settimeout(timeout)
    t1 = time.time()
    sock.sendto(pkt, (host, port))
    try:
        data, _ = sock.recvfrom(256)
    except TimeoutError:
        return None
    t4 = time.time()
    return data, t1, t4


def pct(values: list[float], p: float) -> float:
    v = sorted(abs(x) for x in values)
    return v[min(len(v) - 1, int(round((len(v) - 1) * p)))] if v else float("nan")


def offset_delay(data: bytes, t1: float, t4: float) -> tuple[float, float]:
    """(offset, round-trip delay) in seconds of one reply, as RFC 5905 defines them (t1 and t4 are the
    timestamps of this script around the send and the receive)."""
    _, rec, xmt = struct.unpack("!QQQ", data[24:48])
    offset = ((to_unix(rec) - t1) + (to_unix(xmt) - t4)) / 2
    return offset, (t4 - t1) - (to_unix(xmt) - to_unix(rec))


def offset_limit(delay: float) -> float:
    """The offset a correct server may show: half the round trip, the error bound of RFC 5905 for any split of
    the round trip between the two directions, plus BASE. On a busy machine this script reads its clock late,
    after the server has stamped the reply, and the offset moves by half of that wait. With a round trip of at
    most MAX_DELAY the limit stays under 4.5 ms + BASE."""
    return delay / 2 + BASE


def take_samples(
    port: int,
    host: str,
    family: int,
    src: str,
    first: tuple[bytes, float, float] | None = None,
) -> tuple[list[Sample], int]:
    """Requests from src until one has a round trip under QUIET_DELAY, at most SAMPLES (the first one given or
    sent here). Returns the replies as (data, offset, delay) and the number of requests left unanswered (the
    sampling stops at the first)."""
    samples: list[Sample] = []
    while len(samples) < SAMPLES:
        if first is not None:
            r, first = first, None
        else:
            s = socket.socket(family, socket.SOCK_DGRAM)
            s.bind((src, 0))
            r = ask(s, port, request(), 1.0, host=host)
            s.close()
        if r is None:
            return samples, 1
        samples.append((r[0], *offset_delay(*r)))
        if samples[-1][2] < QUIET_DELAY:
            break
    return samples, 0


def judge_offset(
    what: str,
    samples: list[Sample],
    lost: int,
    failures: list[str],
    fixed_limit: float | None = None,
) -> Sample | None:
    """The sample with the shortest round trip, after the checks: every request was answered, no reply is a
    rate-limit KoD, the round trip is at most MAX_DELAY and the offset is within offset_limit (or within
    fixed_limit when given). A failure lists every sample as offset / round trip."""
    listing = ", ".join(f"{o * 1e3:+.2f} ms / {d * 1e3:.2f} ms" for _, o, d in samples)
    listing = listing or "none"
    if lost:
        failures.append(
            f"{what}: request {len(samples) + 1} got no reply (offset / round trip so far: {listing})"
        )
    if not samples:
        return None
    best = min(samples, key=lambda x: x[2])
    _, offset, delay = best
    limit = offset_limit(delay) if fixed_limit is None else fixed_limit
    if any(x[0][1] == 0 and x[0][12:16] == b"RATE" for x in samples):
        failures.append(f"{what}: a KoD reply (rate limit) among the replies")
    if delay > MAX_DELAY:
        failures.append(
            f"{what}: no round trip under {MAX_DELAY * 1e3:.0f} ms (offset / round trip: {listing})"
        )
    elif abs(offset) > limit:
        failures.append(
            f"{what}: offset {offset * 1e3:+.2f} ms with round trip {delay * 1e3:.2f} ms is above "
            f"{limit * 1e3:.2f} ms (offset / round trip: {listing})"
        )
        ERRORS_US.append(abs(offset) * 1e6)
    return best


def v6_request(
    port: int, failures: list[str], what: str, fixed_limit: float | None = None
):
    """Client requests to [::1]:port; returns (stratum, refid bytes, offset s) or None. At most SAMPLES requests
    leave the rate limit of that server (burst of 8 per address) unexhausted, and judge_offset fails on a KoD
    reply. fixed_limit replaces the offset limit of judge_offset."""
    samples, lost = take_samples(port, "::1", socket.AF_INET6, "::1")
    best = judge_offset(f"{what} IPv6", samples, lost, failures, fixed_limit)
    if best is None:
        return None
    data, offset, delay = best
    org = struct.unpack("!Q", data[24:32])[0]
    print(
        f"  {what} over IPv6: mode {data[0] & 7} stratum {data[1]} refid {data[12:16].hex()} li {data[0] >> 6} "
        f"offset {offset * 1e6:+.0f} us, round trip {delay * 1e6:.0f} us, {len(samples)} request(s)"
    )
    if data[0] & 7 != 4 or org != 0x0123456789ABCDEF:
        failures.append(f"{what}: bad IPv6 reply (mode {data[0] & 7}, origin {org:#x})")
    return data[1], data[12:16], offset


def raw_checks(port: int, failures: list[str]) -> None:
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.3", 0))  # a separate rate-limit bucket
    r = ask(s, port, request())
    if r is None:
        failures.append("no reply to a client request")
        return
    # more requests from another address (another rate-limit bucket) when this one was disturbed
    samples, lost = take_samples(
        port, "127.0.0.1", socket.AF_INET, "127.0.0.6", (r[0], r[1], r[2])
    )
    best = judge_offset("raw", samples, lost, failures)
    if best is None:
        return
    data, offset, delay = best
    li_vn_mode, stratum = data[0], data[1]
    refid = data[12:16]
    org, rec, xmt = struct.unpack("!QQQ", data[24:48])
    print(
        f"  raw request: mode {li_vn_mode & 7} stratum {stratum} refid {refid!r} li {li_vn_mode >> 6} "
        f"offset {offset * 1e6:+.0f} us, round trip {delay * 1e6:.0f} us, "
        f"t3-t2 {(to_unix(xmt) - to_unix(rec)) * 1e6:.0f} us"
    )
    if li_vn_mode & 7 != 4 or stratum != 3 or refid != b"LOCL" or li_vn_mode >> 6 != 0:
        failures.append(
            f"raw reply header (mode {li_vn_mode & 7}, stratum {stratum}, refid {refid!r})"
        )
    if org != 0x0123456789ABCDEF:
        failures.append("origin not echoed")
    for what, pkt in (
        ("mode 6", request(mode=6)),
        ("mode 1", request(mode=1)),
        ("47 bytes", request(size=47)),
        ("68 bytes", request(size=68)),
        ("version 5", request(version=5)),
    ):
        if ask(s, port, pkt, 0.3) is not None:
            failures.append(f"answered {what}")
    s.close()

    # The reply comes from the address the request was sent to (any 127/8 address is this host's), not from the
    # kernel's pick for the way back (127.0.0.1).
    d = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    d.bind(("127.0.0.4", 0))
    d.settimeout(0.5)
    d.sendto(request(), ("127.0.0.5", port))
    try:
        _, src = d.recvfrom(256)
        print(f"  request to 127.0.0.5: reply from {src[0]}")
        if src[0] != "127.0.0.5":
            failures.append(f"reply to a request for 127.0.0.5 came from {src[0]}")
    except TimeoutError:
        failures.append("no reply to a request for 127.0.0.5")
    d.close()

    r6 = v6_request(port, failures, "server")
    if r6 is not None and (r6[0] != 3 or r6[1] != b"LOCL"):
        failures.append(f"server over IPv6: stratum {r6[0]}, refid {r6[1]!r}")

    # The first requests up to the burst (8) are all answered. Each later one is answered with probability 1/4 (the
    # leak), and the first of the others gets the one KoD RATE of the interval. With 100 requests over the limit
    # the number answered is binomial (100, 1/4): fewer than 3 or more than 54 each has a probability below 5e-10,
    # so the test fails by chance with a probability below 1e-9. No KoD at all needs all 100 answered, 4^-100.
    burst, over = 8, 100
    b = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    b.bind(("127.0.0.2", 0))
    for _ in range(burst + over):
        b.sendto(request(), ("127.0.0.1", port))
    b.settimeout(0.5)
    replies = kods = 0
    try:
        while True:
            data, _ = b.recvfrom(256)
            if data[1] == 0 and data[12:16] == b"RATE":
                kods += 1
            else:
                replies += 1
    except TimeoutError:
        pass
    b.close()
    leaked = replies - burst
    print(
        f"  burst of {burst + over}: {replies} replies ({leaked} over the limit), {kods} KoD RATE"
    )
    if not 3 <= leaked <= 54 or kods != 1:
        failures.append(
            f"burst: {leaked} of {over} over the limit answered (expected 3 to 54), {kods} KoD (expected 1)"
        )


def info_checks(log: str, want_refid: bytes, now: float, failures: list[str]) -> None:
    """ntp_info's entities on the relay's client: the last state each one published (logged as 'name' >> state)."""
    last: dict[str, str] = {}
    for m in re.finditer(r"'(info [\w ]+)' >> (.*)", log):
        last[m[1]] = m[2].strip().strip("'")
    print(f"  ntp_info: {last}")

    def number(name: str) -> float:
        try:
            return float(last.get(name, "nan").split()[0])
        except (ValueError, IndexError):
            return float("nan")

    def expect(ok: bool, what: str) -> None:
        if not ok:
            failures.append(f"ntp_info: {what}")

    expect(number("info stratum") == 4, f"stratum {last.get('info stratum')}")
    want_id = f"{want_refid.hex().upper()} (::1)"
    expect(
        last.get("info reference id") == want_id,
        f"reference id {last.get('info reference id')!r} (expected {want_id!r})",
    )
    ref = last.get("info reference time", "")
    try:
        age = now - calendar.timegm(time.strptime(ref, "%Y-%m-%dT%H:%M:%SZ"))
    except ValueError:
        age = float("nan")
    expect(
        -2 <= age <= 60,
        f"reference time {ref!r} is {age:.0f} s before the end of the run",
    )
    expect(
        last.get("info leap status") == "Normal",
        f"leap status {last.get('info leap status')!r}",
    )
    expect(
        last.get("info server state") == "selected",
        f"server state {last.get('info server state')!r}",
    )
    expect(
        last.get("info server address") == "::1",
        f"server address {last.get('info server address')!r}",
    )
    expect(
        last.get("info server selected") == "ON",
        f"server selected {last.get('info server selected')!r}",
    )
    expect(
        number("info server stratum") == 3,
        f"server stratum {last.get('info server stratum')}",
    )
    expect(
        number("info server reach") > 0, f"server reach {last.get('info server reach')}"
    )
    # Times are in seconds.
    for name in (
        "info last offset",
        "info rms offset",
        "info server offset",
        "info server measured offset",
    ):
        expect(
            abs(number(name)) < 0.005,
            f"{name[5:]} {last.get(name)} (expected under 5 ms)",
        )
        if abs(number(name)) >= 0.005:
            ERRORS_US.append(abs(number(name)) * 1e6)
    expect(
        0 < number("info server error") < 0.05,
        f"server error {last.get('info server error')}",
    )
    expect(
        number("info server poll") == 4, f"server poll {last.get('info server poll')}"
    )
    expect(
        last.get("info server mode") == "server",
        f"server mode {last.get('info server mode')!r}",
    )
    octal = last.get("info server octal reach", "")
    expect(
        octal == f"{int(number('info server reach')):o}",
        f"octal reach {octal!r} against reach {last.get('info server reach')}",
    )
    # Root delay: our server serves its local clock (root delay 0), so this is the loopback round trip.
    expect(
        0 < number("info root delay") < 0.005,
        f"root delay {last.get('info root delay')}",
    )
    expect(
        8 <= number("info update interval") <= 130,
        f"update interval {last.get('info update interval')} (poll is 16 s, not every sample is an update)",
    )


def chrony_check(port: int, failures: list[str]) -> str:
    chronyd = find_chronyd()
    if not chronyd:
        return "chronyd: SKIPPED (not found; set CHRONYD)"
    with tempfile.TemporaryDirectory(prefix="ntp-srv-chrony-") as tmp:
        conf = Path(tmp) / "chrony.conf"
        conf.write_text(
            f"server 127.0.0.1 port {port} iburst minpoll 0 maxpoll 0\ncmdport 0\n"
            f"pidfile {tmp}/chronyd.pid\n"
        )
        user = os.environ.get("USER") or "nobody"
        r = subprocess.run(
            [chronyd, "-Q", "-U", "-u", user, "-f", str(conf), "-t", "20"],
            capture_output=True,
            text=True,
            timeout=40,
            check=False,
        )
    out = (r.stdout + r.stderr).strip()
    m = re.search(r"System clock wrong by (-?[\d.]+) seconds", out)
    if not m:
        failures.append(f"chronyd -Q gave no offset: {out[-300:]}")
        return "chronyd: no offset"
    if abs(float(m.group(1))) > 0.005:
        failures.append(f"chronyd offset {m.group(1)} s")
        ERRORS_US.append(abs(float(m.group(1))) * 1e6)
    return f"chronyd -Q: clock wrong by {m.group(1)} s"


def main() -> int:
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    ap.add_argument(
        "--steady-lines",
        type=int,
        default=8,
        help="status lines from 30 s on that both clients log before the run ends",
    )
    ap.add_argument("--port", type=int, default=11124)
    ap.add_argument("--relay-port", type=int, default=11125)
    ap.add_argument("--no-build", action="store_true")
    ap.add_argument(
        "--fake-offset",
        type=float,
        default=0.0,
        metavar="S",
        help="test of the test: add S seconds to the server timestamps the raw checks read (a real offset error)",
    )
    args = ap.parse_args()
    CLOCK_BIAS["s"] = args.fake_offset
    esphome = find_esphome()
    if not esphome:
        print("esphome not found (set ESPHOME)", file=sys.stderr)
        return 2
    if not args.no_build:
        if not build(esphome, SERVER_YAML, ["-s", "server_port", str(args.port)]):
            print("FAILED: server build")
            return 1
        if not build(esphome, CLIENT_YAML, ["-s", "ntp_port", str(args.port)]):
            print("FAILED: client build")
            return 1
        if not build(
            esphome,
            RELAY_YAML,
            [
                "-s",
                "upstream_port",
                str(args.port),
                "-s",
                "relay_port",
                str(args.relay_port),
            ],
        ):
            print("FAILED: relay build")
            return 1

    failures: list[str] = []
    trace = SystemClockTrace()
    with tempfile.TemporaryDirectory(prefix="ntp-server-") as tmp:
        slog, clog, rlog = (
            Path(tmp) / "server.log",
            Path(tmp) / "client.log",
            Path(tmp) / "relay.log",
        )
        server = Program(program("ntp-server-host-test"), slog)
        procs = [server]
        relay_reply = None
        end_time = time.time()
        try:
            if (
                wait_until(
                    "the server to answer",
                    lambda: ntp_answers("127.0.0.1", args.port),
                    15,
                )
                is None
            ):
                failures.append("the server never answered")
            client = Program(program("ntp-host-test"), clog)
            relay = Program(program("ntp-relay-host-test"), rlog)
            procs += [client, relay]
            raw_checks(args.port, failures)
            chrony_note = chrony_check(args.port, failures)
            lines = STEADY_FROM + args.steady_lines

            def enough() -> bool:
                relay_log = relay.log()
                return (
                    len(LINE.findall(client.log())) >= lines
                    and len(LINE.findall(relay_log)) >= lines
                    and re.search(r"'info update interval' >> '?[1-9]", relay_log)
                    is not None
                )

            wait_until(
                f"{lines} status lines from both clients and ntp_info's update interval",
                enough,
                lines * 5 + 30,
            )
            relay_reply = v6_request(args.relay_port, failures, "relay", RELAY_LIMIT)
            end_time = time.time()
        finally:
            trace.stop()
            for p in reversed(procs):
                p.stop()
        server_log, client_log, relay_log = (p.log() for p in procs)

    def client_stats(log: str):
        rows = [m.groupdict() for m in LINE.finditer(log)]
        for i, r in enumerate(rows):
            r["t"] = i * 5.0
        first = next((r["t"] for r in rows if r["state"] == "synced"), None)
        steady = [
            r
            for r in rows
            if r["t"] >= 30
            and r["state"] == "synced"
            and r["vs"] not in ("nan", "-nan")
        ]
        return (
            first,
            [float(r["vs"]) for r in steady],
            sorted({r["stratum"] for r in steady}),
        )

    first_synced, vs, strata = client_stats(client_log)
    r_first, r_vs, r_strata = client_stats(relay_log)
    stats = re.findall(
        r"NTP packets received (\d+), NTP packets dropped (\d+), .*?NTP replies (\d+), KoD replies (\d+)",
        server_log,
    )
    print(f"  {chrony_note}")
    print(
        f"  ntp client: first SYNCED at status line {first_synced} s; strata {strata}; "
        f"|model - system| p50 {pct(vs, 0.5):.1f} us, p95 {pct(vs, 0.95):.1f} us over {len(vs)} samples"
    )
    print(
        f"  IPv6 relay's client (::1): first SYNCED at status line {r_first} s; strata {r_strata}; "
        f"|model - system| p50 {pct(r_vs, 0.5):.1f} us, p95 {pct(r_vs, 0.95):.1f} us over {len(r_vs)} samples"
    )
    if stats:
        print(
            f"  server's last stats: requests {stats[-1][0]}, replies {stats[-1][2]}, KoD {stats[-1][3]}, "
            f"dropped {stats[-1][1]}"
        )
    if "Serving local (stratum 3)" not in server_log:
        failures.append("server never served the local clock")
    if first_synced is None or first_synced > 30:
        failures.append(f"client not SYNCED within 30 s ({first_synced})")
    if strata != ["4"]:
        failures.append(f"client strata {strata} (expected ['4'])")
    if not vs or pct(vs, 0.95) >= 1000:
        failures.append(f"client |model - system| p95 {pct(vs, 0.95):.1f} us")
        ERRORS_US.append(pct(vs, 0.95))
    if r_first is None or r_first > 30:
        failures.append(f"IPv6 relay's client not SYNCED within 30 s ({r_first})")
    if r_strata != ["4"]:
        failures.append(f"IPv6 relay's client strata {r_strata} (expected ['4'])")
    if not r_vs or pct(r_vs, 0.95) >= 1000:
        failures.append(
            f"IPv6 relay's client |model - system| p95 {pct(r_vs, 0.95):.1f} us"
        )
        ERRORS_US.append(pct(r_vs, 0.95))
    want_refid = hashlib.md5(ipaddress.IPv6Address("::1").packed).digest()[:4]
    if relay_reply is not None and (
        relay_reply[0] != 4 or relay_reply[1] != want_refid
    ):
        failures.append(
            f"relay reply: stratum {relay_reply[0]}, refid {relay_reply[1].hex()} "
            f"(expected 4, {want_refid.hex()})"
        )
    info_checks(relay_log, want_refid, end_time, failures)
    if failures:
        print(client_log[-1500:])
        print(relay_log[-1500:])
    moved = trace.wobble()
    result = verdict(failures, moved, max(ERRORS_US, default=0.0))
    if result == MOVED:
        # The reference here is this machine's system clock: when it jumped mid-run, every offset is off by
        # the jump and a failure says nothing about the code. Say so, and rerun.
        print(
            f"{MOVED}: the system clock moved by up to {moved / 1000:.1f} ms against the raw clock "
            f"during the run; the result is not valid, rerun. Would have failed: "
            + "; ".join(failures)
        )
    else:
        print(PASS if result == PASS else "FAIL: " + "; ".join(failures))
    return EXIT_CODE[result]


if __name__ == "__main__":
    sys.exit(main())
