#!/usr/bin/env python3
"""Checks that every place that names an ESPHome version agrees with the others.

    python3 tests/version_check.py [--root <tree>] [--esphome <ESPHome source checkout>]

Two kinds of version are named in the tree, and the check keeps them apart:

  - the tested release: the one the tests and the lint run against. It is written in full (year.month.patch)
    in tests/requirements.txt, ESPHOME_REF of the workflow, the header of tests/requirements-lint.txt, the clone
    command in the docstring of tests/lint.py and in docs/dev/testing.md, and the README of the ntp component.
    All of them must be the same release, and so must __version__ of the ESPHome source checkout when
    --esphome is given. The series (year.month) in .clang-format, tests/components/build.py, the README of the
    ntp component and docs/dev/design.md must be the first two numbers of it.
  - the minimum release: MIN_ESPHOME in components/ntp/__init__.py (a tuple), the message the README quotes, the
    message that tests/components/config_checks.py expects, and the short form (year.month) in the README. The
    tuple and the two messages are written in full and must be equal. The short form must be the first two
    numbers of the minimum.

The minimum must not be newer than the tested release, and the old release that config_checks.py refuses must
be older than the minimum. With --esphome, the pins of clang-format, ruff and pylint in
tests/requirements-lint.txt must be the pins in requirements_test.txt and requirements_dev.txt of that checkout.
A pattern must match at least once in its file, and every match is compared. A version followed by a suffix
(2026.12.1b1 or 2026.12.1-dev) matches nothing, so it is reported as not found.
Exits 1 and says which place disagrees, and at which precision it compared.
"""

from __future__ import annotations

import argparse
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parent.parent

Version = tuple[int, ...]
Found = list[tuple[str, Version]]

END = r"(?!-?\w|\.\d)"  # the version ends here: no suffix, no further number
FULL = rf"(\d{{4}}\.\d{{1,2}}\.\d+){END}"
SERIES = rf"(\d{{4}}\.\d{{1,2}}){END}"

# (file, pattern, what) for each place. The pattern captures the version in its first group.
TESTED = [
    ("tests/requirements.txt", rf"^esphome=={FULL}\s*$", "the esphome pin"),
    (".github/workflows/tests.yml", rf'^\s*ESPHOME_REF: "{FULL}"', "ESPHOME_REF"),
    ("tests/requirements-lint.txt", rf"ESPHome {FULL}.s pins", "the pins header"),
    ("tests/lint.py", rf"--branch {FULL}", "the clone command in the docstring"),
    ("docs/dev/testing.md", rf"--branch {FULL}", "the clone command"),
    ("components/ntp/README.md", rf"tested with {FULL}", "the tested release"),
]
TESTED_SERIES = [
    (
        ".clang-format",
        rf"esphome/esphome dev, {SERIES}",
        "the series of the copied settings",
    ),
    (
        "tests/components/build.py",
        rf"build_components_base.*\({SERIES}\)",
        "the series of the base files",
    ),
    (
        "components/ntp/README.md",
        rf"ESPHome {SERIES}.s default",
        "the series of the default",
    ),
    ("docs/dev/design.md", rf"{SERIES}.s default", "the series of the default"),
]
MINIMUM = [
    (
        "components/ntp/__init__.py",
        r"^MIN_ESPHOME = \((\d+, \d+, \d+)\)",
        "MIN_ESPHOME",
    ),
    (
        "components/ntp/README.md",
        rf"at least ESPHome version {FULL}",
        "the quoted message",
    ),
    (
        "tests/components/config_checks.py",
        rf'^OLD_ESPHOME_ERROR = ".*at least ESPHome version {FULL}"',
        "the expected message",
    ),
]
MINIMUM_SERIES = [
    ("components/ntp/README.md", rf"ESPHome {SERIES} or later", "the short minimum"),
]
OLD = [
    (
        "tests/components/config_checks.py",
        r'^OLD_ESPHOME = "(\d+\.\d+\.\d+)"',
        "OLD_ESPHOME",
    )
]
# Tools that ESPHome pins and requirements-lint.txt must pin the same.
PINNED = ("clang-format", "ruff", "pylint")
ESPHOME_PIN_FILES = ("requirements_test.txt", "requirements_dev.txt")


def parse(text: str) -> Version:
    return tuple(int(p) for p in text.split("."))


def show(v: Version) -> str:
    return ".".join(str(p) for p in v)


def collect(root: Path, places: list[tuple[str, str, str]], errors: list[str]) -> Found:
    """Every version that the first group of a pattern captures, one entry per match; an error for each place
    with none."""
    found: Found = []
    for path, pattern, what in places:
        text = (root / path).read_text(encoding="utf-8")
        matches = [m.group(1) for m in re.finditer(pattern, text, re.MULTILINE)]
        if not matches:
            errors.append(f"{path}: {what} not found (the check expects: {pattern})")
        found.extend((f"{path} ({what})", parse(m.replace(", ", "."))) for m in matches)
    return found


def differ(kind: str, precision: str, found: Found, errors: list[str]) -> None:
    if any(v != found[0][1] for _, v in found):
        listing = ", ".join(f"{p}: {show(v)}" for p, v in found)
        errors.append(f"the {kind} differs, compared at {precision}: {listing}")


def pins(path: Path) -> dict[str, str]:
    return dict(
        re.findall(
            r"^([A-Za-z0-9_.-]+)==(\S+)", path.read_text(encoding="utf-8"), re.MULTILINE
        )
    )


def check_pins(root: Path, esphome: Path, errors: list[str]) -> None:
    ours = pins(root / "tests/requirements-lint.txt")
    theirs: dict[str, str] = {}
    for name in ESPHOME_PIN_FILES:
        theirs.update(pins(esphome / name))
    for tool in PINNED:
        if tool not in ours or tool not in theirs:
            errors.append(
                f"{tool} is not pinned in both tests/requirements-lint.txt and ESPHome"
            )
        elif ours[tool] != theirs[tool]:
            errors.append(
                f"{tool}: tests/requirements-lint.txt pins {ours[tool]}, ESPHome pins {theirs[tool]}"
            )


def check(root: Path, esphome: Path | None = None) -> list[str]:
    errors: list[str] = []
    tested = collect(root, TESTED, errors)
    if esphome is not None:
        tested += collect(
            esphome,
            [("esphome/const.py", rf'^__version__ = "{FULL}"', "__version__")],
            errors,
        )
        check_pins(root, esphome, errors)
    minimum = collect(root, MINIMUM, errors)
    short_tested = collect(root, TESTED_SERIES, errors)
    short_minimum = collect(root, MINIMUM_SERIES, errors)
    old = collect(root, OLD, errors)

    for kind, found in (("tested release", tested), ("minimum release", minimum)):
        if found:
            differ(kind, "full precision (year.month.patch)", found, errors)
    ref_t = tested[0][1] if tested else None
    ref_m = minimum[0][1] if minimum else None
    for kind, shorts, ref in (
        ("tested release", short_tested, ref_t),
        ("minimum release", short_minimum, ref_m),
    ):
        for place, v in shorts:
            if ref is not None and ref[: len(v)] != v:
                errors.append(
                    f"{place}: {show(v)} is not the first {len(v)} numbers of the {kind} {show(ref)} "
                    "(compared at year.month)"
                )
    if ref_t is not None and ref_m is not None and ref_m > ref_t:
        errors.append(
            f"the minimum {show(ref_m)} is newer than the tested release {show(ref_t)}"
        )
    if old and ref_m is not None and old[0][1] >= ref_m:
        errors.append(
            f"OLD_ESPHOME {show(old[0][1])} in config_checks.py is not older than the minimum {show(ref_m)}"
        )
    return errors


def report(root: Path = ROOT, esphome: Path | None = None) -> bool:
    print("== esphome version places", flush=True)
    errors = check(root, esphome)
    for e in errors:
        print(f"  {e}")
    print(f"== esphome version places: {'FAILED' if errors else 'ok'}", flush=True)
    return not errors


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    ap.add_argument(
        "--root", type=Path, default=ROOT, help="the tree to check (default: this one)"
    )
    ap.add_argument(
        "--esphome",
        type=Path,
        help="ESPHome source checkout: also compare its version and tool pins",
    )
    args = ap.parse_args()
    return 0 if report(args.root, args.esphome) else 1


if __name__ == "__main__":
    sys.exit(main())
