#!/usr/bin/env python3
"""Compile (or only validate) the component tests, laid out as in ESPHome's tests/components/.

  python3 tests/components/build.py                   every test, every platform
  python3 tests/components/build.py -c ntp -t host     one component, one platform
  python3 tests/components/build.py --config-only      `esphome config` instead of compile
  python3 tests/components/build.py -c ntp_server -s ipv6 false   a substitution

ESPHome's script/test_build_components wraps each tests/components/<component>/test[-<variant>].<platform>.yaml
in tests/test_build_components/build_components_base.<platform>.yaml. This does the same with a copy of those
bases plus `external_components` pointing at this library, so the test files themselves stay exactly as they
would be upstream. The wrappers go to build/component-tests/ (gitignored).

ESPHOME: the esphome executable (default: the nearest .venv/bin/esphome above this library, else PATH).
"""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
PROJECT = HERE.parent.parent
COMPONENTS = PROJECT / "components"
OUT = PROJECT / "build" / "component-tests"

# ESPHome's build_components_base.<platform>.yaml (2026.12), without the grouped-build partition table.
BASES = {
    "esp32-idf": "esp32:\n  board: esp32-pico-devkitm-2\n  framework:\n    type: esp-idf\n",
    "esp32-c3-idf": "esp32:\n  board: lolin_c3_mini\n  framework:\n    type: esp-idf\n",
    "esp32-p4-idf": "esp32:\n  board: esp32-p4-evboard\n  framework:\n    type: esp-idf\n",
    "host": 'host:\n  mac_address: "62:23:45:AF:B3:DD"\n',
}
SHORT = {"esp32-idf": "e32", "esp32-c3-idf": "c3", "esp32-p4-idf": "p4", "host": "host"}
TEST_RE = re.compile(
    r"^test(?:-(?P<variant>[a-z0-9-]+))?\.(?P<platform>[a-z0-9-]+)\.yaml$"
)


def esphome_cmd() -> str:
    if env := os.environ.get("ESPHOME"):
        return env
    for parent in PROJECT.parents:  # a shared .venv in a parent folder
        for venv in (
            parent / ".venv" / "bin" / "esphome",
            parent / ".venv" / "Scripts" / "esphome.exe",  # Windows
        ):
            if venv.exists():
                return str(venv)
    return shutil.which("esphome") or "esphome"


def wrapper(component: str, variant: str | None, platform: str, test: Path) -> Path:
    name = "-".join(
        p for p in (component.replace("_", "-"), variant, SHORT[platform]) if p
    )
    text = (
        f"esphome:\n  name: {name}\n\n{BASES[platform]}\nlogger:\n  level: VERY_VERBOSE\n\n"
        "external_components:\n  - source:\n      type: local\n"
        f"      path: {COMPONENTS}\n    components: [ntp, ntp_server, gps_pps, ntp_info]\n\n"
        f"packages:\n  component_under_test: !include {test}\n"
    )
    OUT.mkdir(parents=True, exist_ok=True)
    path = OUT / f"{name}.yaml"
    path.write_text(text, encoding="utf-8")
    return path


def find_tests(
    tests_dir: Path, components: list[str] | None = None
) -> tuple[list[tuple[str, str | None, str, Path]], list[Path]]:
    """The YAML files in the component folders of tests_dir, or only in the folders of components, as two lists: the
    tests as (component, variant, platform, path), and the files that are no test build.py can run, because the name
    does not fit TEST_RE or the platform is not in BASES. common*.yaml holds shared config and is in neither."""
    tests, unknown = [], []
    for path in sorted([*tests_dir.glob("*/*.yaml"), *tests_dir.glob("*/*.yml")]):
        component = path.parent.name
        if path.name.startswith("common") or (
            components and component not in components
        ):
            continue
        m = TEST_RE.match(path.name)
        if m is None or m["platform"] not in BASES:
            unknown.append(path)
        else:
            tests.append((component, m["variant"], m["platform"], path))
    return tests, unknown


def main() -> int:
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    ap.add_argument(
        "-c", "--component", action="append", help="component(s) to test (default: all)"
    )
    ap.add_argument(
        "-t",
        "--target",
        action="append",
        help="platform(s), e.g. esp32-idf, host (default: all)",
    )
    ap.add_argument(
        "--config-only",
        action="store_true",
        help="run `esphome config` instead of compile",
    )
    ap.add_argument(
        "-s",
        "--substitution",
        nargs=2,
        action="append",
        default=[],
        metavar=("KEY", "VALUE"),
    )
    args = ap.parse_args()

    found, unknown = find_tests(HERE, args.component)
    for path in unknown:
        print(
            f"{path.relative_to(PROJECT)}: not a test of a known platform",
            file=sys.stderr,
        )
    if unknown:
        return 2
    tests = [t for t in found if not args.target or t[2] in args.target]
    if not tests:
        print("no tests selected", file=sys.stderr)
        return 2

    subs = [a for k, v in args.substitution for a in ("-s", k, v)]
    failed = []
    for component, variant, platform, test in tests:
        conf = wrapper(component, variant, platform, test)
        cmd = [
            esphome_cmd(),
            *subs,
            "config" if args.config_only else "compile",
            str(conf),
        ]
        print(f"=== {test.relative_to(PROJECT)}", flush=True)
        result = subprocess.run(
            cmd, stdout=subprocess.DEVNULL if args.config_only else None, check=False
        )
        if result.returncode != 0:
            failed.append(test.relative_to(PROJECT))
    for test in failed:
        print(f"FAILED: {test}")
    print(f"{len(tests) - len(failed)} of {len(tests)} passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
