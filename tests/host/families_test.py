#!/usr/bin/env python3
"""Host test of the compile-time address families (`network: enable_ipv4` / `enable_ipv6`, and our NTP_DISABLE_IPV4
define): for IPv4 only, dual stack and IPv6 only, our ntp_server (ntp-server-host.yaml) and our ntp client
(ntp-host.yaml) are built with those families. ESPHome's host platform refuses `enable_ipv4: false` (like ESP-IDF's
ethernet and wifi), so the IPv6-only variant keeps ESPHome's IPv4 on and turns ours off with the build flag
`-DNTP_DISABLE_IPV4` (`esphome: build_flags:`): the host's lwIP-free sockets still have IPv4, but our code opens no
IPv4 socket.

  python3 tests/host/families_test.py              build the six programs, run until every client syncs (~20 s), check
  python3 tests/host/families_test.py --no-build

Everything is on loopback (127.0.0.1 and ::1), unprivileged, ports 11127-11129. ESPHome comes from $ESPHOME, the
repo's .venv, or PATH.

Checks, per variant:
  - the server answers a raw request over each family it was built with, and not over the other one;
  - the client (over 127.0.0.1 for IPv4 only, ::1 for IPv6 only and for dual stack) is SYNCED within 30 s.
"""

from __future__ import annotations

import argparse
from pathlib import Path
import re
import subprocess
import sys
import tempfile

from hostlib import Program, find_esphome, ntp_answers, program, wait_until

HERE = Path(__file__).resolve().parent
SERVER_YAML = HERE / "ntp-server-host.yaml"
CLIENT_YAML = HERE / "ntp-host.yaml"
# model-system.yaml's line, every 5 s (not the component's status line)
STATE = re.compile(r"state=(\w+) .*?model-system=")

# variant -> (our ipv4, our ipv6, the client's server address, port); ESPHome's enable_ipv4 stays true throughout
VARIANTS = {
    "v4": (True, False, "127.0.0.1", 11127),
    "dual": (True, True, "::1", 11129),
    "v6": (False, True, "::1", 11128),
}


def build(esphome: str, yaml: Path, subst: dict[str, str]) -> bool:
    args = [a for k, v in subst.items() for a in ("-s", k, v)]
    print(f"+ esphome {' '.join(args)} compile {yaml.name}", flush=True)
    r = subprocess.run(
        [esphome, *args, "compile", str(yaml)],
        cwd=HERE,
        capture_output=True,
        text=True,
        check=False,
    )
    if r.returncode != 0:
        print(r.stdout[-4000:], r.stderr[-4000:])
    return r.returncode == 0


def main() -> int:
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    ap.add_argument(
        "--timeout",
        type=int,
        default=40,
        help="the most it waits for the clients to sync",
    )
    ap.add_argument("--no-build", action="store_true")
    args = ap.parse_args()
    esphome = find_esphome()
    if not esphome:
        print("esphome not found (set ESPHOME)", file=sys.stderr)
        return 2
    b = lambda v: "true" if v else "false"  # noqa: E731
    if not args.no_build:
        for name, (v4, v6, addr, port) in VARIANTS.items():
            ok = build(
                esphome,
                SERVER_YAML,
                {
                    "name_suffix": f"-{name}",
                    "enable_ipv4": "true",
                    **({} if v4 else {"build_flags": "-DNTP_DISABLE_IPV4"}),
                    "enable_ipv6": b(v6),
                    "server_port": str(port),
                },
            )
            ok = ok and build(
                esphome,
                CLIENT_YAML,
                {
                    "name_suffix": f"-{name}",
                    "enable_ipv4": "true",
                    **({} if v4 else {"build_flags": "-DNTP_DISABLE_IPV4"}),
                    "enable_ipv6": b(v6),
                    "ntp_server": addr,
                    "ntp_port": str(port),
                },
            )
            if not ok:
                print(f"FAILED: {name} build")
                return 1

    failures: list[str] = []
    procs: dict[str, Program] = {}
    with tempfile.TemporaryDirectory(prefix="ntp-families-") as tmp:
        try:
            for name, (v4, _v6, _, port) in VARIANTS.items():
                procs[f"server-{name}"] = Program(
                    program(f"ntp-server-host-test-{name}"),
                    Path(tmp) / f"server-{name}.log",
                )
                # Up once it answers over a family it was built with.
                host = "127.0.0.1" if v4 else "::1"
                wait_until(
                    f"the {name} server to answer",
                    lambda h=host, p=port: ntp_answers(h, p),
                    15,
                )
                procs[f"client-{name}"] = Program(
                    program(f"ntp-host-test-{name}"), Path(tmp) / f"client-{name}.log"
                )
            for name, (v4, v6, _, port) in VARIANTS.items():
                got4, got6 = ntp_answers("127.0.0.1", port), ntp_answers("::1", port)
                print(
                    f"  {name} server: IPv4 {'answered' if got4 else 'no reply'}, "
                    f"IPv6 {'answered' if got6 else 'no reply'}"
                )
                if (got4, got6) != (v4, v6):
                    failures.append(
                        f"{name} server: replies over IPv4/IPv6 {got4}/{got6}, built {v4}/{v6}"
                    )
            wait_until(
                "every client SYNCED",
                lambda: all(
                    "synced" in STATE.findall(procs[f"client-{n}"].log())
                    for n in VARIANTS
                ),
                args.timeout,
            )
        finally:
            texts = {k: p.stop() for k, p in procs.items()}

    for name, (_, _, addr, _) in VARIANTS.items():
        states = STATE.findall(texts[f"client-{name}"])
        first = next((i * 5 for i, s in enumerate(states) if s == "synced"), None)
        print(
            f"  {name} client over {addr}: first SYNCED at status line {first} s ({len(states)} lines)"
        )
        if first is None or first > 30:
            failures.append(f"{name} client not SYNCED within 30 s")
            print(texts[f"client-{name}"][-1500:])
    print("PASS" if not failures else "FAIL: " + "; ".join(failures))
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
