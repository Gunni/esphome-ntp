#!/usr/bin/env python3
"""Tests of the parts of tests/thread_safety_device.py that read a compile database: the flags of clang taken from
a command, the query of GCC for its include paths, the working folder, response files, flags with a separate
value, files of the same name in two components, the removal of one statement, and the check of a variant
against its entry.

    python3 tests/thread_safety_device_test.py

Needs no build and no ESPHome: the compiler is a script that prints what GCC prints with -v. tests/lint.py runs it.
"""

from __future__ import annotations

import json
from pathlib import Path
import stat
import sys
import tempfile
from unittest import mock

import thread_safety_device as tsd

FAKE_GXX = """#!/bin/sh
pwd > "$0.cwd"
for a in "$@"; do
  case "$a" in
    -o | -c | -MD | -MF | -MT | *.cpp)
      echo "g++: fatal error: cannot specify -o with -c, -S or -E with multiple files" >&2
      exit 1
      ;;
  esac
done
echo "#include <...> search starts here:" >&2
echo " /sysroot/include" >&2
echo "End of search list." >&2
"""


def main() -> int:
    failures = 0

    def expect(label: str, good: bool, detail: object = "") -> None:
        nonlocal failures
        print(f"{label}: {'ok' if good else 'FAILED ' + repr(detail)}")
        failures += not good

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        work = root / "work"
        work.mkdir()
        (work / "flags.rsp").write_text("-D RESP=1 -I resp_inc -std=gnu++20\n")
        gxx = root / "g++"
        gxx.write_text(FAKE_GXX)
        gxx.chmod(gxx.stat().st_mode | stat.S_IEXEC)
        sources = [
            "src/esphome/components/ntp/a.cpp",
            "src/esphome/components/ntp_server/a.cpp",
            "src/esphome/core/other.cpp",
        ]
        database = [
            {
                "directory": str(work),
                "command": f"{gxx} @flags.rsp -D X=2 -I inc -isystem sys -DY -MD -MT x.o -MF x.d -o x.o -c {s}",
                "file": s,
            }
            for s in sources
        ]
        (work / "compile_commands.json").write_text(json.dumps(database))

        ours = tsd.our_entries(work)
        paths = {tsd.source_path(e) for e in ours}
        expect(
            "the same file name in two components is two files",
            paths == {work / sources[0], work / sources[1]},
            paths,
        )
        expect(
            "find_file picks one component",
            tsd.find_file({p: p for p in paths}, "ntp_server/a.cpp")
            == work / sources[1],
        )

        flags = tsd.split_arguments(
            ["@flags.rsp", "-D", "X=2", "-I", "inc", "-isystem", "sys", "-DY"], work
        )
        want = ["-D", "RESP=1", "-I", "resp_inc", "-std=gnu++20"]
        want += ["-D", "X=2", "-I", "inc", "-isystem", "sys", "-DY"]
        expect(
            "split flags keep their value, response files are read",
            flags == want,
            flags,
        )

        # GCC is asked for its include paths without the output, compile and dependency flags of the command.
        command = tsd.clang_command(ours[0], "clang++")
        expect(
            "GCC runs in the directory of the entry",
            Path(str(gxx) + ".cwd").read_text(encoding="utf-8").strip() == str(work),
        )
        expect(
            "the include paths of GCC are passed on",
            command[command.index("/sysroot/include") - 1] == "-isystem",
            command,
        )
        expect("the flags follow", command[-len(want) :] == want, command)

        # A build without a file of ours leaves nothing to analyse, so it fails.
        (work / "compile_commands.json").write_text(json.dumps(database[-1:]))
        with mock.patch.object(tsd, "compile_device", return_value=work):
            passed = tsd.check_variant("ipv6", "clang++")[0]
        expect("a build without a file of ours fails", not passed)

    try:
        tsd.marker_line(
            ["ignored", "#include <...> search starts here:"], "End of search", "g++"
        )
        expect("a missing marker line is reported", False)
    except LookupError as error:
        expect(
            "a missing marker line is reported by name",
            "g++ -v" in str(error) and "End of search" in str(error),
            str(error),
        )

    # Every case of CASES finds its statement exactly once in the real file, so a moved anchor fails here and not
    # only in the build.
    for name, before, statement, _ in tsd.CASES:
        _, count = tsd.remove_statement(
            (tsd.COMPONENTS / name).read_text(encoding="utf-8"), before, statement
        )
        expect(f"the case in {name} matches once", count == 1, count)

    # A variant is checked against its entry in VARIANTS: the flags of the commands and defines.h.
    ok_defines = {
        "dual": "#define USE_NETWORK_IPV6 true\n#define USE_NTP_DHCP\n",
        "ipv4": "#define USE_NETWORK_IPV6 false\n#define USE_NTP_DHCP\n",
        "ipv6": "#define USE_NETWORK_IPV6 true\n",
    }
    with_flag = [["-DA", "-DNTP_DISABLE_IPV4"], ["-D", "NTP_DISABLE_IPV4=1"]]
    without_flag = [["-DA"], ["-D", "B"]]
    for variant, defines in ok_defines.items():
        commands = with_flag if variant == "ipv6" else without_flag
        expect(
            f"variant {variant} passes with its flags",
            tsd.variant_problems(variant, commands, defines) == [],
            tsd.variant_problems(variant, commands, defines),
        )
    problems = tsd.variant_problems("ipv6", without_flag, ok_defines["ipv6"])
    expect(
        "the ipv6 variant fails when -DNTP_DISABLE_IPV4 is missing",
        problems == ["ipv6: a compile command lacks -DNTP_DISABLE_IPV4"],
        problems,
    )
    problems = tsd.variant_problems("dual", with_flag, ok_defines["dual"])
    expect(
        "the dual variant fails when it carries -DNTP_DISABLE_IPV4",
        problems == ["dual: a compile command has -DNTP_DISABLE_IPV4"],
        problems,
    )
    problems = tsd.variant_problems("ipv4", without_flag, ok_defines["dual"])
    expect(
        "the ipv4 variant fails when IPv6 is on",
        len(problems) == 1 and "USE_NETWORK_IPV6 true, not false" in problems[0],
        problems,
    )
    problems = tsd.variant_problems("ipv6", with_flag, ok_defines["dual"])
    expect(
        "the ipv6 variant fails when the DHCP scan is on",
        problems == ["ipv6: defines.h has USE_NTP_DHCP"],
        problems,
    )

    text = "void f() {\n  Lock l;\n}\nvoid send_locked_(int a) {\n  Lock l;\n  call();\n}\n"
    out, count = tsd.remove_statement(text, r"send_locked_\([^{]*\{", "Lock l;")
    expect(
        "one statement is removed, after the anchor",
        count == 1 and out.count("Lock l;") == 1 and "  Lock l;\n}" in out,
        out,
    )
    twice = text + "void send_locked_(char a) {\n  Lock l;\n}\n"
    _, count = tsd.remove_statement(twice, r"send_locked_\([^{]*\{", "Lock l;")
    expect(
        "a second match is counted, so a case that matches twice fails",
        count == 2,
        count,
    )
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
