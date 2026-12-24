#!/usr/bin/env python3
"""The thread-safety analysis of clang on the files that take the locks.

    python3 tests/thread_safety_device.py

The device code (the lwIP transports, ntp_server, gps_pps) is compiled by GCC, where the annotations expand to
nothing. This compiles tests/thread_safety/device.yaml for the ESP32-C3 with ESPHome, then runs clang with
-Wthread-safety -Werror over every C++ file of our components that the build compiled, with the flags and the
include paths of that build. A file that does not build, or breaks a lock rule, fails the check.

The yaml is built three times: with IPv6 (dual stack) and a gps_pps reference clock of the ntp client, which
ntp_server serves; without IPv6 (IPv4 only), where ntp_server serves the gps_pps directly; and IPv6 only, with
-DNTP_DISABLE_IPV4 as in the compile test test-ipv6-only. The first two have the DHCP scan of the ntp client, so the
code under USE_NTP_DHCP is compiled in; the IPv6-only build has none, because the scan needs IPv4. The reference
clock code (NTP_MAX_REFCLOCKS) is in the first and the third.

The DHCP scan compiles in, but it takes the LwIPLock of ESPHome, which carries no attribute, and calls only plain
lwIP functions: clang does not see a missing lock there, so it has no case.

Each variant is checked against its VARIANTS entry before clang runs: the compile commands carry -DNTP_DISABLE_IPV4
exactly when the entry has it, and defines.h of the build holds the network:enable_ipv6 setting and USE_NTP_DHCP of
the entry. Otherwise a flag that ESPHome drops would turn a variant into another one without a message.

Then each case of CASES removes one statement from a copy of one file in the dual-stack build: a lock variable
(CoreLock, IrqLock) or an assert of a held lock (assert_lwip_core, assert_main_loop). Clang must report the
violation that this leaves.

The result is the build under build/thread-safety-device/. tests/lint.py runs this.
"""

from __future__ import annotations

from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
WORK = ROOT / "build" / "thread-safety-device"
COMPONENTS = ROOT / "components"
TARGET = "--target=riscv32-unknown-elf"  # the ESP32-C3 in device.yaml
# name, enable_ipv6, the build flags, the DHCP scan of the ntp client (the code under USE_NTP_DHCP, which needs
# IPv4) or none, the line that makes gps_pps a reference clock of the ntp client (the code under NTP_MAX_REFCLOCKS)
# or none, and what ntp_server serves: the client, or the gps_pps without a client
VARIANTS = (
    ("dual", "true", "", "dhcp: true", "ntp_id: ntp_time", "ntp_id: ntp_time"),
    ("ipv4", "false", "", "dhcp: true", "", "gps_pps_id: gps_clock"),
    ("ipv6", "true", "-DNTP_DISABLE_IPV4", "", "ntp_id: ntp_time", "ntp_id: ntp_time"),
)
OUR_FILES = re.compile(
    r"/src/esphome/components/(ntp|ntp_server|gps_pps|ntp_info)/[^/]+\.cpp$"
)
KEPT_FLAGS = (
    "-D",
    "-I",
    "-std=",
    "-march=",
    "-mabi=",
    "-specs=",
    "-fno-rtti",
    "-fno-exceptions",
)
# the flags GCC needs to name its include paths
GCC_FLAGS = ("-march=", "-mabi=", "-std=", "-specs=")
SPLIT_FLAGS = ("-D", "-I")  # written alone, the value is the next argument
CASES = [
    # (file under components/, text kept in front of the statement, the statement removed, what clang must say)
    (
        "ntp/transport_lwip.cpp",
        r"send_locked_\([^{]*\{",
        r"CoreLock lock;",
        "requires holding mutex 'lwip_core'",
    ),
    (
        "ntp_server/server_transport_lwip.cpp",
        r"recv_cb_\([^{]*\{\n\s*const int64_t raw_rx = esp_timer_get_time\(\);",
        r"ntp::assert_lwip_core\(\);",
        "requires holding mutex 'lwip_core'",
    ),
    (
        "gps_pps/gps_pps_time.cpp",
        r"GpsPpsTime::drain_pulses_\(\)[^{]*\{[^}]*?uint32_t n;\n\s*\{",
        r"ntp::IrqLock lock;",
        "requires holding mutex 'irq_mask'",
    ),
    (
        "ntp_server/ntp_server.cpp",
        r"NTPServer::on_ota_global_state\([^{]*\{",
        r"ntp::assert_main_loop\(\);",
        "requires holding role 'main_loop'",
    ),
]


def compile_device(name: str, substitutions: dict[str, str]) -> Path | None:
    """Build device.yaml as the variant name with ESPHome; returns the build folder, which holds
    compile_commands.json."""
    work = WORK / name
    work.mkdir(parents=True, exist_ok=True)
    text = (HERE / "thread_safety" / "device.yaml").read_text(encoding="utf-8")
    for word, value in substitutions.items():
        text = text.replace(f"@{word}@", value)
    config = work / "ntp-thread-safety.yaml"
    config.write_text(text.replace("@COMPONENTS@", str(COMPONENTS)), encoding="utf-8")
    cmd = [sys.executable, "-m", "esphome", "compile", "--skip-bootloader", str(config)]
    print(f"== thread-safety (device, {name}): esphome compile", flush=True)
    if subprocess.run(cmd, cwd=work, check=False).returncode != 0:
        return None
    return work / ".esphome" / "build" / f"ntp-thread-safety-{name}" / "build"


def macro_names(flags: list[str]) -> set[str]:
    """The names of the macros that -D flags define, written -DNAME, -DNAME=value or -D NAME."""
    names = set()
    for i, flag in enumerate(flags):
        if flag == "-D" and i + 1 < len(flags):
            flag = "-D" + flags[i + 1]
        if flag.startswith("-D") and flag != "-D":
            names.add(flag[2:].split("=", 1)[0])
    return names


def variant_problems(name: str, commands: list[list[str]], defines: str) -> list[str]:
    """What differs between the build of a variant and its entry in VARIANTS: the -D flags of the compile
    commands against the build flags, and defines.h against the IPv6 setting and the DHCP scan."""
    _, ipv6, build_flags, dhcp, _, _ = next(v for v in VARIANTS if v[0] == name)
    wanted = macro_names(shlex.split(build_flags))
    problems = []
    for macro in sorted({m for v in VARIANTS for m in macro_names(shlex.split(v[2]))}):
        for command in commands:
            if (macro in macro_names(command)) != (macro in wanted):
                problems.append(
                    f"{name}: a compile command {'lacks' if macro in wanted else 'has'} -D{macro}"
                )
                break
    set_ipv6 = re.search(r"^#define USE_NETWORK_IPV6 (\w+)$", defines, re.MULTILINE)
    if set_ipv6 is None or set_ipv6.group(1) != ipv6:
        problems.append(
            f"{name}: defines.h has USE_NETWORK_IPV6 {set_ipv6 and set_ipv6.group(1)}, not {ipv6}"
        )
    if bool(re.search(r"^#define USE_NTP_DHCP\b", defines, re.MULTILINE)) != bool(dhcp):
        problems.append(f"{name}: defines.h {'lacks' if dhcp else 'has'} USE_NTP_DHCP")
    return problems


def split_arguments(arguments: list[str], directory: Path) -> list[str]:
    """The flags of clang from the arguments of one compile command, with every response file (relative to the
    directory of the entry) expanded."""
    flags = []
    queue = list(arguments)
    while queue:
        token = queue.pop(0)
        if token.startswith("@"):
            queue = (
                shlex.split((directory / token[1:]).read_text(encoding="utf-8")) + queue
            )
            continue
        if token in SPLIT_FLAGS + ("-isystem", "-iquote", "-include") and queue:
            flags += [token, queue.pop(0)]
        elif token.startswith(KEPT_FLAGS):
            flags.append(token)
    return flags


def marker_line(lines: list[str], marker: str, compiler: str) -> int:
    """The index of the first line of the -v output of the compiler that starts with marker."""
    for n, line in enumerate(lines):
        if line.startswith(marker):
            return n
    raise LookupError(f"{compiler} -v: no line starts with {marker!r}")


def clang_command(entry: dict, clang: str) -> list[str]:
    """The command line of clang for one entry of compile_commands.json: the defines, include paths and language
    flags of the build, and the include paths of its GCC."""
    directory = Path(entry["directory"])
    tokens = shlex.split(entry["command"])
    flags = split_arguments(tokens[1:], directory)
    # Only the flags that select the target and the library: the output, compile and dependency flags of the
    # command do not combine with -E.
    target = [f for f in flags if f.startswith(GCC_FLAGS)]
    verbose = subprocess.run(
        [tokens[0], *target, "-E", "-x", "c++", "-v", "-"],
        input="",
        capture_output=True,
        text=True,
        check=True,
        cwd=directory,
    ).stderr.splitlines()
    start = marker_line(verbose, "#include <...>", tokens[0])
    end = marker_line(verbose, "End of search", tokens[0])
    system = [str(Path(line.strip()).resolve()) for line in verbose[start + 1 : end]]
    return [
        clang,
        TARGET,
        "-fsyntax-only",
        "-Wthread-safety",
        "-Werror",
        "-Wno-ignored-gch",  # the precompiled header of the build is for GCC, clang reads the header
        "-Wno-builtin-macro-redefined",
        *[a for d in system for a in ("-isystem", d)],
        *[f for f in flags if not f.startswith("-specs=")],  # for GCC only
    ]


def source_path(entry: dict) -> Path:
    """The full path of the file of one entry of compile_commands.json."""
    return Path(os.path.normpath(Path(entry["directory"]) / entry["file"]))


def our_entries(build: Path) -> list[dict]:
    entries = json.loads((build / "compile_commands.json").read_text(encoding="utf-8"))
    return [e for e in entries if OUR_FILES.search(str(source_path(e)))]


def check_one(command: list[str], source: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [*command, str(source)], capture_output=True, text=True, check=False
    )


def find_file(files: dict[Path, Path], name: str) -> Path:
    """The key of files that ends in components/<name>."""
    found = [k for k in files if k.as_posix().endswith(f"/components/{name}")]
    if len(found) != 1:
        raise LookupError(f"{name}: {len(found)} files in the build")
    return found[0]


def remove_statement(text: str, before: str, statement: str) -> tuple[str, int]:
    """The text without the statement that follows the match of before, and how many matches there were: the
    statement is removed from every match, so a count other than one is a case that has lost its anchor."""
    return re.subn(rf"({before})\n\s*{statement}", r"\1", text)


def check_cases(commands: dict[Path, list[str]], files: dict[Path, Path]) -> bool:
    ok = True
    for name, before, statement, expect in CASES:
        key = find_file(files, name)
        original = files[key]
        text, count = remove_statement(
            original.read_text(encoding="utf-8"), before, statement
        )
        mutated = original.with_name(f"mutated_{original.name}")
        mutated.write_text(text, encoding="utf-8")
        try:
            r = check_one(commands[key], mutated)
        finally:
            mutated.unlink()
        good = count == 1 and r.returncode != 0 and expect in r.stderr
        print(
            f"== thread-safety (device): without {statement!r} in {name}: "
            + ("ok" if good else "FAILED"),
            flush=True,
        )
        if not good:
            print(r.stderr[-3000:], flush=True)
        ok = ok and good
    return ok


def check_variant(
    name: str, clang: str
) -> tuple[bool, dict[Path, list[str]], dict[Path, Path]]:
    """Build one variant and run clang on its files: whether all passed, the commands and the files."""
    _, ipv6, flags, dhcp, refclock, served = next(v for v in VARIANTS if v[0] == name)
    build = compile_device(
        name,
        {
            "NAME": f"ntp-thread-safety-{name}",
            "IPV6": ipv6,
            "FLAGS": flags,
            "DHCP": dhcp,
            "REFCLOCK": refclock,
            "SERVED": served,
        },
    )
    if build is None:
        print(
            f"== thread-safety (device, {name}): FAILED (the build did not compile)",
            flush=True,
        )
        return False, {}, {}
    entries = our_entries(build)
    if not entries:
        print(
            f"== thread-safety (device, {name}): FAILED (no file of ours in the build)",
            flush=True,
        )
        return False, {}, {}
    commands = {source_path(e): clang_command(e, clang) for e in entries}
    defines = (build.parent / "src" / "esphome" / "core" / "defines.h").read_text(
        encoding="utf-8"
    )
    problems = variant_problems(name, list(commands.values()), defines)
    for problem in problems:
        print(f"== thread-safety (device): FAILED, {problem}", flush=True)
    if problems:
        return False, {}, {}
    files = {source_path(e): source_path(e) for e in entries}
    with ThreadPoolExecutor(max_workers=os.cpu_count() or 1) as pool:
        results = list(
            pool.map(lambda k: check_one(commands[k], files[k]), sorted(files))
        )
    ok = True
    for path, r in zip(sorted(files), results, strict=True):
        if r.returncode != 0:
            ok = False
            print(
                f"== thread-safety (device, {name}): {path.name}: FAILED\n{r.stderr[-3000:]}",
                flush=True,
            )
    print(
        f"== thread-safety (device, {name}): {len(files)} files: {'ok' if ok else 'FAILED'}",
        flush=True,
    )
    return ok, commands, files


def report() -> bool:
    clang = shutil.which("clang++")
    if clang is None:
        print(
            "== thread-safety (device): FAILED (clang++ not found on PATH)", flush=True
        )
        return False
    ok = True
    cases_ok = False
    for name, *_ in VARIANTS:
        variant_ok, commands, files = check_variant(name, clang)
        ok = ok and variant_ok
        if name == VARIANTS[0][0] and files:
            cases_ok = check_cases(commands, files)
    return ok and cases_ok


if __name__ == "__main__":
    sys.exit(0 if report() else 1)
