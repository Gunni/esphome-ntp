"""What the host tests share: finding ESPHome, running a build's program with its log, and waiting on events.

The tests wait for what they check (a log line, a state, a server that answers), each with a deadline that is the
test's limit, never for a fixed time.
"""

from __future__ import annotations

from collections.abc import Callable
import os
from pathlib import Path
import re
import shutil
import signal
import socket
import statistics
import struct
import subprocess
import threading
import time

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]
ANSI = re.compile(r"\x1b\[[0-9;]*m")


def find_esphome() -> str | None:
    """$ESPHOME, else the nearest .venv/bin/esphome up the tree, else PATH."""
    if env := os.environ.get("ESPHOME"):
        return env
    for parent in [REPO, *REPO.parents]:
        if (cand := parent / ".venv" / "bin" / "esphome").is_file():
            return str(cand)
    return shutil.which("esphome")


def find_chronyd() -> str | None:
    """$CHRONYD, else chronyd on PATH."""
    return os.environ.get("CHRONYD") or shutil.which("chronyd")


def program(name: str) -> Path:
    """The host build's program of the node `name`."""
    return HERE / ".esphome" / "build" / name / ".pioenvs" / name / "program"


PASS, FAIL, MOVED = "PASS", "FAIL", "HOST CLOCK MOVED"
EXIT_CODE = {PASS: 0, FAIL: 1, MOVED: 3}


def verdict(failures: list[str], moved_us: float, error_us: float) -> str:
    """PASS without failures. With failures: MOVED when the host's system clock (the tests' reference) moved
    off its course (see SystemClockTrace.wobble) by at least half of error_us, the worst offset a check
    failed on (0 when none did), so the move could explain it; else FAIL."""
    if not failures:
        return PASS
    return MOVED if error_us > 0 and moved_us >= error_us / 2 else FAIL


def wait_until(
    what: str, cond: Callable[[], bool], timeout: float, poll: float = 0.2
) -> float | None:
    """Seconds until cond() held (checked every `poll` s), or None after `timeout` s (and says so)."""
    start = time.monotonic()
    while True:
        if cond():
            return time.monotonic() - start
        if time.monotonic() - start >= timeout:
            print(
                f"    timed out after {timeout:.0f} s waiting for: {what}", flush=True
            )
            return None
        time.sleep(poll)


class Program:
    """One run of a program, its output in a log file."""

    def __init__(self, argv: list[str] | str | Path, log_path: Path) -> None:
        self.path = log_path
        if not isinstance(argv, list):
            argv = [str(argv)]
        with log_path.open("w", encoding="utf-8") as out:
            self.proc = subprocess.Popen(argv, stdout=out, stderr=subprocess.STDOUT)
        self.started = time.monotonic()

    def log(self) -> str:
        return ANSI.sub("", self.path.read_text(encoding="utf-8", errors="replace"))

    def running(self) -> bool:
        return self.proc.poll() is None

    def wait(
        self, what: str, cond: Callable[[str], bool], timeout: float
    ) -> float | None:
        """Seconds until cond(log) held, or None on the timeout or when the program ended first."""
        t = wait_until(what, lambda: cond(self.log()) or not self.running(), timeout)
        if t is not None and not cond(self.log()):
            print(f"    {self.path.name}: the program ended while waiting for: {what}")
            return None
        return t

    def stop(self, sig: int = signal.SIGINT) -> str:
        if self.running():
            self.proc.send_signal(sig)
            try:
                self.proc.wait(5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        return self.log()


def ntp_answers(host: str, port: int, timeout: float = 0.5) -> bool:
    """Whether an NTP server answers a client request on host:port (mode 4, our origin echoed)."""
    fam = socket.AF_INET6 if ":" in host else socket.AF_INET
    pkt = bytearray(48)
    pkt[0] = (4 << 3) | 3
    pkt[40:48] = struct.pack("!Q", 0x0123456789ABCDEF)
    with socket.socket(fam, socket.SOCK_DGRAM) as s:
        s.settimeout(timeout)
        try:
            s.sendto(bytes(pkt), (host, port))
            data, _ = s.recvfrom(256)
        except (
            OSError
        ):  # timeout, or ICMP port unreachable (nothing bound on that family)
            return False
    return len(data) >= 48 and data[0] & 7 == 4 and data[24:32] == bytes(pkt[40:48])


def start_chronyd(
    chronyd: str, conf: Path, log_path: Path, port: int | None, timeout: float = 15
) -> Program | None:
    """Start chronyd -d -x, unprivileged, as a server; return once it answers on port (None if not)."""
    user = os.environ.get("USER") or "nobody"
    p = Program([chronyd, "-d", "-x", "-U", "-u", user, "-f", str(conf)], log_path)
    if port is None:
        return p
    if (
        wait_until(
            "chronyd to answer",
            lambda: ntp_answers("127.0.0.1", port) or not p.running(),
            timeout,
        )
        is None
        or not p.running()
    ):
        print(p.stop()[-1000:])
        return None
    return p


def course_deviation(samples: list[tuple[float, float]]) -> float:
    """samples: (raw clock s, system - raw us). The range (us) of system - raw around the straight line fitted to
    them: a steady frequency difference (chronyd's few tens of ppm) is the line and counts for nothing; a step
    or a slew shows as its size, a quiet clock as a few us."""
    if len(samples) < 3:
        return 0.0
    mt = statistics.fmean(t for t, _ in samples)
    md = statistics.fmean(d for _, d in samples)
    var = sum((t - mt) ** 2 for t, _ in samples)
    slope = sum((t - mt) * (d - md) for t, d in samples) / var if var else 0.0
    res = [d - (md + slope * (t - mt)) for t, d in samples]
    return max(res) - min(res)


class SystemClockTrace:
    """system clock - CLOCK_MONOTONIC_RAW (us) every 0.1 s, in a thread: how this machine steers its system clock."""

    def __init__(self) -> None:
        self.samples: list[tuple[float, float]] = []  # (raw clock s, system - raw us)
        self._stop = threading.Event()
        self._thread = threading.Thread(target=self._run, daemon=True)
        self._thread.start()

    @staticmethod
    def now() -> float:
        return time.clock_gettime_ns(time.CLOCK_MONOTONIC_RAW) / 1e9

    def _run(self) -> None:
        while not self._stop.is_set():
            # The narrowest of a few raw-system-raw reads: a thread preempted between two reads would put the
            # system clock tens of us off the raw clock's midpoint.
            best = None
            for _ in range(5):
                r1 = time.clock_gettime_ns(time.CLOCK_MONOTONIC_RAW)
                sys_ns = time.clock_gettime_ns(time.CLOCK_REALTIME)
                r2 = time.clock_gettime_ns(time.CLOCK_MONOTONIC_RAW)
                if best is None or r2 - r1 < best[1] - best[0]:
                    best = (r1, r2, sys_ns)
            r1, r2, sys_ns = best
            mid = (r1 + r2) // 2
            self.samples.append((mid / 1e9, (sys_ns - mid) / 1000.0))
            self._stop.wait(0.1)

    def stop(self) -> None:
        self._stop.set()
        self._thread.join()

    def moved_off_course(self, fit_from: float, fit_to: float) -> tuple[float, float]:
        """The line through the samples in [fit_from, fit_to] (the system clock's course against the raw clock),
        then (the worst distance from it of the samples after fit_to, the worst residual inside), us."""
        fit = [(t - fit_to, d) for t, d in self.samples if fit_from <= t <= fit_to]
        after = [(t - fit_to, d) for t, d in self.samples if t > fit_to]
        if len(fit) < 2 or not after:
            return float("nan"), float("nan")
        mt = statistics.fmean(t for t, _ in fit)
        md = statistics.fmean(d for _, d in fit)
        slope = sum((t - mt) * (d - md) for t, d in fit) / sum(
            (t - mt) ** 2 for t, _ in fit
        )

        def off(t: float, d: float) -> float:
            return abs(d - (md + slope * (t - mt)))

        return max(off(t, d) for t, d in after), max(off(t, d) for t, d in fit)

    def wobble(self, since: float = 0.0) -> float:
        """How far (us) this machine moved its system clock off a steady course during the run, see
        course_deviation, over the samples taken at raw clock `since` or later."""
        return course_deviation([(t, d) for t, d in self.samples if t >= since])
