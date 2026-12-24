#!/usr/bin/env python3
"""Build and run the glue tests: NTPClient (the ESPHome side of the ntp component) on a fake transport and clock.

  python3 tests/glue/run.py              build (ESPHome host platform) and run
  python3 tests/glue/run.py --no-build   run the last build

ntp-glue-test.yaml builds the component with the host platform under ASan + UBSan, with test_ntp_client.cpp's fake
transport and raw clock (NTP_TEST_TRANSPORT) and main.cpp, which runs the test cases instead of the main loop. No
network, no real time: a test's half hour takes a moment. ESPHome comes from $ESPHOME, the nearest .venv, or PATH.
"""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import re
import subprocess
import sys

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "host"))
from hostlib import find_esphome  # noqa: E402

YAML = HERE / "ntp-glue-test.yaml"
NAME = "ntp-glue-test"
SIM_RUN = HERE.parent / "clknetsim" / "run.py"


def check_build_time_pin() -> str | None:
    """The glue config pins the build time to SIM_BUILD_TIME of tests/clknetsim/run.py: an error text if it differs."""
    sim = re.search(r"^SIM_BUILD_TIME = (\d+)$", SIM_RUN.read_text(), re.MULTILINE)
    glue = re.search(r"-DNTP_SIM_BUILD_TIME_UNIX_S=(\d+)", YAML.read_text())
    if not sim or not glue:
        return (
            "build time pin not found in tests/clknetsim/run.py or ntp-glue-test.yaml"
        )
    if sim.group(1) != glue.group(1):
        return (
            f"NTP_SIM_BUILD_TIME_UNIX_S is {glue.group(1)} in ntp-glue-test.yaml"
            f" but SIM_BUILD_TIME is {sim.group(1)} in tests/clknetsim/run.py"
        )
    return None


def main() -> int:
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    ap.add_argument("--no-build", action="store_true", help="run the last build")
    args = ap.parse_args()

    err = check_build_time_pin()
    if err:
        print(f"FAILED: {err}")
        return 1

    if not args.no_build:
        esphome = find_esphome()
        if not esphome:
            print("esphome not found (set ESPHOME)", file=sys.stderr)
            return 2
        print(f"+ {esphome} compile {YAML.name}", flush=True)
        r = subprocess.run(
            [esphome, "compile", str(YAML)],
            cwd=HERE,
            capture_output=True,
            text=True,
            check=False,
        )
        if r.returncode != 0:
            print(r.stdout[-6000:], r.stderr[-4000:])
            print("FAILED: build")
            return 1
    program = HERE / ".esphome" / "build" / NAME / ".pioenvs" / NAME / "program"
    env = dict(
        os.environ, ASAN_OPTIONS="detect_leaks=0"
    )  # App and the logger are never torn down
    return subprocess.call([str(program)], cwd=HERE, env=env)


if __name__ == "__main__":
    sys.exit(main())
