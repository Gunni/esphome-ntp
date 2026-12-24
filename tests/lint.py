#!/usr/bin/env python3
"""ESPHome's lint on this library, the way upstream runs it on a pull request.

    python3 tests/lint.py --esphome <ESPHome source checkout>

Runs, and fails if any of them fails:
  - clang-format (ESPHome's pin) with `.clang-format`, on every C/C++ file under components/ and tests/;
    `.clang-format` must match the checkout's;
  - ruff check and ruff format --check (ESPHome's pin and pyproject.toml), on the components and on the
    Python under tests/;
  - pylint (ESPHome's pin and settings) on the components;
  - script/ci-custom.py, ESPHome's checks, on the components;
  - the unit tests of the verdicts of the test scripts (tests/host/verdict_test.py, tests/run_test.py,
    tests/clknetsim/baseline_gate_test.py);
  - clang's thread-safety analysis: the host build (tests/CMakeLists.txt) with clang++, where -Wthread-safety is
    an error, and tests/thread_safety/must_fail.cpp, whose cases must each fail to build (needs clang++ on PATH),
    and the device files that take the locks, from an ESP32-C3 build with ESPHome (tests/thread_safety_device.py,
    which needs the ESP-IDF toolchain that ESPHome downloads);
  - the complexity, duplication and dead-code report (tests/complexity.py: lizard and cppcheck), on components/ and
    tests/core/, with its limits per directory (complexity.py's LIMITS; --report-only turns them off);
  - the licence self-check (tests/licence_check.py): fails when the hits in our files differ from the accepted ones;
  - the compile matrix check (tests/matrix_check.py): every compile test is in the workflow matrix and the reverse
    (tests/matrix_check_test.py checks that check);
  - the ESPHome version check (tests/version_check.py): fails when the places that name an ESPHome version, or the
    lint tool pins, disagree with each other or with the ESPHome checkout (tests/version_check_test.py tests it).

The components are checked in a scratch copy of the ESPHome tree, under esphome/components/<name>/, where a
pull request would put them, so ESPHome's settings apply to them exactly as to ESPHome's code. The checkout
should be the version tests/requirements.txt pins (`git clone --depth 1 --branch 2026.12.1
https://github.com/esphome/esphome`); the tools are pinned in tests/requirements-lint.txt.
Not run here: clang-tidy, which needs ESPHome's PlatformIO build of each file.
"""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

import complexity
import licence_check
import matrix_check
import thread_safety_device
import version_check

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
COMPONENTS = sorted(
    p.name for p in (ROOT / "components").iterdir() if (p / "__init__.py").is_file()
)
CPP_SUFFIXES = {".h", ".c", ".cpp", ".tcc"}


def run(name: str, cmd: list[str], cwd: Path) -> bool:
    print(f"== {name}", flush=True)
    ok = subprocess.run(cmd, cwd=cwd, check=False).returncode == 0
    print(f"== {name}: {'ok' if ok else 'FAILED'}", flush=True)
    return ok


def thread_safety() -> bool:
    """The host build with clang (-Wthread-safety as an error), then each must_fail.cpp case: it must not build."""
    clang = shutil.which("clang++")
    if clang is None:
        print("== thread-safety: FAILED (clang++ not found on PATH)", flush=True)
        return False
    build = ROOT / "build" / "thread-safety"
    gen = ["-G", "Ninja"] if shutil.which("ninja") else []
    configure = ["cmake", "-S", "tests", "-B", str(build), *gen]
    configure.append(f"-DCMAKE_CXX_COMPILER={clang}")
    if not (
        run("thread-safety: configure (clang++)", configure, ROOT)
        and run(
            "thread-safety: host build (clang++)",
            ["cmake", "--build", str(build), "--parallel"],
            ROOT,
        )
    ):
        return False
    source = HERE / "thread_safety" / "must_fail.cpp"
    cases = {0: None}
    for m in re.finditer(r"// CASE (\d+) expect: (.*)", source.read_text()):
        cases[int(m[1])] = m[2].strip()
    ok = True
    for case, expect in sorted(cases.items()):
        cmd = [clang, "-std=c++17", "-fsyntax-only", "-Wthread-safety", "-Werror"]
        cmd += [f"-DCASE={case}", "-I", str(build / "include_root"), str(source)]
        r = subprocess.run(cmd, capture_output=True, text=True, check=False)
        good = (
            r.returncode == 0
            if expect is None
            else r.returncode != 0 and expect in r.stderr
        )
        print(
            f"== thread-safety: must_fail.cpp case {case}: "
            + ("ok" if good else "FAILED"),
            flush=True,
        )
        if not good:
            print(r.stderr[-3000:], flush=True)
        ok = ok and good
    return ok


def strip_comments(text: str) -> list[str]:
    return [
        line
        for line in text.splitlines()
        if line.strip() and not line.lstrip().startswith("#")
    ]


def scratch_tree(esphome: Path, dest: Path) -> None:
    """Copy what ESPHome's checks read, then put our components where upstream would have them."""
    ignore = shutil.ignore_patterns("__pycache__", "*.pyc")
    shutil.copytree(esphome / "esphome", dest / "esphome", ignore=ignore)
    shutil.copytree(esphome / "script", dest / "script", ignore=ignore)
    for name in ("pyproject.toml", ".clang-format", "CODEOWNERS"):
        shutil.copy2(esphome / name, dest / name)
    for name in COMPONENTS:
        target = dest / "esphome" / "components" / name
        shutil.rmtree(target, ignore_errors=True)
        shutil.copytree(ROOT / "components" / name, target, ignore=ignore)
    # ci-custom.py checks the files git tracks: track only ours.
    git = ["git", "-c", "init.defaultBranch=main", "-c", "advice.addEmbeddedRepo=false"]
    subprocess.run([*git, "init", "-q"], cwd=dest, check=True)
    subprocess.run(
        [*git, "add", "--", *(f"esphome/components/{name}" for name in COMPONENTS)],
        cwd=dest,
        check=True,
    )


def main() -> int:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument(
        "--esphome",
        type=Path,
        default=os.environ.get("ESPHOME_SRC"),
        help="ESPHome source checkout (default: $ESPHOME_SRC)",
    )
    complexity.add_arguments(parser)
    args = parser.parse_args()
    if args.esphome is None or not (args.esphome / "script" / "ci-custom.py").is_file():
        parser.error("--esphome (or ESPHOME_SRC) must be an ESPHome source checkout")
    esphome = args.esphome.resolve()

    results: list[bool] = []
    ours = strip_comments((ROOT / ".clang-format").read_text(encoding="utf-8"))
    theirs = strip_comments((esphome / ".clang-format").read_text(encoding="utf-8"))
    same = ours == theirs
    print(
        f"== .clang-format matches ESPHome's: {'ok' if same else 'FAILED'}", flush=True
    )
    results.append(same)

    # The files git tracks: build output under tests/ (ESPHome's generated sources) is not ours.
    tracked = subprocess.run(
        ["git", "ls-files", "--", "components", "tests"],
        cwd=ROOT,
        capture_output=True,
        text=True,
        check=True,
    ).stdout.splitlines()
    cpp = sorted(f for f in tracked if Path(f).suffix in CPP_SUFFIXES)
    results.append(
        run(
            "clang-format",
            ["clang-format", "--dry-run", "--Werror", "--style=file", *cpp],
            ROOT,
        )
    )

    config = str(esphome / "pyproject.toml")
    results.append(
        run("ruff check (tests)", ["ruff", "check", "--config", config, "tests"], ROOT)
    )
    results.append(
        run(
            "ruff format (tests)",
            ["ruff", "format", "--check", "--config", config, "tests"],
            ROOT,
        )
    )

    with tempfile.TemporaryDirectory(prefix="esphome-ntp-lint-") as tmp:
        tree = Path(tmp)
        scratch_tree(esphome, tree)
        ours_py = [f"esphome/components/{name}" for name in COMPONENTS]
        results.append(
            run("ruff check (components)", ["ruff", "check", *ours_py], tree)
        )
        results.append(
            run(
                "ruff format (components)",
                ["ruff", "format", "--check", *ours_py],
                tree,
            )
        )
        results.append(
            run("pylint (components)", [sys.executable, "-m", "pylint", *ours_py], tree)
        )
        pattern = "^esphome/components/(" + "|".join(COMPONENTS) + ")/"
        results.append(
            run("ci-custom", [sys.executable, "script/ci-custom.py", pattern], tree)
        )

    results.append(
        run(
            "host test verdict (unit)",
            [sys.executable, "tests/host/verdict_test.py"],
            ROOT,
        )
    )
    results.append(
        run(
            "run.py verdict (unit)",
            [sys.executable, "tests/run_test.py"],
            ROOT,
        )
    )
    results.append(
        run(
            "gate verdicts (unit)",
            [sys.executable, "tests/clknetsim/baseline_gate_test.py"],
            ROOT,
        )
    )
    results.append(thread_safety())
    results.append(
        run(
            "thread-safety device (unit)",
            [sys.executable, "tests/thread_safety_device_test.py"],
            ROOT,
        )
    )
    results.append(thread_safety_device.report())
    results.append(complexity.report(args))
    results.append(licence_check.report())
    results.append(matrix_check.report())
    results.append(
        run(
            "compile matrix check (unit)",
            [sys.executable, "tests/matrix_check_test.py"],
            ROOT,
        )
    )
    results.append(version_check.report(esphome=esphome))
    results.append(
        run(
            "ESPHome version check (unit)",
            [sys.executable, "tests/version_check_test.py"],
            ROOT,
        )
    )

    print("ALL PASSED" if all(results) else "FAILED", flush=True)
    return 0 if all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
