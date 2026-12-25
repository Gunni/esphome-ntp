#!/usr/bin/env python3
"""Unit test of the ESPHome version check (version_check.check): fixtures in a temporary folder, one for the clean
case and one for each way the check fails; each must give exactly the expected errors.

    python3 tests/version_check_test.py

Needs no build. tests/lint.py runs it.
"""

from __future__ import annotations

from pathlib import Path
import sys
import tempfile

import version_check

TESTED = "2026.12.1"
MINIMUM = "2026.12.0"

FILES = {
    "tests/requirements.txt": f"esphome=={TESTED}\n",
    ".github/workflows/tests.yml": f'env:\n  ESPHOME_REF: "{TESTED}"\n',
    "tests/requirements-lint.txt": (
        f"# lint tools at ESPHome {TESTED}'s pins\n"
        "clang-format==1.0\nruff==2.0\npylint==3.0\nlizard==9.0\n"
    ),
    "tests/lint.py": f"git clone --depth 1 --branch {TESTED} https://example.org/esphome\n",
    "docs/dev/testing.md": f"git clone --depth 1 --branch {TESTED} https://example.org/esphome\n",
    "components/ntp/README.md": (
        f"- ESPHome 2026.12 or later, tested with {TESTED}, which stops with `at least ESPHome version {MINIMUM}`.\n"
        "- ESP-IDF 6.1, ESPHome 2026.12's default.\n"
    ),
    "components/ntp/__init__.py": "MIN_ESPHOME = (2026, 12, 0)\n",
    "tests/components/config_checks.py": (
        'OLD_ESPHOME = "2026.11.3"\n'
        f'OLD_ESPHOME_ERROR = "This component requires at least ESPHome version {MINIMUM}"\n'
    ),
    ".clang-format": "# ESPHome's .clang-format (esphome/esphome dev, 2026.12), copied.\n",
    "tests/components/build.py": "# ESPHome's build_components_base.<platform>.yaml (2026.12), without more.\n",
    "docs/dev/design.md": "ESPHome 2026.12's default (6.1.1) is.\n",
}
ESPHOME_FILES = {
    "esphome/const.py": f'__version__ = "{TESTED}"\n',
    "requirements_test.txt": "pylint==3.0\nruff==2.0  # synced\n",
    "requirements_dev.txt": "clang-format==1.0  # synced\n",
}


def run_case(
    changes: dict[str, tuple[str, str]],
    esphome: dict[str, tuple[str, str]] | None = None,
) -> list[str]:
    """CHANGES maps a file to (text to replace, its replacement); ESPHOME the same for the ESPHome checkout
    (None: no checkout)."""
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        for rel, text in FILES.items():
            old, new = changes.get(rel, ("", ""))
            path = root / "tree" / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text.replace(old, new) if old else text, encoding="utf-8")
        checkout = None
        if esphome is not None:
            checkout = root / "esphome"
            for rel, text in ESPHOME_FILES.items():
                old, new = esphome.get(rel, ("", ""))
                path = checkout / rel
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(
                    text.replace(old, new) if old else text, encoding="utf-8"
                )
        return version_check.check(root / "tree", checkout)


def main() -> int:
    cases = [
        ("clean", {}, None, []),
        ("clean with a checkout", {}, {}, []),
        (
            "tested release differs in one place",
            {"docs/dev/testing.md": (TESTED, "2026.12.2")},
            None,
            ["the tested release differs, compared at full precision"],
        ),
        (
            "tested release with a suffix",
            {"docs/dev/testing.md": (TESTED, TESTED + "b1")},
            None,
            ["docs/dev/testing.md: the clone command not found"],
        ),
        (
            "tested release with the suffix -dev",
            {"docs/dev/testing.md": (TESTED, TESTED + "-dev")},
            None,
            ["docs/dev/testing.md: the clone command not found"],
        ),
        (
            "second match differs",
            {
                "docs/dev/testing.md": (
                    TESTED + " https",
                    TESTED + " https\ngit clone --branch 2026.12.3 x",
                )
            },
            None,
            ["the tested release differs"],
        ),
        (
            "place not found",
            {"tests/lint.py": ("--branch", "--tag")},
            None,
            ["tests/lint.py: the clone command in the docstring not found"],
        ),
        (
            "minimum differs from its message",
            {"components/ntp/__init__.py": ("12, 0", "12, 1")},
            None,
            ["the minimum release differs, compared at full precision"],
        ),
        (
            "short minimum is another series",
            {"components/ntp/README.md": ("2026.12 or later", "2026.11 or later")},
            None,
            [
                "(the short minimum): 2026.11 is not the first 2 numbers of the minimum release 2026.12.0"
            ],
        ),
        (
            "series of the default is another",
            {"docs/dev/design.md": ("2026.12", "2026.11")},
            None,
            [
                "docs/dev/design.md (the series of the default): 2026.11 is not the first 2 numbers"
            ],
        ),
        (
            "series of the copied settings is another",
            {".clang-format": ("2026.12", "2027.1")},
            None,
            [
                ".clang-format (the series of the copied settings): 2027.1 is not the first 2 numbers"
            ],
        ),
        (
            "minimum newer than the tested release",
            {
                "components/ntp/__init__.py": ("12, 0", "12, 2"),
                "components/ntp/README.md": (MINIMUM, "2026.12.2"),
                "tests/components/config_checks.py": (MINIMUM, "2026.12.2"),
            },
            None,
            ["the minimum 2026.12.2 is newer than the tested release 2026.12.1"],
        ),
        (
            "old release not older than the minimum",
            {"tests/components/config_checks.py": ("2026.11.3", "2026.12.0")},
            None,
            [
                "OLD_ESPHOME 2026.12.0 in config_checks.py is not older than the minimum 2026.12.0"
            ],
        ),
        (
            "checkout has another version",
            {},
            {"esphome/const.py": (TESTED, "2026.12.2")},
            ["the tested release differs, compared at full precision"],
        ),
        (
            "ruff pin differs from the checkout",
            {},
            {"requirements_test.txt": ("ruff==2.0", "ruff==2.1")},
            ["ruff: tests/requirements-lint.txt pins 2.0, ESPHome pins 2.1"],
        ),
        (
            "clang-format pin missing in the checkout",
            {},
            {"requirements_dev.txt": ("clang-format==1.0", "clang-tidy==1.0")},
            ["clang-format is not pinned in both"],
        ),
        (
            "pylint pin missing in our file",
            {"tests/requirements-lint.txt": ("pylint==3.0", "pylint>=3")},
            {},
            ["pylint is not pinned in both"],
        ),
    ]
    # The places that no case above changes. Each is reported when the version in it is gone.
    for path, old, what in (
        ("tests/requirements.txt", TESTED, "the esphome pin"),
        (".github/workflows/tests.yml", TESTED, "ESPHOME_REF"),
        ("tests/requirements-lint.txt", TESTED, "the pins header"),
        ("components/ntp/README.md", f"tested with {TESTED}", "the tested release"),
        ("components/ntp/README.md", "2026.12's", "the series of the default"),
        ("tests/components/build.py", "2026.12", "the series of the base files"),
        ("components/ntp/README.md", f"version {MINIMUM}", "the quoted message"),
        ("tests/components/config_checks.py", MINIMUM, "the expected message"),
    ):
        want = [f"{path}: {what} not found"]
        cases.append((f"{path}: {what} gone", {path: (old, "none")}, None, want))
    bad = 0
    for what, changes, esphome, want in cases:
        errors = run_case(changes, esphome)
        ok = len(errors) == len(want) and all(any(w in e for e in errors) for w in want)
        bad += not ok
        print(f"  {what}: {len(errors)} error(s) {'ok' if ok else 'WRONG'}")
        if not ok:
            print(f"    wanted {want}, got {errors}")
    print("PASS" if not bad else f"FAIL: {bad} wrong")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
