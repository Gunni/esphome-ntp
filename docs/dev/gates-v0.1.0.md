# v0.1.0 exit gates

Part of the [esphome-ntp README](../../README.md) documentation.

The release gates for v0.1.0, run on the final tree **8cb95a3**, 2026-12-05. All numbers come from simulation and
host builds, not hardware.

| gate | what | result |
| --- | --- | --- |
| 1. Performance | p95 \|error\| <= 1.5x the baseline 8790fe5's, per scenario | **PASS** (31 of 31, eth_saved_freq under clknetsim n/a; worst 1.35x, largewander) |
| 2. Packets | NTP requests per hour <= chronyd 4.8's, per scenario | **PASS** (22 of 22; closest 0.2 req/h under, eth_1 and wifi_1) |
| 3. Suites | run.py, config_checks, clknetsim, build (all configs), lint, ASan/TSan, the -O0 frame check | **PASS** (every suite; see [Gate 3](#gate-3-suites)) |
| 4. Licence | tests/licence_check.py over the whole tree: zero (c) items | **PASS** (0 (c) items; see [Gate 4](#gate-4-licence)) |

## How gates 1 and 2 were run

`tests/clknetsim/baseline_gate.py` runs both gates. From a clone of this repo, on Linux (here WSL, Ubuntu,
32 CPUs), with ESPHome 2026.11.2, and chronyd built from the chrony 4.8 source (it reports itself as
`DEVELOPMENT` because the tarball has no version file):

    export ESPHOME=<venv>/bin/esphome
    python3 tests/clknetsim/baseline_gate.py --base 8790fe5 --tip 8cb95a3 --chronyd <chrony-4.8>/chronyd -j 8

It exports both commits with `git archive` into `build/gates/`, and in each runs `tests/run.py --only sim`
(ntp_sim) and this checkout's `tests/clknetsim/baseline.py` (chronyd and chronyd-test at the tip, ours in both),
then prints the two tables below and exits 1 if a scenario fails. `--only defaults,eth_1` runs some scenarios
(`baseline.py --list` names them); the logs and each tree's numbers stay in `build/gates/`. The whole set takes
about 8 minutes per tree at `-j 8` after the builds; clknetsim is f2ea05b, the commit `run.py` pins.

baseline.py counts each client's traffic: clknetsim also writes its packet log, and every scenario reports
`requests_h`, the NTP packets the client node sent to port 123 (lost ones included) per hour of the whole run;
the chrony scenarios also get the p50 / p95 of \|error\| after `max_sync_time`. tests/clknetsim did not change
between 8790fe5 and 8cb95a3. The seeds are baseline.py's fixed ones, so both trees and chronyd see the same
networks and clocks, and a rerun gives the same numbers: from a clean clone, `--only defaults,eth_1` gave
the defaults and eth_1 rows of both tables below, to the last digit (gate 1: 126.0 / 129.2, 48.2 / 53.3 and ntp_sim's
30.9 / 38.3 µs; gate 2: 11.9 against 13.7 and 58.3 against 58.5 req/h).

The simulation set is the one of the earlier gate-1 runs: chrony's client scenarios under clknetsim, the
simulator's ten scenarios ported to clknetsim, and ntp_sim's ten (which measures the model, not the system
clock). Between 8790fe5 and 8cb95a3, tests/sim changed only in names (enum values, a typed UTC), not in its
scenarios.

## Gate 1: performance

p95 of \|error\| at 8cb95a3 against 1.5x that at 8790fe5:

| scenario | set | 8790fe5 p95 µs | 8cb95a3 p95 µs | limit (1.5x) µs | ratio | result |
| --- | --- | --- | --- | --- | --- | --- |
| defaults | clknetsim, chrony's | 126.0 | 129.2 | 189.0 | 1.03 | PASS |
| largetimeoffset- | clknetsim, chrony's | 114.5 | 129.6 | 171.7 | 1.13 | PASS |
| largetimeoffset+ | clknetsim, chrony's | 114.5 | 129.6 | 171.7 | 1.13 | PASS |
| externalstep- | clknetsim, chrony's | 111.5 | 129.6 | 167.2 | 1.16 | PASS |
| externalstep+ | clknetsim, chrony's | 111.5 | 129.6 | 167.2 | 1.16 | PASS |
| largejitter | clknetsim, chrony's | 28549.4 | 35779.1 | 42824.1 | 1.25 | PASS |
| largewander | clknetsim, chrony's | 301.7 | 407.1 | 452.5 | 1.35 | PASS |
| sourceselection1 | clknetsim, chrony's | 250.5 | 229.3 | 375.8 | 0.92 | PASS |
| sourceselection2 | clknetsim, chrony's | 278.6 | 235.9 | 417.9 | 0.85 | PASS |
| sourceselection3 | clknetsim, chrony's | 1051954.8 | 1051954.8 | 1577932.3 | 1.00 | PASS |
| asymjitter | clknetsim, chrony's | 370.6 | 497.6 | 555.9 | 1.34 | PASS |
| intermittent | clknetsim, chrony's | 735.5 | 623.2 | 1103.3 | 0.85 | PASS |
| packetloss | clknetsim, chrony's | 229.3 | 229.3 | 344.0 | 1.00 | PASS |
| eth_1 | clknetsim, simulator's port | 48.2 | 53.3 | 72.2 | 1.11 | PASS |
| eth_3 | clknetsim, simulator's port | 62.1 | 63.0 | 93.2 | 1.01 | PASS |
| wifi_1 | clknetsim, simulator's port | 698.6 | 801.2 | 1048.0 | 1.15 | PASS |
| wifi_3 | clknetsim, simulator's port | 793.0 | 827.1 | 1189.5 | 1.04 | PASS |
| eth_falseticker | clknetsim, simulator's port | 51.3 | 56.3 | 76.9 | 1.10 | PASS |
| eth_holdover | clknetsim, simulator's port | 49.1 | 52.8 | 73.7 | 1.07 | PASS |
| wifi_holdover | clknetsim, simulator's port | 609.2 | 571.3 | 913.9 | 0.94 | PASS |
| eth_kod | clknetsim, simulator's port | 36.9 | 37.1 | 55.4 | 1.01 | PASS |
| eth_saved_freq | clknetsim, simulator's port | - | - | - | - | n/a |
| wifi_boot_stalls | clknetsim, simulator's port | 507.2 | 668.6 | 760.9 | 1.32 | PASS |
| eth_1 | ntp_sim (model) | 30.9 | 38.3 | 46.3 | 1.24 | PASS |
| eth_3 | ntp_sim (model) | 33.4 | 36.6 | 50.1 | 1.10 | PASS |
| wifi_1 | ntp_sim (model) | 882.4 | 891.5 | 1323.6 | 1.01 | PASS |
| wifi_3 | ntp_sim (model) | 767.2 | 708.6 | 1150.8 | 0.92 | PASS |
| eth_falseticker | ntp_sim (model) | 34.8 | 42.6 | 52.2 | 1.22 | PASS |
| eth_holdover | ntp_sim (model) | 27.4 | 30.8 | 41.1 | 1.12 | PASS |
| wifi_holdover | ntp_sim (model) | 281.2 | 308.2 | 421.8 | 1.10 | PASS |
| eth_kod | ntp_sim (model) | 21.9 | 23.2 | 32.8 | 1.06 | PASS |
| eth_saved_freq | ntp_sim (model) | 26.4 | 29.9 | 39.6 | 1.13 | PASS |
| wifi_boot_stalls | ntp_sim (model) | 775.3 | 668.9 | 1162.9 | 0.86 | PASS |

eth_saved_freq has no clknetsim number for ours (the host build has no driftfile; baseline.py says so); its
ntp_sim row covers it. sourceselection3's p95 is the scenario's own large error, the same at both commits.

Result: **PASS** in all 31 scenarios with a number. The largest ratios are largewander (1.35x), asymjitter (1.34x) and
wifi_boot_stalls under clknetsim (1.32x). They were not investigated further, since they are within the limit.

## Gate 2: packets

NTP requests per hour, ours at 8cb95a3 against chronyd 4.8 in the same scenario:

| scenario | set | ours req/h | chronyd 4.8 req/h (limit) | chronyd-test req/h | result |
| --- | --- | --- | --- | --- | --- |
| defaults | clknetsim, chrony's | 11.9 | 13.7 | 13.3 | PASS |
| largetimeoffset- | clknetsim, chrony's | 11.9 | 13.7 | 13.7 | PASS |
| largetimeoffset+ | clknetsim, chrony's | 11.9 | 13.7 | 13.3 | PASS |
| externalstep- | clknetsim, chrony's | 11.9 | 15.5 | 14.0 | PASS |
| externalstep+ | clknetsim, chrony's | 11.9 | 15.1 | 14.0 | PASS |
| largejitter | clknetsim, chrony's | 11.9 | 13.3 | 13.3 | PASS |
| largewander | clknetsim, chrony's | 51.8 | 56.5 | 55.8 | PASS |
| sourceselection1 | clknetsim, chrony's | 61.9 | 64.8 | 64.8 | PASS |
| sourceselection2 | clknetsim, chrony's | 61.9 | 65.5 | 64.8 | PASS |
| sourceselection3 | clknetsim, chrony's | 62.6 | 64.8 | 64.8 | PASS |
| asymjitter | clknetsim, chrony's | 4.7 | 7.1 | 7.7 | PASS |
| intermittent | clknetsim, chrony's | 4.4 | 5.9 | 6.0 | PASS |
| packetloss | clknetsim, chrony's | 11.0 | 14.6 | 14.4 | PASS |
| eth_1 | clknetsim, simulator's port | 58.3 | 58.5 | - | PASS |
| eth_3 | clknetsim, simulator's port | 175.7 | 176.0 | - | PASS |
| wifi_1 | clknetsim, simulator's port | 58.8 | 59.0 | - | PASS |
| wifi_3 | clknetsim, simulator's port | 175.2 | 176.8 | - | PASS |
| eth_falseticker | clknetsim, simulator's port | 175.5 | 175.8 | - | PASS |
| eth_holdover | clknetsim, simulator's port | 118.9 | 119.3 | - | PASS |
| wifi_holdover | clknetsim, simulator's port | 59.8 | 60.4 | - | PASS |
| eth_kod | clknetsim, simulator's port | 338.5 | 339.5 | - | PASS |
| eth_saved_freq | clknetsim, simulator's port | - | 60.2 | - | n/a |
| wifi_boot_stalls | clknetsim, simulator's port | 323.0 | 328.0 | - | PASS |

chronyd runs with our client's defaults (`iburst`, `makestep 1 3`, our poll range); chronyd-test is chrony's
own test configuration, for reference only. eth_saved_freq is not ported for ours under clknetsim (no
driftfile), so it has no comparison. eth_kod has no KoD under clknetsim (a chronyd server doesn't send one on
cue).

Result: **PASS** in all 22 scenarios with a number. In the simulator's ports ours sends 0.2 to 5 requests/h fewer than chronyd
(both poll the same servers over the same range); in chrony's scenarios, 1.4 to 4.7 fewer.

## Gate 3: suites

Run on 8cb95a3 from a `git archive` copy in WSL, ESPHome 2026.11.2; the ESP-IDF compile tests on Windows.

| suite | measured | result |
| --- | --- | --- |
| `tests/run.py` | all passed; the 10 simulator scenarios, with ntp_sim and the client-only build printing the same | PASS |
| -O0 frame check (`ntp_frames_O0`, `-Wframe-larger-than`) | 18 objects built | PASS |
| `tests/run.py --sanitize address` (ASan + UBSan) | all passed | PASS |
| `tests/run.py --sanitize thread` (TSan) | all passed | PASS |
| `tests/glue/run.py` | 27 cases, 0 failed | PASS |
| `tests/components/config_checks.py` | 49 of 49 | PASS |
| `tests/clknetsim/run.py` | 14 scenarios, none skipped | PASS |
| `tests/components/build.py --config-only` | 15 of 15 | PASS |
| `tests/components/build.py -t host` | 3 of 3 | PASS |
| `tests/components/build.py -t esp32-idf -t esp32-c3-idf -t esp32-p4-idf` (Windows) | 12 of 12, no warnings in our component paths | PASS |
| `tests/host/families_test.py` | IPv4, dual stack and IPv6 | PASS |
| `tests/lint.py --esphome` (ESPHome 2026.11.2) | all passed | PASS |
| `tests/complexity.py`, components | CCN 19 (limit 20), NLOC 57 (limit 60), 1 duplicate (limit 1), 0 unused | PASS |
| `tests/complexity.py`, tests/core | CCN 22 (limit 25), NLOC 74 (limit 80), 0 unused | PASS |
| `tests/host/chrony_test.py`, `tests/host/server_test.py` | run at 867d088, 8cb95a3's parent (the tip differs only in SPEC.md) | PASS |

chrony_test and server_test need a settable clock, so they ran on a Linux machine rather than under WSL.

## Gate 4: licence

`tests/licence_check.py --list` over the whole tree. The script counts hits in four categories (program,
source, identifier, directive); the gate's "(c)" is the audit class of UPSTREAM.md's "Licensing" (a near line-by-line
translation, copied comments or tables, distinctive names). Each hit in our own files was judged by reading
its line.

| where | hits | what they are | class |
| --- | --- | --- | --- |
| TODO.md | 14 (12 program, 2 directive) | test plans that use chronyd and chronyc; the directives are minpoll / maxpoll in a chronyd client config line | (a) |
| the README's design guide (since removed) | 5 program | "behaves like chrony" | (a) |
| examples/ntp-server.yaml:41 | 1 program | the comparison with chronyd's local mode | (a) |
| tests/glue/test_ntp_client.cpp:951 | 1 program | "as chrony counts" | (a) |
| **our files, total** | **21** (19 program, 2 directive, 0 source, 0 identifier) | behaviour comparisons and test tooling | **0 (c)** |

Reference files (UPSTREAM.md's licensing citations, the tests that start chrony, CI, LICENSE) are counted but
not classed: program 492, source 47, identifier 38, directive 48.

The count is of 8cb95a3, before this page. This page compares with chrony throughout and, like docs/accuracy.md,
is in licence_check.py's list of reference files, so the whole-tree check reports the same 21 hits in our files.

Result: **PASS**, zero (c) items.

Since 8cb95a3: `docs/accuracy/chart.py`, 3 program hits, the chart label "local chronyd" naming the server that
some of the accuracy run's clients polled (a name, not text or code taken from it): (a). With the design guide removed, our files have 19
hits (17 program, 2 directive), still zero (c).
