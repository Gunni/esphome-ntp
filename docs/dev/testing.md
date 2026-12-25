# Testing

Part of the [esphome-ntp README](../../README.md) documentation.

[CONTRIBUTING.md](../../CONTRIBUTING.md) lists the tests to run before a pull request. This page lists every
suite. Run the commands from the repo root.

## Unit tests and the simulator

These need CMake and a C++17 compiler (g++ or clang++). They need no network and no ESPHome.

    python3 tests/run.py                        # unit tests + simulator
    python3 tests/run.py --sanitize address     # under ASan + UBSan; a UBSan finding fails the run
    python3 tests/run.py --sanitize thread      # under TSan (data races, memory orders)
    python3 tests/run.py --only sim --sim-args "--scenario wifi_1 --verbose"
    python3 tests/run.py --families dual        # the dual-stack build only (by default the core
                                                # tests also run IPv4-only and IPv6-only)
    build/default/dual/ntp_sim --seed 12        # the same scenarios with another seed

The core tests run twice on the dual-stack build: with 4 reference clock slots and the loop detection, and as a
device with the ntp client alone builds the core (no slots, no loop detection: `core_tests_client_only`). Tests
of the parts that form leaves out are guarded with `#if NTP_MAX_REFCLOCKS > 0` or `#if NTP_HAS_SERVED`. A device
also sets `NTP_MAX_SOURCES` from its number of servers; this build keeps 4. The mixed forms (slots without the loop
detection, or the loop detection without slots) are not run.

The build goes to `build/`, which git ignores. The programs are removed before the build, so a run never uses a
stale one. The exit status is non-zero when a unit test or a simulator target fails, when a program was not
built, and when `--test-filter` selects no case in any program of a run of the unit tests. The output of a unit
program goes through a pipe, which `tests/run.py` reads to count the cases. The program buffers it, so after a
crash the `ok` lines of the cases that ran before it may not be shown; run the program by hand to see them.

Outside the sanitizers, the build also checks that every stack frame of the plain C++ stays under 2 KB, once
more at `-O0` (see `tests/CMakeLists.txt`). On a device this code runs on ESPHome's loop task, which has 8 KB of
stack, and a frame can be far larger on the ESP32 than on the host (see `components/ntp/reset.h`).

The same run builds two platform files for the host (`tests/platform/`). The flash hook runs against a fake of the
flash driver table, including reads that overlap writes from three tasks. The BSD transport runs over loopback
sockets: a request from a random source port, a reply with its slot, sender and receive stamp. The two lwIP transports
are only compiled by the compile jobs and nothing runs them on the host: a real lwIP test needs a pinned lwIP archive
and its Unix port.

### What the three runs prove about memory orders

The seqlock (`seqlock.h`) and the PPS ring (`pps_ring.h`) each have a stress test. The seqlock test is `seqlock:
readers never see a torn snapshot ...` in `tests/core/test_clock_model.cpp`. It runs a writer and two reader
threads. The ring test is `pps ring: the stamp of one edge reaches the consumer ...` in
`tests/gps_pps/test_pps_ring.cpp`. It runs a producer and a consumer thread. The writer fills plain memory before
it publishes, and a reader reads that memory after it takes the value. A race on that memory is a missing
happens-before edge, which TSan reports.

- The plain run checks the logic: no torn or stale snapshot, no read more than one store behind the one before, the
  right stamps in order. On x86 a weakened memory order seldom changes the machine code or the hardware behaviour,
  so this run does not notice one.
- ASan and UBSan check memory errors and undefined behaviour. They know nothing about orders.
- TSan checks the happens-before edges. It fails the run when one of four orders is weakened to relaxed: the
  release store of the seqlock store counter, the acquire load of `sequence()`, the release store of the ring head
  in `push()` and the acquire load of the head in `PpsRingConsumer::empty()`.

Six more orders of the seqlock are not covered. The stress tests cannot tell them apart from the strong ones: the
plain shadow memory and TSan see no difference when one of them is weakened.

- The release stores of the words in `store_prepare_()` and the acquire loads of the words in `load()` order the
  odd sequence number before the re-check of the sequence in `load()`. Without them a torn snapshot can pass the
  re-check on a weakly ordered CPU such as one with RVWMO.
- The release store of the sequence number at the end of `store_prepare_()` and the acquire load of the sequence
  number at the start of `load()` keep a new even sequence number from showing with stale words, which is a
  torn snapshot.
- The release store of the current-copy index in `store_commit_()` keeps a reader from seeing the new index with
  stale content of that copy, which is a value older than the committed one. With it weakened a reader still goes
  back at most one store.
- The acquire load of the current-copy index in `load()` is needed by the C++ memory model. On RVWMO an address
  dependency from the index to the slot hides its absence.

No plain shadow memory isolates one of these six. The writer can only fill plain memory before `store()`, and the
reader can only read it after `load()`, so every such access is ordered by several edges at once: the words, the
sequence number and the current-copy index all carry the same writer history. Weakening one leaves the others in
place, and TSan sees no race. The test cannot place a plain write between the halves of a store without a reader
that took the value early racing with it, which is a race by design. The other effect of these orders is on the
order in which atomic loads see atomic stores. TSan does not model that, and x86 hardware does not reorder them.
Setting each of the six to relaxed in turn and running the seqlock test under TSan eight times gave no failure.

A stress run on a weakly ordered CPU (the ESP32-P4) or a model checker is needed to cover these.

## The glue

    python3 tests/glue/run.py                   # ~1 min with the build; needs ESPHome, no network

This builds `NTPClient`, the ESPHome side of the client, as an ESPHome host program. It runs on the fake
transport and raw clock in `test_ntp_client.cpp` instead of the host transport (`NTP_TEST_TRANSPORT`). The test
decides when names resolve and when servers answer or go silent. Time is simulated, so half an hour of polling
takes a moment.

## Lint

    git clone --depth 1 --branch 2026.12.1 https://github.com/esphome/esphome ../esphome-src
    pip install -r tests/requirements-lint.txt
    python3 tests/lint.py --esphome ../esphome-src

This runs ESPHome's checks at ESPHome's pinned versions: `clang-format`, `ruff check`, `ruff format --check`,
`pylint` and `script/ci-custom.py`. The script also checks that `.clang-format` still matches ESPHome's. The
components are checked in a scratch copy of the ESPHome tree, under `esphome/components/`, where a pull request
would put them. clang-tidy is not run, because it needs ESPHome's PlatformIO build of each file.

It also runs the thread-safety analysis of clang in two parts. The host build and `tests/thread_safety/must_fail.cpp`
cover the core and the tests. `tests/thread_safety_device.py` compiles `tests/thread_safety/device.yaml` for the
ESP32-C3 with ESPHome, which downloads the ESP-IDF toolchain on the first run, and builds it three times: with
IPv6 (dual stack), without IPv6 (IPv4 only) and IPv6 only, and fails when a build does not have the flags and
settings of its variant. It then runs clang with `-Wthread-safety -Werror` on
every C++ file of our components that the build compiled, with the flags and include paths of that build, so the
lwIP transports, the ntp_server loop and the PPS drain are checked in each. The DHCP scan is compiled in the first
two, but clang reports nothing there, because the `LwIPLock` of ESPHome carries no attribute. In four cases the
dual-stack build also has one statement that takes a lock or asserts that it is held removed from a copy of a file,
and clang must report the violation that this leaves.

Then it writes a maintainability report on `components/` and `tests/core/`. You can also run it alone with
`tests/complexity.py`. It lists the most complex functions and the duplicate blocks (lizard), and the functions
that nothing calls (cppcheck's `unusedFunction`). It fails when a tool fails or a number is over its limit. The
limits are set per directory in `LIMITS` in `tests/complexity.py`:

| | `components/` | `tests/core/` |
| --- | ---: | ---: |
| a function's cyclomatic complexity | 20 | 25 |
| a function's non-comment lines | 60 | 80 |
| duplicate blocks | 1 | no limit |
| functions called nowhere | 0 | 0 |

The limits only go down. If a change needs a higher one, say why in the commit message. A function that exists
for users' lambdas goes in `ALLOWED_UNUSED`, and an entry there that is no longer unused fails the step.
`--max-ccn`, `--max-nloc`, `--max-duplicates` and `--max-unused` replace a limit in every directory.
`--report-only` turns the limits off.

It then runs the licence self-check, `tests/licence_check.py`, which you can also run alone. Add `--diff <base>`
to check only the lines added since a commit. For each directory it counts how often our files name another
NTP program, cite its source files, or use its identifiers or configuration words. Hits in our code are listed
for a person to read. Hits in files that compare against that program, or run it, are only counted. A hit in our
code that a person has read and accepted is listed in `ACCEPTED` in `tests/licence_check.py`. Over the whole tree
the check fails when the hits differ from that list, so a new hit needs a person to read it and add it. With `--diff`
it only reports.
This is release gate 4.

Then it runs the compile matrix check, `tests/matrix_check.py`, which you can also run alone. It fails when a file
`tests/components/<component>/test[-variant].<platform>.yaml` is selected by no entry of the compile matrix in
`.github/workflows/tests.yml`, when a YAML file there is neither a test of a platform that
`tests/components/build.py` knows nor shared config (`common*.yaml`), and when a matrix entry selects no test file,
names a component or a platform for which it selects none, or has an option other than `-c` and `-t`. `build.py`
refuses to run on such a YAML file as well. The self-test, `tests/matrix_check_test.py`, runs the check on fixtures
for each of these cases and for a clean tree, and `tests/lint.py` runs the self-test too.

Last, it runs the ESPHome version check, `tests/version_check.py`, which you can also run alone (add
`--esphome <checkout>` to compare with an ESPHome source checkout, as `tests/lint.py` does). Two kinds of version
are named in the tree. The tested release (`tests/requirements.txt`, `ESPHOME_REF` of the workflow, the header of
`tests/requirements-lint.txt`, the clone commands here and in `tests/lint.py`, the README of the ntp component, and
`__version__` of the checkout) must be the same everywhere, compared as year.month.patch. The series (year.month)
that `.clang-format`, `tests/components/build.py`, the README of the ntp component and `docs/dev/design.md` name must
be the first two numbers of it. The minimum release (`MIN_ESPHOME`, the message the README quotes, the message
`tests/components/config_checks.py` expects) must be the same everywhere too, and the short form in the README
(year.month) must be its first two numbers. The minimum may be older than the tested release, never newer, and
`OLD_ESPHOME` in `tests/components/config_checks.py`, the release that file runs to see the refusal, must be older
than the minimum. With a checkout, the pins of `clang-format`, `ruff` and `pylint` in `tests/requirements-lint.txt`
must be the pins in its `requirements_test.txt` and `requirements_dev.txt`. A version with a suffix, such as
`2026.12.1b1` or `2026.12.1-dev`, is not accepted. Every match in a file is compared, and a place with no match is
an error. The message names the place and the precision it compared at. The mentions of 2026.12 in `TODO.md` are
not checked. `tests/version_check_test.py` checks the check on fixtures, and `tests/lint.py` runs it.

## Against a real chrony

    CHRONYD=/path/to/chronyd python3 tests/host/chrony_test.py   # ~6 min; --steady-lines N

This builds `tests/host/ntp-host.yaml`, the real component with the BSD transport, as a host program. It starts
`chronyd -d -x -U -u $USER` on 127.0.0.1:11123, with no root and no clock control, and runs the client against
it. Each step waits for what it checks, with the check's limit as its deadline:

1. SYNCED, within 30 s.
2. The steady-state status lines, from 60 s on (24 by default).
3. HOLDOVER after chronyd is stopped, within 170 s (8 unanswered polls).

Without chronyd the test reports SKIPPED.

## ntp_server host tests

    python3 tests/host/server_test.py            # ~2 min with the builds; --steady-lines N
    python3 tests/host/families_test.py          # ~7 min with the six builds, then until every client syncs

`server_test.py` builds and runs three host programs:

- `tests/host/ntp-server-host.yaml`: the local clock at stratum 3, dual stack, on port 11124.
- The client's `ntp-host.yaml`, pointed at that server over 127.0.0.1.
- `ntp-relay-host.yaml`: our client over `::1`, and a second ntp_server on [::1]:11125 that serves it.

It also sends raw packets over IPv4 and IPv6: valid requests, other modes and lengths, and a burst from one
address to hit the rate limit. With `chronyd` on the PATH (or in `CHRONYD`) it also runs `chronyd -Q` against
the server. That is unprivileged and doesn't set the clock. The test runs until both clients have logged their
steady-state status lines.

The offset checks send raw requests from a script that is a normal process. On a busy machine the script reads its
clock late, after the server has stamped the reply, and the offset moves by half of that wait. So each check sends up
to four requests, stops at the first with a round trip under 1 ms, and judges the offset of the request with the
shortest round trip against half of that round trip plus 10 us, the error bound of RFC 5905 for any split of the
round trip between the two directions plus the truncation of the server timestamps. Every request must be answered,
and the shortest round trip must be under 9 ms, so the limit never exceeds 4.51 ms. The relay serves the model of
its client, which differs from the system clock by up to 1 ms, so its offset limit is a fixed 5 ms. A failure lists
the offset and round trip of every request. The IPv6 requests come from `::1`, and four of them stay below the
burst of 8 of the rate limit of the server they ask. A KoD reply fails the check. `--fake-offset 0.02` adds 20 ms to
the server timestamps the script reads, to see the checks fail.

`families_test.py` builds ntp-server-host.yaml and ntp-host.yaml three ways: IPv4 only, IPv6 only and dual
stack. For IPv6 only, ESPHome's IPv4 stays on and the build flag `-DNTP_DISABLE_IPV4` turns ours off. The test
checks which addresses each server answers on, and that each client syncs.

## clknetsim: chrony's simulation tests

    python3 tests/clknetsim/run.py              # everything, one scenario at a time
    python3 tests/clknetsim/run.py -j 15        # the scenarios side by side, same report in the same order
    python3 tests/clknetsim/run.py --list       # the scenarios; --only a,b runs some

[clknetsim](https://github.com/mlichvar/clknetsim) is the simulator behind chrony's `test/simulation`. It runs
unmodified programs as nodes of a simulated network. Each node has a separate clock error, and time runs far faster
than real time. `run.py` fetches clknetsim at a pinned commit into `build/clknetsim/`, so none of it is in this
repo. It builds the real components as ESPHome host programs and runs them against real `chronyd` processes:
our client against chronyd servers, and a chronyd client against our `ntp_server`. The test measures the node's
simulated system clock, which the client steps and slews as it does on a device.

It needs chronyd (in `CHRONYD` or on the PATH, else it reports SKIPPED), git, make and a compiler. It runs on
Linux only.

`-j N` simulates N scenarios at the same time (a value below 1 runs one at a time). Every scenario has a separate
run folder and socket folder, and every simulation uses the same seed (`SEED` in `run.py`), so the results do not
depend on N. Each scenario still has the 10 minute limit of `run.py`, which is wall time, so a width above the
number of cores can push a long scenario over it. The report is printed in scenario order.

The client takes the firmware build time as its era pivot, its first guess of the time and the earliest time
it accepts. The simulator builds pin it with the build flag `-DNTP_SIM_BUILD_TIME_UNIX_S` (`SIM_BUILD_TIME` in
`run.py`, 2026-01-01 UTC, before the simulated start of 2030-01-01). A simulator build made on any day gives
the same numbers, and a build made after the simulated start does not refuse the simulated time. The simulator
runner and `tests/glue/ntp-glue-test.yaml` define the macro, `components/ntp/build_time.h` reads it, and no
firmware config defines it. `tests/glue/run.py` fails when the value in the glue config differs from
`SIM_BUILD_TIME`.

The scenarios, their networks and their pass limits are chrony 4.8's, with `test.common`'s defaults unless the
test changes them. After `max_sync_time` the test checks the clock's maximum and RMS time and frequency error,
the time until it was in sync, sane packet intervals, and that a source is selected. Two of chrony's checks are
not ported: the lower bound on the sync time and the checks of chronyd's log lines.

| scenario | chrony test | what | limits (max / RMS time error) |
| --- | --- | --- | --- |
| defaults | 001-defaults | one server; client 0.1 s and 100 ppm off, 100 µs delay + 100 µs jitter | 1 ms / 300 µs |
| largetimeoffset-, + | 004-largetimeoffset | client 100 s off | 1 ms / 300 µs |
| externalstep-, + | 005-externalstep | the clock is stepped by 100 s in second 150 | 1 ms / 300 µs |
| largejitter | 006-largejitter | 100 ms jitter | 0.5 s / 0.1 s |
| largewander | 007-largewander | frequency wander 0.1 ppm per second | 5 ms / 1 ms |
| sourceselection1, 2 | 009-sourceselection | five servers, 1 or 2 of them wrong by whole seconds | 1 ms / 300 µs |
| sourceselection3 | 009-sourceselection | 3 of 5 wrong: no majority, must never synchronise | (must fail them) |
| asymjitter | 011-asymjitter | 500 µs jitter, 97 % of it one way; 100000 s | 1 ms / 300 µs |
| intermittent | 014-intermittent | network up 1200 s of every 10000 s; 100000 s | 0.1 s / 2 ms |
| packetloss | 125-packetloss | a third of the packets lost; 20000 s | 1 ms / 300 µs |
| server_defaults | 001-defaults | our `ntp_server`, a chronyd client 0.1 s and 100 ppm off | 1 ms / 300 µs |
| clock_set | (none) | our `ntp_server` with `local_stratum`, on a clock that starts at 1970 until our client sets it | see below |

Where these differ from chrony's tests:

- `shim.c` is a small preload library between ESPHome's main loop and clknetsim, which itself is unpatched.
  clknetsim expects a program that waits in `select()` on its sockets. The shim ends the loop's sleep when a
  packet arrives and stamps the packet, as a real kernel does. It also starts an `adjtime()` slew at the call,
  as a kernel does. clknetsim would start it at the next full second, which makes the client's 1 Hz
  system-clock follower ring.
- In `sourceselection3` the wrong servers are first in the list and answer first. Like chronyd, the client
  selects nothing and never touches the clock. The test checks that it never logs "synced". chrony's test
  checks for its "no majority" message instead.
- `packetloss` has one client. chrony's has two, which are also peers of each other, and there is no peer mode
  here.
- 003-largefreqoffset (0.5 % and 5 %) is not ported, because `max_frequency` ends at 2000 ppm.
- `clock_set` is ours and has no chrony counterpart. Our node runs the client and `ntp_server` with only
  `local_stratum`, and its clock starts at 1970, as on a device without an RTC. Its server is out of reach for
  the first 30 s. A second chronyd polls our server with `noselect` and logs every reply. The test checks that
  the replies say LI 3 and stratum 16 until the client has set the clock, and LOCL after that.

### Release gates

The release gates are CI checks:

| gate | what | where |
| --- | --- | --- |
| 1 | the mean p95 of the clock error over the seeds is at most 1.5 times that of a base commit | the `gates` job |
| 2 | the mean NTP requests per hour over the seeds is at most 5 percent above that of chronyd | the `gates` job |
| 3 | the test suites pass | the other jobs |
| 4 | no unaccepted hit in `tests/licence_check.py` | the `lint` job |

Both gates run every scenario of `baseline.py`: the client scenarios ported from chrony, and the ports of the
simulator scenarios. All of them run under clknetsim. Gate 1 also runs the simulator scenarios as `ntp_sim`, which
models the clock and does not run it.

The `gates` job runs two commands. The first fetches clknetsim and builds the host builds, the second runs the gates:

    python3 tests/clknetsim/baseline.py --build-only
    python3 tests/clknetsim/baseline_gate.py --base-file tests/clknetsim/gate_base.json --tip . --no-build \
        --chronyd <chronyd 4.8> -j "$(nproc)"

In CI the second command runs in a network namespace that has only a loopback interface. The command exits 1
when a scenario fails. It also fails when a scenario has a number on only one side of a comparison, or when
chronyd has none. The only scenarios left out are those that `baseline.py` says it does not port.

Every clknetsim scenario runs once per seed, one seed after the other, each with all of `-j`. The second command
runs the seeds 101, 1, 2 and 3 (`SEEDS` in `baseline_gate.py`). A seed is the `CLKNETSIM_RANDOM_SEED` of its runs.
It seeds the random bytes that every node reads and the random numbers of clknetsim: the frequency walk of the
clocks and, in the scenarios ported from chrony, the network delays. The delays and stalls of the scenarios ported
from the simulator are drawn from a seed in each scenario, so they are the same in every run. `ntp_sim` runs once,
with the seeds in its scenarios. `baseline.py --seed <n>` runs the scenarios for one seed, in run folders that carry
the seed. The command prints the time of each seed: with `-j 10` one seed took 278 to 333 seconds, and the four
seeds of the tip 1206 seconds. The limit of the `gates` job is set by `timeout-minutes` in the workflow.

Gate 1 compares the mean p95 of the tip with the base. The table also shows the lowest and highest ratio of one
seed. Gate 2 compares the mean requests per hour of ours with the mean of chronyd, which sees the same random
streams, plus a margin of 5 percent of the mean of chronyd (`MARGIN` in `baseline_gate.py`). The table shows the
mean, the lowest and highest value and the standard deviation of one seed of ours, and the limit. A seed with no
number fails the gate.

The margin is proportional to the number of requests. In the simulator scenarios it is 2.9 to 3.0 requests per hour
in `eth_1`, `wifi_1` and `wifi_holdover`, 6.0 in `eth_holdover`, 8.8 in `eth_3`, `wifi_3` and `eth_falseticker`, and
17.0 in `eth_kod`. In these eight scenarios the mean of ours is within 1.6 requests per hour of that of chronyd, and
the difference has a standard deviation below 0.5 over eight seeds. Gate 2 therefore lets a client that sends up to
5 percent more requests than chronyd pass in those scenarios.

#### What the gates catch

Gate 1: when a change does not alter what the client does in a scenario, the tip measures the number of the base and
the ratio is 1.00. The p95 of a scenario varies between seeds. Over the four seeds, `intermittent` has a mean of
2178 and a standard deviation of 1386 (in µs), and `largejitter` 49065 and 37462. A change that moves the random
stream a client sees, such as the number or the timing of its packets, draws new values from the same seeds, and the
gate judges that draw as well as the change. The numbers below are those of the base commit on the four seeds of the
gates and on the seeds 4 to 7 (`baseline.py --seed <n> --json <file>`). Take the eight seeds, and split them every
possible way (70 ways) into four for the base and four for the tip.

- False failures: with no change, the tip fails the 1.5 times check for `intermittent` in 11 splits (16 percent),
  for `largejitter` in 18 (26 percent) and for `sourceselection1` in 14. Twelve of the 13 scenarios ported from
  chrony fail in at least one split, and no scenario ported from the simulator does. After a change at parity that
  moves the stream, measure both trees on other seeds (`baseline.py --only <scenario> --seed <n>` in each) and
  compare the means: a regression shows on the other seeds as well, a draw does not.
- Missed regressions: when the p95 of the tip is 2 times that of the base in every seed, the splits catch it in 45
  of 70 for `largejitter`, in 57 for `intermittent`, in 55 to 61 for ten other scenarios ported from chrony, in 70
  for `sourceselection3` and in 68 to 70 for the scenarios ported from the simulator. All 70 splits catch it in
  every scenario only above 3.25 times (`largejitter`). A regression of less than 1.5 times in the mean is not
  caught in any scenario.

Gate 2: the difference between ours and chronyd also varies between seeds. For `wifi_boot_stalls` it has a mean of 9.2
requests per hour and a standard deviation of 10.1 over the four seeds, and 6.2 and 7.9 over the eight. The limit is
16.4 above chronyd. Gate 2 judges the mean of four seeds, which has a standard deviation of 3.95 (7.9 divided by the
square root of 4), so the limit is 4.2 standard deviations of that mean away from a client with no difference to
chronyd. The present client is above chronyd in `wifi_boot_stalls`: on the four seeds of the gates it has 336.8 against
a limit of 343.9, 7.1 requests per hour of headroom. Of the 70 choices of four of the eight seeds, none fails
`wifi_boot_stalls` or `eth_3`, and 8 fail `asymjitter`, where chronyd has 7.7 requests per hour, the margin is 0.4 and
the difference has a standard deviation of 1.9.

`tests/clknetsim/gate_base.json` holds the base numbers and the commit they were measured at. To move the base,
measure a commit with `python3 tests/clknetsim/baseline_gate.py --base <commit> --tip . --chronyd <chronyd 4.8>`
and copy `build/gates/<first 7 characters of the commit>.json` over it. The base runs with the same four seeds as
the tip, and the file holds the mean over the seeds of the p95 of each scenario, which is what gate 1 compares the
mean of the tip with.

The file holds the numbers of the commit that it names. That commit pins the build time of the simulator builds, so a
rerun gives the same numbers for the same chronyd, clknetsim and ESPHome.

## Compile tests

    python3 tests/components/build.py                   # all of them, ~6 min warm (ccache)
    python3 tests/components/build.py -c ntp -t host     # one component, one platform
    python3 tests/components/build.py --config-only      # `esphome config` only, seconds
    python3 tests/components/build.py -c ntp_server -s ipv6 false   # IPv4-only ntp_server

The test files use the layout of ESPHome's `tests/components/<component>/`. `common.yaml` holds the component's
config. Each `test[-<variant>].<platform>.yaml` adds the platform's network and includes `common.yaml` through
dict-style `packages:`. Shared buses come from `tests/test_build_components/common/`, which is a copy of
ESPHome's UART package.

ESPHome's `script/test_build_components` wraps each file in its `build_components_base.<platform>.yaml`.
`build.py` does the same with a copy of those bases: esp32-pico-devkitm-2, lolin_c3_mini, esp32-p4-evboard and
host, with the logger at VERY_VERBOSE. It adds `external_components` pointing at this library, so the test files
stay as they would be in ESPHome. The wrappers and builds go to `build/component-tests/`.

| test | what it covers |
| --- | --- |
| ntp/test.esp32-idf.yaml | Wi-Fi, dual stack, stock sntp alongside, IPv6 literal, every entity, action and trigger (common.yaml) |
| ntp/test.esp32-p4-idf.yaml | the same on an ESP32-P4 with Ethernet (IP101) |
| ntp/test.esp32-c3-idf.yaml | the same on a single-core ESP32-C3 over Wi-Fi |
| ntp/test.host.yaml | the same on the host: BSD transport, OpenSSL's MD5 (ESPHome's `md5`) |
| ntp/test-ipv4.esp32-idf.yaml | IPv4 only (`network: enable_ipv6: false`), DHCP option 42 |
| ntp/test-ipv6-only.esp32-idf.yaml | IPv6 only through the build flag `-DNTP_DISABLE_IPV4` |
| ntp/test-ota.esp32-idf.yaml | test.esp32-idf.yaml with `ota:`: the OTA state listener (the other tests have no `ota:`) |
| gps_pps/test.esp32-idf.yaml | the GPS on the shared UART, PPS on GPIO4, every entity |
| gps_pps/test-refclocks.esp32-idf.yaml | two GPS modules, each on a separate UART and PPS pin, as reference clocks of one ntp client (PPS0, PPS1), and ntp_server on that client |
| ntp_info/test.esp32-idf.yaml | ntp_info with every entity, the clock's and two servers' (common.yaml), some on sub-devices; ESP32 over Wi-Fi |
| ntp_info/test.host.yaml | the same on the host |
| ntp_server/test.esp32-idf.yaml | a WT32-ETH01-style node: LAN8720, GPS RX on GPIO5, PPS on GPIO35, gps_pps + ntp client as sources, every entity; `-s ipv6 false` for IPv4 only |
| ntp_server/test-refclock.esp32-idf.yaml | the same node with gps_pps as the ntp client's reference clock (`ntp_id`, every refclock option), ntp_server on the client, ntp_info's texts |
| ntp_server/test-ota.esp32-idf.yaml | test.esp32-idf.yaml with `ota:`: ntp_server's and the client's OTA state listeners |
| ntp_server/test.host.yaml | the host: the ntp client and the local clock as sources |

The tests build the client in all three sizes: with no reference clock slot (the ntp tests), with one
(ntp_server/test-refclock) and with two (gps_pps/test-refclocks.esp32-idf.yaml). They also build it with and
without an `ntp_server` on the client. `config_checks.py` reads the slot count from the generated build file.
`tests/run.py` also builds the simulator as a client alone, with no slots and no loop detection, and checks that
it prints the same as `ntp_sim`. Both runs must exit with status 0, and the report names a run that does not,
with the end of its output. With `dhcp: true` the code generator sets `CONFIG_LWIP_DHCP_GET_NTP_SRV`,
`..._MAX_NTP_SERVERS` and `CONFIG_LWIP_SNTP_MAX_SERVERS`.

## GitHub Actions

`.github/workflows/tests.yml` runs the same commands, with one job per area:

| job | what it runs | time |
| --- | --- | --- |
| `lint` | `tests/lint.py`, `build.py --config-only` and `config_checks.py` | |
| `unit` | `tests/run.py` plain, under ASan + UBSan and under TSan | ~2 min each |
| `host` | `tests/glue/run.py` and the `tests/host/*_test.py` | ~15 min |
| `compile` | every compile test, one job per group | ~10 min cold, less with the caches |
| `clknetsim` | `tests/clknetsim/run.py -j` with one worker per core | ~6 min, an estimate: the builds and about 990 s of scenarios on 4 cores |
| `gates` | release gates 1 and 2: `tests/clknetsim/baseline.py --build-only`, then `tests/clknetsim/baseline_gate.py` (see [Release gates](#release-gates)) | |

`config_checks.py` runs its cases side by side as well (`-j N`, default the number of cores up to 8, a value
below 1 runs one at a time) and prints the report in case order. It needs no ESP-IDF download, because `esphome
config` and `compile --only-generate` stop before the toolchain.

ESPHome comes from `tests/requirements.txt`. chronyd is chrony 4.8, built from its release tarball and pinned by
SHA-256, not the runner's package. The workflow runs on every push to any branch and every pull request. You can also
start it by hand: Actions > tests > Run workflow, then pick the area.
