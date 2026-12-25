#!/usr/bin/env python3
"""Unit test of the compile matrix check (matrix_check.check): fixtures in a temporary folder, one for the clean
case and one for each way the check fails; each must give exactly the expected errors.

    python3 tests/matrix_check_test.py

Needs no build. tests/lint.py runs it.
"""

from __future__ import annotations

from pathlib import Path
import sys
import tempfile

import matrix_check

FLOW = '          - {name: ntp-esp32, args: "-c ntp -t esp32-idf"}\n'
HEAD = "jobs:\n  compile:\n    strategy:\n      matrix:\n        include:\n"


def run_case(tests: list[str], entries: str, head: str = HEAD) -> list[str]:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        for rel in tests:
            path = root / "tests" / "components" / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("{}\n", encoding="utf-8")
        workflow = root / "tests.yml"
        workflow.write_text(head + entries, encoding="utf-8")
        return matrix_check.check(workflow, root / "tests" / "components")


def main() -> int:
    block = "          - name: ntp-host\n            args: '--component ntp --target host'\n"
    both = ["ntp/test.esp32-idf.yaml", "ntp/test.host.yaml"]
    cases = [
        ("clean: flow, block and quoted entries", both, FLOW + block, HEAD, []),
        (
            "test file misnamed",
            ["ntp/test.esp32-idf.yaml", "ntp/test.bogus.yaml"],
            FLOW,
            HEAD,
            ["tests/components/ntp/test.bogus.yaml: not a test of a known platform"],
        ),
        (
            "test file with a misspelt name, next to shared config",
            ["ntp/test.esp32-idf.yaml", "ntp/tset.host.yaml", "ntp/common-extra.yaml"],
            FLOW,
            HEAD,
            ["tests/components/ntp/tset.host.yaml: not a test of a known platform"],
        ),
        (
            "test file selected by no entry",
            both,
            FLOW,
            HEAD,
            [
                "tests/components/ntp/test.host.yaml: no compile matrix entry in tests.yml selects it"
            ],
        ),
        (
            "long options do not select everything",
            both,
            '          - {name: only-c, args: "--component ntp --target esp32-idf"}\n',
            HEAD,
            [
                "tests/components/ntp/test.host.yaml: no compile matrix entry in tests.yml selects it"
            ],
        ),
        (
            "shortened long options, which build.py accepts",
            both,
            '          - {name: short, args: "--comp ntp --targ esp32-idf"}\n',
            HEAD,
            [
                "tests/components/ntp/test.host.yaml: no compile matrix entry in tests.yml selects it"
            ],
        ),
        (
            "an option other than -c and -t",
            ["ntp/test.esp32-idf.yaml"],
            FLOW + '          - {name: conf, args: "-c ntp --config-only"}\n',
            HEAD,
            ["entry conf: cannot read args (unrecognized arguments: --config-only)"],
        ),
        (
            "test file with the ending .yml",
            ["ntp/test.esp32-idf.yaml", "ntp/test.host.yml"],
            FLOW,
            HEAD,
            ["tests/components/ntp/test.host.yml: not a test of a known platform"],
        ),
        (
            "entry selects no test file",
            ["ntp/test.esp32-idf.yaml"],
            FLOW
            + '          - {name: all, args: ""}\n'
            + '          - {name: gone, args: "-c nope"}\n',
            HEAD,
            [
                "entry gone: selects no test file",
                "entry gone: no test file for component nope",
            ],
        ),
        (
            "component without test among several",
            ["ntp/test.esp32-idf.yaml"],
            '          - {name: two, args: "-c ntp -c nope -t esp32-idf"}\n',
            HEAD,
            ["entry two: no test file for component nope"],
        ),
        (
            "platform without test among several",
            ["ntp/test.esp32-idf.yaml"],
            '          - {name: two, args: "-c ntp -t esp32-idf -t host"}\n',
            HEAD,
            ["entry two: no test file for platform host"],
        ),
        (
            "unbalanced quote in args",
            ["ntp/test.esp32-idf.yaml"],
            FLOW + '          - {name: bad, args: "-c \'ntp"}\n',
            HEAD,
            ["entry bad: cannot read args"],
        ),
        (
            "entry without args",
            ["ntp/test.esp32-idf.yaml"],
            FLOW + "          - {name: bare}\n",
            HEAD,
            ["entry bare: needs a name and an args string"],
        ),
        (
            "no compile matrix",
            ["ntp/test.esp32-idf.yaml"],
            "",
            "jobs:\n  lint:\n    runs-on: x\n",
            [
                "tests.yml: no compile matrix found",
                "test.esp32-idf.yaml: no compile matrix entry",
            ],
        ),
    ]
    bad = 0
    for what, tests, entries, head, want in cases:
        errors = run_case(tests, entries, head)
        ok = len(errors) == len(want) and all(any(w in e for e in errors) for w in want)
        bad += not ok
        print(f"  {what}: {len(errors)} error(s) {'ok' if ok else 'WRONG'}")
        if not ok:
            print(f"    wanted {want}, got {errors}")
    # build.py -c ntp reads the folder of ntp only, so a misnamed file of another component does not stop it.
    with tempfile.TemporaryDirectory() as tmp:
        for rel in ("ntp/test.host.yaml", "ntp_info/tset.host.yaml"):
            path = Path(tmp) / rel
            path.parent.mkdir()
            path.write_text("{}\n", encoding="utf-8")
        found, unknown = matrix_check.build.find_tests(Path(tmp), ["ntp"])
    ok = [t[0] for t in found] == ["ntp"] and not unknown
    bad += not ok
    print(f"  one component selected: {'ok' if ok else 'WRONG'}")
    print("PASS" if not bad else f"FAIL: {bad} wrong")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
