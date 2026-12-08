#!/usr/bin/env python3
"""Complexity, duplication and dead-code report on components/ and tests/core/ (a step of tests/lint.py).

    python3 tests/complexity.py [--report-only] [--max-ccn N] [--max-nloc N] [--max-duplicates N] [--max-unused N]

Prints, per directory, the worst functions (lizard: cyclomatic complexity, non-comment lines), the duplicate
blocks (lizard's duplicate extension: token runs of at least 70 tokens that match with identifiers and
literals unified), and the functions nothing calls (cppcheck's unusedFunction over the components and every
C/C++ file under tests/). A component setter that the components' Python names (ESPHome's code generation
calls it from the generated main.cpp) counts as called. Functions only tests call are listed apart.

It fails when a tool fails (not installed, a crash, a file it could not parse) and when a directory's number is
over its limit (LIMITS below). The limits are a ratchet: a change that needs a higher one says why in its
commit. A --max option replaces that limit in every directory; --report-only turns the limits off. A function
that is there for users to call, not for this repo, is named in ALLOWED_UNUSED. The tools are pinned in
tests/requirements-lint.txt; they run offline.
"""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, field
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
DIRS = ("components", "tests/core")
CPP_SUFFIXES = {".h", ".c", ".cpp", ".tcc"}
LIZARD_SUFFIXES = CPP_SUFFIXES | {".py"}
TOP = 10
CCN_WARN = 15  # lizard's default warning level, and the later aim for LIMITS


@dataclass(frozen=True)
class Limits:
    """A directory's limits; None: not limited."""

    ccn: int | None  # a function's cyclomatic complexity
    nloc: int | None  # a function's non-comment lines
    duplicates: int | None  # duplicate blocks
    unused: int | None  # functions called nowhere, after ALLOWED_UNUSED


LIMITS = {
    # The one duplicate block: three files' heads, each with an enum-to-string switch (pps_clock.cpp,
    # client_core.cpp, source.cpp). The compiler checks such a switch when a value is added; a table it would not.
    "components": Limits(ccn=20, nloc=60, duplicates=1, unused=0),
    # Tests are long straight scripts (every CHECK in a loop counts as a branch), and their set-up lines repeat
    # on purpose: higher limits, none on duplicates.
    "tests/core": Limits(ccn=25, nloc=80, duplicates=None, unused=0),
}

# Functions nothing here calls that are there to be called: (file, function) -> why. An entry cppcheck does not
# report (the function is gone, or is called now) fails the step, so the list holds no stale names. No patterns:
# one would hide the next dead function.
ALLOWED_UNUSED = {
    (
        "components/ntp/ntp_client.cpp",
        "estimated_error_us",
    ): "the precise API for users' lambdas (docs/)",
    (
        "components/ntp/ntp_client.cpp",
        "step_generation",
    ): "the precise API for users' lambdas (docs/)",
}
MIN_DUPLICATE_TOKENS = 70  # lizard's default
# cppcheck findings that mean a file was not (fully) analysed: a tool error, not a finding.
CPPCHECK_TOOL_ERRORS = re.compile(
    r"syntaxError|unknownMacro|internalAstError|internalError|cppcheckError|preprocessorErrorDirective"
    r"|toomanyconfigs|noValidConfiguration"
)


@dataclass
class DirReport:
    name: str
    functions: list = field(default_factory=list)
    nloc: int = 0
    duplicates: list[list[tuple[str, int, int]]] = field(default_factory=list)
    duplicate_rate: float = 0.0
    unused: list[tuple[str, int, str]] = field(default_factory=list)
    allowed: list[tuple[str, int, str]] = field(default_factory=list)
    tests_only: list[tuple[str, int, str]] = field(default_factory=list)


def tracked(suffixes: set[str], *paths: str) -> list[str]:
    out = subprocess.run(
        ["git", "ls-files", "--", *paths],
        cwd=ROOT,
        capture_output=True,
        text=True,
        check=True,
    ).stdout.splitlines()
    return sorted(f for f in out if Path(f).suffix in suffixes)


def lizard_report(rep: DirReport, files: list[str]) -> None:
    import lizard  # pylint: disable=import-outside-toplevel

    exts = lizard.get_extensions(["duplicate"])
    dup = next(e for e in exts if type(e).__module__.endswith("lizardduplicate"))

    def rel(name: str) -> str:
        return Path(name).relative_to(ROOT).as_posix()

    for info in lizard.analyze_files([str(ROOT / f) for f in files], exts=exts):
        rep.nloc += info.nloc
        rep.functions += [(f, rel(info.filename)) for f in info.function_list]
    for block in dup.get_duplicates(MIN_DUPLICATE_TOKENS):
        rep.duplicates.append(
            [(rel(s.file_name), s.start_line, s.end_line) for s in block]
        )
    rep.duplicate_rate = dup.duplicate_rate() or 0.0
    rep.functions.sort(key=lambda p: (-p[0].cyclomatic_complexity, -p[0].nloc))


def find_cppcheck() -> str | None:
    # Next to this Python first (the venv of tests/requirements-lint.txt), then PATH.
    path = os.pathsep.join(
        [str(Path(sys.executable).parent), os.environ.get("PATH", "")]
    )
    return shutil.which("cppcheck", path=path)


def cppcheck_unused(cppcheck: str, files: list[str]) -> tuple[set, list[str], bool]:
    """Run cppcheck's unusedFunction over `files` as one program: {(file, line, name)}, the other findings, and whether it ran."""
    cmd = [
        cppcheck,
        "--enable=unusedFunction",
        "--std=c++17",
        "--language=c++",
        "--quiet",
    ]
    # The thread-safety macros (empty outside clang): without them cppcheck stops at the first one.
    cmd += ["--include=components/ntp/thread_safety.h"]
    # ESPHome's entity macros (SUB_SENSOR, PUBLISH_STATE, ...): its headers are not on cppcheck's path.
    cmd += ["--include=tests/cppcheck_macros.h"]
    cmd += ["--template={file}|{line}|{severity}|{id}|{message}", *files]
    r = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True, check=False)
    unused: set[tuple[str, int, str]] = set()
    other: list[str] = []
    ok = r.returncode == 0
    for line in r.stderr.splitlines():
        parts = line.split("|", 4)
        if len(parts) != 5:
            continue
        file, num, _severity, ident, msg = parts
        file = file.replace("\\", "/")
        if ident == "unusedFunction":
            m = re.search(r"'([^']+)'", msg)
            unused.add((file, int(num), m[1] if m else msg))
        else:
            other.append(f"{file}:{num}: {ident}: {msg}")
            if CPPCHECK_TOOL_ERRORS.fullmatch(ident):
                ok = False
    if r.returncode != 0:
        other.append(f"cppcheck exited with {r.returncode}: {r.stderr[-2000:]}")
    return unused, other, ok


def codegen_names() -> re.Pattern:
    """The method names the components' Python calls on generated objects, as one pattern: `var.set_x(...)`,
    `"set_x"`, `"pause()"` (automation.ApplyCall), `getattr(var, f"set_{key}_sensor")` (any word for each
    `{...}`), and a setter handed over uncalled on the component (`var.set_x` / `hub.set_x`, as sub_sensors
    takes it)."""
    names: set[str] = set()
    for f in tracked({".py"}, "components"):
        text = (ROOT / f).read_text(encoding="utf-8")
        names |= {re.escape(n) for n in re.findall(r"\.(\w+)\(", text)}
        names |= {re.escape(n) for n in re.findall(r"\b(?:var|hub)\.(\w+)\b", text)}
        names |= {re.escape(n) for n in re.findall(r"""["'](\w+)(?:\(\))?["']""", text)}
        for fstring in re.findall(r"""\bf["']([\w{}]+)["']""", text):
            names.add(r"\w+".join(re.escape(p) for p in re.split(r"\{\w+\}", fstring)))
    return re.compile("|".join(sorted(names)))


def in_dir(file: str, d: str) -> bool:
    return file == d or file.startswith(d + "/")


def print_report(rep: DirReport, ccn_warn: int) -> None:
    funcs = rep.functions
    n = len(funcs)
    mean = sum(f.cyclomatic_complexity for f, _ in funcs) / n if n else 0.0
    over = sum(1 for f, _ in funcs if f.cyclomatic_complexity > ccn_warn)
    print(
        f"== complexity: {rep.name}/: {n} functions, {rep.nloc} NLOC, mean CCN {mean:.1f}, "
        f"{over} over CCN {ccn_warn}",
        flush=True,
    )
    print("| CCN | NLOC | function | where |")
    print("|---:|---:|---|---|")
    for f, file in funcs[:TOP]:
        print(
            f"| {f.cyclomatic_complexity} | {f.nloc} | `{f.name}` | {file}:{f.start_line} |"
        )
    print(
        f"== duplicates: {rep.name}/: {len(rep.duplicates)} blocks of {MIN_DUPLICATE_TOKENS}+ tokens, "
        f"{rep.duplicate_rate * 100:.2f}% of tokens",
        flush=True,
    )
    if rep.duplicates:
        print("| lines | copies |")
        print("|---:|---|")
        for block in rep.duplicates:
            lines = max(e - s + 1 for _, s, e in block)
            where = ", ".join(f"{f}:{s}-{e}" for f, s, e in block)
            print(f"| {lines} | {where} |")
    print(
        f"== unused functions: {rep.name}/: {len(rep.unused)} called nowhere"
        + (
            f", {len(rep.allowed)} more allowed, {len(rep.tests_only)} called only by tests"
            if rep.name == "components"
            else ""
        ),
        flush=True,
    )
    rows = (
        [("unused", u) for u in rep.unused]
        + [("allowed", u) for u in rep.allowed]
        + [("tests only", u) for u in rep.tests_only]
    )
    if rows:
        print("| | function | where |")
        print("|---|---|---|")
        for kind, (file, line, name) in rows:
            print(f"| {kind} | `{name}` | {file}:{line} |")


def add_arguments(parser: argparse.ArgumentParser) -> None:
    g = parser.add_argument_group(
        "complexity report limits (default: LIMITS in tests/complexity.py, per directory; "
        "an option here applies to every directory)"
    )
    g.add_argument(
        "--report-only",
        action="store_true",
        help="print the report without checking any limit",
    )
    g.add_argument(
        "--max-ccn",
        type=int,
        help="fail if a function's cyclomatic complexity is over N",
    )
    g.add_argument(
        "--max-nloc", type=int, help="fail if a function has over N non-comment lines"
    )
    g.add_argument(
        "--max-duplicates",
        type=int,
        help="fail if a directory has over N duplicate blocks",
    )
    g.add_argument(
        "--max-unused",
        type=int,
        help="fail if a directory has over N functions called nowhere",
    )


def report(args: argparse.Namespace) -> bool:
    """The whole step: True when the tools ran and every limit holds."""
    ok = True
    try:
        import lizard  # noqa: F401  pylint: disable=import-outside-toplevel,unused-import
    except ImportError:
        print(
            "== complexity: FAILED (lizard not installed: tests/requirements-lint.txt)",
            flush=True,
        )
        return False
    cppcheck = find_cppcheck()
    if cppcheck is None:
        print(
            "== unused functions: FAILED (cppcheck not found: tests/requirements-lint.txt)",
            flush=True,
        )
        return False

    reports = {d: DirReport(d) for d in DIRS}
    for d, rep in reports.items():
        lizard_report(rep, tracked(LIZARD_SUFFIXES, d))

    # One program: the components and every test that calls them. Then the components alone: what is
    # called nowhere in the components but somewhere in the tests is test-only.
    # The two runs side by side (cppcheck's unusedFunction is single-threaded).
    with ThreadPoolExecutor(2) as pool:
        both = pool.submit(
            cppcheck_unused, cppcheck, tracked(CPP_SUFFIXES, "components", "tests")
        )
        only = pool.submit(
            cppcheck_unused, cppcheck, tracked(CPP_SUFFIXES, "components")
        )
        everywhere, other, ran = both.result()
        alone, other2, ran2 = only.result()
    codegen = codegen_names()
    allowed_seen: set[tuple[str, str]] = set()
    for d, rep in reports.items():
        for u in sorted(everywhere):
            if not in_dir(u[0], d) or codegen.fullmatch(u[2]):
                continue
            if (u[0], u[2]) in ALLOWED_UNUSED:
                allowed_seen.add((u[0], u[2]))
                rep.allowed.append(u)
            else:
                rep.unused.append(u)
    unused_names = {(f, n) for f, _, n in everywhere}
    reports["components"].tests_only = sorted(
        u
        for u in alone
        if not codegen.fullmatch(u[2]) and (u[0], u[2]) not in unused_names
    )

    for rep in reports.values():
        print_report(rep, CCN_WARN)
    findings = sorted(set(other + other2))
    if findings:
        print(f"== cppcheck's other findings ({len(findings)}, not counted):")
        for f in findings:
            print(f"   {f}")
    if not (ran and ran2):
        print(
            "== unused functions: FAILED (cppcheck could not analyse every file, above)",
            flush=True,
        )
        ok = False

    for file, name in sorted(set(ALLOWED_UNUSED) - allowed_seen):
        print(
            f"== unused functions: ALLOWED_UNUSED names `{name}` ({file}), which is not unused "
            "(gone, or called now): take it off the list: FAILED",
            flush=True,
        )
        ok = False

    for d, rep in reports.items():
        worst_ccn = max((f.cyclomatic_complexity for f, _ in rep.functions), default=0)
        worst_nloc = max((f.nloc for f, _ in rep.functions), default=0)
        limits = LIMITS[d]
        for given, default, value, what in (
            (args.max_ccn, limits.ccn, worst_ccn, "worst CCN"),
            (args.max_nloc, limits.nloc, worst_nloc, "longest function (NLOC)"),
            (
                args.max_duplicates,
                limits.duplicates,
                len(rep.duplicates),
                "duplicate blocks",
            ),
            (
                args.max_unused,
                limits.unused,
                len(rep.unused),
                "functions called nowhere",
            ),
        ):
            limit = given if given is not None else default
            if args.report_only or limit is None:
                continue
            print(
                f"== limit: {d}/: {what} {value}, at most {limit}: "
                + ("ok" if value <= limit else "FAILED"),
                flush=True,
            )
            ok = ok and value <= limit
    print(f"== complexity report: {'ok' if ok else 'FAILED'}", flush=True)
    return ok


def main() -> int:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    add_arguments(parser)
    return 0 if report(parser.parse_args()) else 1


if __name__ == "__main__":
    sys.exit(main())
