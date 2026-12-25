#!/usr/bin/env python3
"""Checks that the compile tests on disk and the compile matrix of the workflow list the same things.

    python3 tests/matrix_check.py

Fails when
  - a YAML file under tests/components/<component>/ is neither a test, test[-variant].<platform>.yaml with a
    platform that tests/components/build.py knows, nor shared config, common*.yaml (build.py refuses it as well);
  - a test file is selected by no entry of the compile matrix in .github/workflows/tests.yml (its component and
    platform are not both covered), so CI would never compile it;
  - an entry of the matrix selects no test file;
  - an entry names a component (-c, --component) or a platform (-t, --target) for which it selects no test file.
An entry with an option other than these, one that cannot be read, and a workflow without a compile matrix fail as
well. tests/matrix_check_test.py runs each case against fixtures.
"""

from __future__ import annotations

import argparse
from pathlib import Path
import shlex
import sys

import yaml

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
WORKFLOW = ROOT / ".github" / "workflows" / "tests.yml"
COMPONENTS = HERE / "components"
sys.path.insert(0, str(COMPONENTS))

import build  # noqa: E402  (needs the path above)


class _Parser(argparse.ArgumentParser):
    def error(self, message: str):
        raise ValueError(message)


def _parse_args(args: str) -> tuple[list[str], list[str]]:
    """The components and platforms an args string selects, read as build.py reads them; empty means all. Any other
    option is an error: with --config-only, for example, an entry would compile nothing."""
    ap = _Parser(add_help=False)
    ap.add_argument("-c", "--component", action="append", default=[])
    ap.add_argument("-t", "--target", action="append", default=[])
    ns = ap.parse_args(shlex.split(args))
    return ns.component, ns.target


def matrix_entries(
    text: str, errors: list[str]
) -> list[tuple[str, list[str], list[str]]]:
    """(name, components, platforms) of each entry of the compile job matrix; unreadable ones go to errors."""
    node = yaml.safe_load(text)
    for key in ("jobs", "compile", "strategy", "matrix", "include"):
        node = node.get(key) if isinstance(node, dict) else None
    if not isinstance(node, list) or not node:
        return []
    entries = []
    for i, entry in enumerate(node, 1):
        name = entry.get("name") if isinstance(entry, dict) else None
        args = entry.get("args") if isinstance(entry, dict) else None
        label = name if isinstance(name, str) else f"number {i}"
        if not isinstance(name, str) or not isinstance(args, str):
            errors.append(
                f"tests.yml, compile matrix entry {label}: needs a name and an args string"
            )
            continue
        try:
            comps, plats = _parse_args(args)
        except ValueError as e:
            errors.append(
                f"tests.yml, compile matrix entry {label}: cannot read args ({e})"
            )
            continue
        entries.append((name, comps, plats))
    return entries


def check(workflow: Path = WORKFLOW, components: Path = COMPONENTS) -> list[str]:
    found, unknown = build.find_tests(components)
    errors = [
        f"tests/components/{path.parent.name}/{path.name}: not a test of a known platform; name it "
        "test[-variant].<platform>.yaml with a platform from BASES in tests/components/build.py"
        for path in unknown
    ]
    tests = [
        (component, platform, f"tests/components/{component}/{path.name}")
        for component, _, platform, path in found
    ]
    entries = matrix_entries(workflow.read_text(encoding="utf-8"), errors)
    if not entries and not errors:
        errors.append(
            f"{workflow.name}: no compile matrix found; the compile job needs strategy.matrix.include"
        )
    for comp, plat, rel in tests:
        if not any(
            (not cs or comp in cs) and (not ps or plat in ps) for _, cs, ps in entries
        ):
            errors.append(
                f"{rel}: no compile matrix entry in {workflow.name} selects it; add an entry or widen one"
            )
    for name, cs, ps in entries:
        where = f"{workflow.name}, compile matrix entry {name}"
        if not any(
            (not cs or comp in cs) and (not ps or plat in ps) for comp, plat, _ in tests
        ):
            errors.append(
                f"{where}: selects no test file; fix its -c and -t or add a test file"
            )
        errors.extend(
            f"{where}: no test file for component {comp}; add tests/components/{comp}/test.<platform>.yaml"
            for comp in cs
            if not any(c == comp and (not ps or p in ps) for c, p, _ in tests)
        )
        errors.extend(
            f"{where}: no test file for platform {plat}; add a test.{plat}.yaml to one of its components"
            for plat in ps
            if not any(p == plat and (not cs or c in cs) for c, p, _ in tests)
        )
    return errors


def report() -> bool:
    print("== compile matrix", flush=True)
    errors = check()
    for e in errors:
        print(f"  {e}")
    print(f"== compile matrix: {'FAILED' if errors else 'ok'}", flush=True)
    return not errors


if __name__ == "__main__":
    sys.exit(0 if report() else 1)
