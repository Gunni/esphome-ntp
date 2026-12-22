#!/usr/bin/env python3
"""Licence self-check: where the text of this repo names another NTP program or looks like its code.

    python3 tests/licence_check.py                 the whole tree (the files git tracks)
    python3 tests/licence_check.py --diff <base>   only the lines added since <base> (git diff <base>)
    python3 tests/licence_check.py --list          also print every hit, the reference files' too

The rule: behaviour may be shared, expression may not. Nothing here reads
another program's source. It searches our files for the marks copied expression would leave, by pattern:

  program     the name of another NTP program;
  source      a citation of one of its source files (`name.c`, with or without a line);
  identifier  its identifiers: the function prefixes of its modules, and a list of its names;
  directive   its configuration and command words, written as it writes them (one word, no underscore).

Counted per directory. A directory or file is either ours (the components, the unit tests, the examples, the
core's specification) or a reference: a place that compares against, runs, cites or licenses the other program
(the README, the host and simulation tests that start it, CI). Hits in a reference are expected
and only counted; hits in ours are printed, each to be read by a person.

Our names that look like the other program's, and are known and allowed, are counted apart (ALLOWED):
plain descriptions of a quantity with its unit, or the common word for a thing.

Release gate 4: over the whole tree the check exits 1 unless the hits in our files are exactly the ones that
ACCEPTED lists, by file, kind and text. A new hit, a changed one and a listed hit that is gone all fail. A hit is
added to ACCEPTED only after a person has read its line and found a behaviour comparison or a name, not text or
code taken from the other program. The count is a tripwire: swapping one hit for another with the same text
passes. With --diff the check only reports.
"""

from __future__ import annotations

import argparse
from collections import Counter
from dataclasses import dataclass, field
from pathlib import Path
import re
import subprocess
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
SELF = "tests/licence_check.py"

# The pattern list. Case matters except for the program names.
PATTERNS: dict[str, re.Pattern[str]] = {
    "program": re.compile(
        r"(?<![A-Za-z])(?:chrony[dc]?|ntpd|ntpsec|openntpd|ntpdate)(?![A-Za-z])",
        re.IGNORECASE,
    ),
    "source": re.compile(
        r"\b(?:sources|sourcestats|regress|reference|ntp_core|ntp_sources|ntp_io|samplefilt|sys_generic"
        r"|sys_linux|local|sched|refclock|refclock_pps|client|clientlog|cmdmon|conf|util|smooth|hwclock"
        r"|addrfilt)\.c\b(?::\d+)?"
        r"|\btest\.common\b|\bclknetsim\.bash\b"
    ),
    "identifier": re.compile(
        r"\b(?:SRC|SST|RGR|REF|NCR|NSR|NIO|SPF|LCL|SCH|UTI|CNF|CLG|RCL|SMT|HCL|LOGS)_[A-Za-z0-9_]+"
        r"|\b(?:SCORE_LIMIT|avg2_offset|avg2_moving|resolving_interval|REGRESS_RUNS_RATIO"
        r"|WORST_CASE_[A-Z0-9_]+|SAMPLING_RANDOMNESS|BURST_GOOD_SAMPLES|BAD_HANDLE_THRESHOLD"
        r"|SD_TO_DIST_RATIO|sd_weight|critical_runs|CRITICAL_RUNS|T_COEF|extra_skew"
        r"|get_clock_estimates|combine_sources|check_delay_dev_ratio|adjust_poll|get_poll_adj"
        r"|process_sample|print_seconds|print_nanoseconds|delay_expr|write_sim_conf)\b"
    ),
    "directive": re.compile(
        r"\b(?:maxdistance|maxjitter|maxchange|maxslewrate|maxdelay|maxdelayratio|maxdelaydevratio"
        r"|maxunreach|maxclockerror|maxupdateskew|minsamples|maxsamples|polltarget|reselectdist"
        r"|stratumweight|combinelimit|makestep|logchange|leapsecmode|driftfile|minsources|minpoll"
        r"|maxpoll|corrtimeratio|selectdata|serverstats|sourcestats|maxsources|minstratum)\b"
    ),
}

# Our names that resemble the other program's, known and allowed. A token that starts with one of
# these (max_distance_us, refclocks_) counts here.
ALLOWED = (
    "freq_ppm",  # a frequency in ppm
    "skew_ppm",  # its uncertainty in ppm
    "refclock",  # the common word for a reference clock; refclocks, refclock.cpp, add_refclock
    "max_distance",  # the largest root distance a source may have
    "max_jitter",  # the largest jitter a source may have
)
ALLOWED_RE = re.compile(
    r"(?<![A-Za-z0-9])[A-Za-z0-9_]*(?:" + "|".join(ALLOWED) + r")[A-Za-z0-9_]*"
)

# Hits in our files that a person has read and accepted: path, then "kind text" and the number of hits.
ACCEPTED: dict[str, dict[str, int]] = {
    # to-do items that name chrony, chronyd or chronyc as the program a test runs or compares with, one client
    # configuration line, and one pointer to the table of refclock options in components/gps_pps/README.md
    "TODO.md": {
        "program chrony": 4,
        "program chronyd": 7,
        "program chronyc": 2,
        "directive minpoll": 1,
        "directive maxpoll": 1,
    },
    # the chart label naming the server some clients polled
    "docs/accuracy/chart.py": {"program chronyd": 3},
    # the comparison with the local mode of chronyd
    "examples/ntp-server.yaml": {"program chronyd": 1},
    # a comparison of how packets are counted
    "tests/glue/test_ntp_client.cpp": {"program chrony": 1},
}

# Where the other program is compared against, run, cited or licensed: counted, not listed.
REFERENCE = (
    "README.md",
    "docs/status.md",  # the README's reference sections, moved here (the README is split into these pages)
    "components/ntp/README.md",  # the component pages
    "components/ntp_info/README.md",
    "components/gps_pps/README.md",
    "components/ntp_server/README.md",
    "docs/accuracy.md",
    "docs/dev/gates-v0.1.0.md",  # the release gates: chronyd is their yardstick
    "docs/standards.md",
    "docs/dev/design.md",
    "docs/dev/testing.md",
    "CONTRIBUTING.md",
    "LICENSE",
    ".github",
    "tests/host",
    "tests/clknetsim",
)
TEXT_SUFFIXES = {
    ".c", ".cpp", ".h", ".tcc", ".py", ".md", ".yaml", ".yml", ".txt", ".cmake", ".json", "",
}  # fmt: skip


@dataclass
class Zone:
    name: str
    counts: Counter[str] = field(default_factory=Counter)
    allowed: Counter[str] = field(default_factory=Counter)
    hits: list[tuple[str, int, str, str]] = field(default_factory=list)

    @property
    def reference(self) -> bool:
        return self.name in REFERENCE


def zone_of(path: str) -> str:
    """A component's README.md, components/<name>, tests/<name>, a docs/ or docs/dev/ page, another top
    directory, or a top-level file by its name."""
    parts = path.split("/")
    if len(parts) == 1:
        return parts[0]
    if parts[0] == "components" and len(parts) == 3 and parts[2] == "README.md":
        return path  # a component's page is a separate zone (reference), apart from its code
    if parts[0] in ("components", "tests") and len(parts) > 2:
        return "/".join(parts[:2])
    if parts[0] == "docs" and (
        len(parts) == 2 or (len(parts) == 3 and parts[1] == "dev")
    ):
        return path  # the pages in docs/ and docs/dev/ are separate zones (some are reference, see REFERENCE)
    return parts[0]


def git(*args: str) -> str:
    return subprocess.run(
        ["git", *args],
        cwd=ROOT,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        check=True,
    ).stdout


def tree_lines() -> list[tuple[str, int, str]]:
    """Every line of every text file git tracks, except this script (it holds the patterns)."""
    out = []
    for path in git("ls-files").splitlines():
        if path == SELF or Path(path).suffix not in TEXT_SUFFIXES:
            continue
        text = (ROOT / path).read_text(encoding="utf-8", errors="replace")
        out += [(path, n, line) for n, line in enumerate(text.splitlines(), 1)]
    return out


def added_lines(base: str) -> list[tuple[str, int, str]]:
    """The lines `git diff <base>` adds (the working tree against base), with their new line numbers."""
    out = []
    path, n = "", 0
    for line in git("diff", "--unified=0", "--no-color", base).splitlines():
        if line.startswith("+++ "):
            path = line[6:] if line.startswith("+++ b/") else ""
        elif line.startswith("@@"):
            m = re.match(r"@@ -\S+ \+(\d+)", line)
            n = int(m.group(1)) if m else 0
        elif line.startswith("+") and path:
            if path != SELF and Path(path).suffix in TEXT_SUFFIXES:
                out.append((path, n, line[1:]))
            n += 1
    return out


def scan(lines: list[tuple[str, int, str]]) -> dict[str, Zone]:
    zones: dict[str, Zone] = {}
    for path, n, line in lines:
        zone = zones.setdefault(zone_of(path), Zone(zone_of(path)))
        for token in ALLOWED_RE.findall(line):
            zone.allowed[token] += 1
        for group, pattern in PATTERNS.items():
            for m in pattern.finditer(line):
                zone.counts[group] += 1
                zone.hits.append((path, n, group, m.group(0)))
    return zones


def unaccepted(zones: dict[str, Zone]) -> list[str]:
    """The differences between the hits in our files and ACCEPTED, one line per file, kind and text."""
    found: Counter[tuple[str, str]] = Counter()
    for zone in zones.values():
        if not zone.reference:
            found.update(
                (path, f"{group} {text}") for path, _, group, text in zone.hits
            )
    accepted = Counter(
        {(path, hit): n for path, hits in ACCEPTED.items() for hit, n in hits.items()}
    )
    return [
        f"{path}: {hit}: {found[path, hit]} found, {accepted[path, hit]} accepted"
        for path, hit in sorted(found.keys() | accepted.keys())
        if found[path, hit] != accepted[path, hit]
    ]


def print_report(title: str, zones: dict[str, Zone], list_all: bool) -> None:
    groups = list(PATTERNS)
    width = max([len(z) for z in zones] + [len("total (ours)")])
    print(f"== licence check: {title}", flush=True)
    print(
        f"{'directory':<{width}}  {'kind':<9}"
        + "".join(f"{g:>11}" for g in groups)
        + f"{'allowed':>9}"
    )
    totals = {False: Counter(), True: Counter()}
    for name in sorted(zones, key=lambda z: (zones[z].reference, z)):
        zone = zones[name]
        counts = {g: zone.counts[g] for g in groups}
        counts["allowed"] = sum(zone.allowed.values())
        totals[zone.reference].update(counts)
        print(
            f"{name:<{width}}  {'reference' if zone.reference else 'ours':<9}"
            + "".join(f"{counts[g]:>11}" for g in groups)
            + f"{counts['allowed']:>9}"
        )
    for reference, label in ((False, "total (ours)"), (True, "total (reference)")):
        print(
            f"{label:<{width}}  {'':<9}"
            + "".join(f"{totals[reference][g]:>11}" for g in groups)
            + f"{totals[reference]['allowed']:>9}"
        )

    allowed: Counter[str] = Counter()
    for zone in zones.values():
        allowed.update(zone.allowed)
    if allowed:
        print(
            "allowed names: "
            + ", ".join(f"{t} {c}" for t, c in sorted(allowed.items()))
        )

    listed = [
        hit
        for zone in zones.values()
        if list_all or not zone.reference
        for hit in zone.hits
    ]
    what = "every hit" if list_all else "hits in our files (to be read)"
    print(f"{what}: {len(listed)}")
    for path, n, group, text in sorted(listed):
        print(f"  {path}:{n}: {group}: {text}")


def report(base: str | None = None, list_all: bool = False) -> bool:
    """The step of tests/lint.py: prints the report; False when the hits in the whole tree differ from ACCEPTED."""
    if base is not None:
        print_report(f"lines added since {base}", scan(added_lines(base)), list_all)
        return True
    zones = scan(tree_lines())
    print_report("the whole tree", zones, list_all)
    failures = unaccepted(zones)
    for line in failures:
        print(f"  not accepted: {line}")
    print(f"== licence check: {'FAILED' if failures else 'ok'}", flush=True)
    return not failures


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument(
        "--diff", metavar="BASE", help="only the lines added since this commit"
    )
    ap.add_argument(
        "--list", action="store_true", help="print the reference files' hits too"
    )
    args = ap.parse_args()
    return 0 if report(args.diff, args.list) else 1


if __name__ == "__main__":
    sys.exit(main())
