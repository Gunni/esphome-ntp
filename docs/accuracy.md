# Accuracy

Part of the [esphome-ntp README](../README.md) documentation.

The chart in the README shows hardware measurements only. The simulator results and the chronyd comparison
further down were measured in simulation and on loopback. They are background, and are not in the chart.

## On hardware (2026-12-05 to 12-07)

### Method

- **Reference.** An independent timestamper with a separate GPS receiver and PPS. It is not this library's
  `gps_pps` node, and the boards under test report nothing themselves. It is described under
  [Measurement setup](#measurement-setup).
- **What is measured.** Each board pulses a GPIO at every whole second of its system clock. The reference
  stamps the rising edge and finds the nearest reference PPS edge, within 0.5 s. The error is the time between
  the two. There is one sample per second.
- **Runs.** Four blocks of about 6 h. Each block started with a 900 s settling time, which is not scored. In
  every block each board ran one clock source, and the sources moved between boards from block to block.
- **Boards.** A GPS-PPS node (an ESP32-P4 on Ethernet, running `gps_pps` with a GPS module), an ESP32-P4
  on Ethernet, and two ESP32-C6 boards on Wi-Fi (a nanoESP32-C6 and a Seeed XIAO ESP32-C6).
- **Clock sources.** esphome-ntp with `gps_pps`. esphome-ntp against one LAN server, which was the GPS-PPS node
  running `ntp_server`. esphome-ntp against a local chronyd plus two public pool servers. ESPHome's `sntp`.
  ESPHome's `homeassistant` time.

### Measurement setup

A Raspberry Pi 5 with a GPS HAT supplies the reference PPS. A Raspberry Pi Pico timestamps edges on several
inputs with its PIO state machines. All inputs share one counter, which ticks every 16 ns. The reference PPS
goes to one input and each board's pulse to another. A last input gets the reference PPS a second time, as a
self-check of the timestamper. Every signal wire has a 330 ohm resistor in series at the Pico, and every board
shares a ground with the Pico. Each board under test runs a small test-only component that raises a GPIO at the
start of every second of its system clock. An `esp_timer` wakes it shortly before the second, and a second
`esp_timer` with ISR dispatch spins with interrupts masked until the exact microsecond and then sets the pin.
A pulse that would come late is dropped instead of sent late. The Pico streams the edge times over USB to the
Pi, which logs them. On the self-check input, the difference between the two reference edges was 0 ns at
p99 and 16 ns at most.

Parts:

- Raspberry Pi 5 with an Adafruit Ultimate GPS HAT (MTK3339, PA6H module) and its antenna, for the
  reference PPS. The Pi also runs the logger.
- Raspberry Pi Pico (RP2040) as the timestamper, powered over USB from the Pi.
- One 330 ohm resistor per signal wire, a breadboard and jumper wires.
- The boards under test, each on its own power supply, with one GPIO and one ground wired to the Pico.

### Results

The table shows |error| in milliseconds per 6 h run. Each value is a range over the runs of a setup. For
p25-p75 the range goes from the smallest p25 to the largest p75.
[accuracy/hardware-2026-12.csv](accuracy/hardware-2026-12.csv) has every run, with p5 to p99, sample counts and
notes. [accuracy/chart.py](accuracy/chart.py) draws the chart from that file.

| Setup | Board | Runs | p25-p75 | p50 | p99 | worst |
| --- | --- | --- | --- | --- | --- | --- |
| esphome-ntp, `gps_pps` | ESP32-P4, Ethernet | 4 | 0.013-0.025 | 0.019-0.020 | 0.031-0.032 | 0.036-0.045 (block 1: 1.39) |
| esphome-ntp, one LAN server | ESP32-P4, Ethernet | 3 | 0.007-0.061 | 0.015-0.028 | 0.110-0.308 | 0.13-0.33 |
| esphome-ntp, local chronyd + 2 pool servers | ESP32-P4, Ethernet | 1 | 0.57-1.15 | 0.66 | 1.49 | 1.52 |
| esphome-ntp, one LAN server | ESP32-C6, Wi-Fi | 2 | 0.17-0.60 | 0.28-0.38 | 0.54-0.84 | 0.86-6.8 |
| esphome-ntp, local chronyd + 2 pool servers | ESP32-C6, Wi-Fi | 2 | 0.26-1.51 | 0.31-1.43 | 0.43-1.97 | 0.61-2.0 |
| ESPHome `sntp` | nanoESP32-C6, Wi-Fi | 1 | 0.67-2.8 | 1.56 | 13.8 | 15.0 |
| ESPHome `sntp` | XIAO ESP32-C6, Wi-Fi | 1 | 0.28-1.02 | 0.63 | 3.5 | 3.9 |
| ESPHome `homeassistant` | XIAO ESP32-C6, Wi-Fi | 1 | 9.8-24.3 | 17.0 | 31.6 | 32.0 |
| ESPHome `homeassistant` | nanoESP32-C6, Wi-Fi | 1 | 35.5-89.8 | 62.8 | 115.5 | 116.6 |

The two esphome-ntp server setups differ only in the servers. "One LAN server" polls the GPS-PPS node, which
runs `ntp_server` on the local network. The other setup polls a local chronyd and two public pool servers.

What the runs showed:

- **`gps_pps`** had a median of about 20 µs and a p99 of 31 µs in every block. In block 1 one sample was
  1.39 ms off. Its cause was not examined.
- **esphome-ntp on Ethernet** with one LAN server stayed at a median of 15-28 µs. The one Ethernet run against a
  local chronyd and two pool servers (block 1) had a median of 0.66 ms. Over the last 3 h of that block its
  error walked from about -0.65 ms to -1.49 ms. The cause was not examined.
- **ESPHome `sntp`** gives a sawtooth on both Wi-Fi boards. The clock runs at the board's rate and is set
  forward about every 890 s, by about 5 ms on the nanoESP32-C6 and about 1.5 ms on the XIAO. The scored numbers
  depend on where the 900 s settling time cuts the sawtooth.
- **ESPHome `homeassistant`** drifted in a straight line at the board's crystal rate for the whole scored
  window. That was -1.43 µs/s on the XIAO (about -32 ms after 6 h) and -5.34 µs/s on the nanoESP32-C6 (about
  -117 ms). The clock is only set when Home Assistant syncs the time, and no sync moved it within the window.
- **The crystal rates belong to the boards.** The same board drifted at -5.7 µs/s within an `sntp` tooth and at
  -5.3 µs/s under `homeassistant`. The XIAO drifted at -1.6 and -1.4 µs/s. So the rate belongs to the board,
  and the source only decides whether and how it is corrected.

### Caveats

- **One run.** There were four 6 h blocks with one pass each. There are no repeats and no confidence
  intervals.
- **Board and source are mixed.** In each block every source ran on one board only. So the effects of the board
  (crystal, antenna, Wi-Fi) are not separated from the effects of the source.
- **Wi-Fi depends on the network.** The Wi-Fi environment was not controlled. In block 2 the access point
  changed once for about 30 min. Results on another network will differ.
- **Internet servers from Iceland.** The pool and `sntp` results were measured over a well-connected national
  network in Iceland. Elsewhere they are likely worse.
- **One reference receiver.** The reference is a single GPS receiver. It lost its edges for 445 s in block 2,
  and those seconds are not scored.
- **A rig event is left out.** In block 2 one extra edge (-230 ms) appeared on two boards in the same second,
  probably caused by the test rig. The table and chart leave it out, and the CSV notes it.
- **Not covered.** Day and night or temperature effects, behaviour after a cold boot or a long outage, other
  chips, other ESPHome versions, and `sntp` or `homeassistant` on Ethernet.

## Simulator results

These are ten scenarios of 1-6 h of virtual time each, on the default seeds. Together they take about 1 s to run.

Here the error is the model's time minus true UTC. It is measured every second after the clock has settled,
which takes 15 min on Ethernet and 30 min on Wi-Fi. The crystal runs at +20 ppm (-35 ppm in eth_3), with a
±0.5 ppm temperature swing over 4 h and a random walk. Each run boots with the time 3 days off.

| Scenario | Converged | \|err\| p50 / p95 / max | Notes |
| --- | --- | --- | --- |
| eth_1 (one server) | < 1 ms from the first sync (1 s) | 11 / 31 / 47 µs | settles at poll 6 |
| eth_3 (three biased ±15 µs) | same | 15 / 33 / 49 µs | |
| eth_falseticker (+50 ms liar, marked prefer) | same | 17 / 35 / 50 µs | liar never selected |
| eth_kod (max_poll 5) | same | 9 / 22 / 28 µs | RATE'd source's next poll 5 intervals later (to 2 % more), poll stays 5; DENY'd source polled on |
| eth_saved_freq | same | 10 / 26 / 51 µs | |
| wifi_1 | < 2 ms from 110 s | 384 / 882 / 981 µs | mean +287 µs: the path's 0.5 ms asymmetry |
| wifi_3 (one goes away at 3 h) | < 2 ms from 7 s | 281 / 767 / 922 µs | |
| eth_holdover (all gone at 3 h) | | 10 / 27 / 45 µs before | drift +568 µs after 1 h, bound 4.2 ms; unsynced at 59 min |
| wifi_holdover | | 100 / 281 / 300 µs before | drift +64 µs after 1 h, bound 7.4 ms |
| wifi_boot_stalls (the link stalls 4-16 s every few seconds for 25 min; boot 415 s off; three servers and one that never answers) | first synced at 16 s, 1 s after a server had its three samples | 525 / 775 / 779 µs once the link is steady | up to 0.2 s off while it stalls, within the error bound |

All targets set for the algorithm hold in the simulator, on the default seeds and on seven others
(`--seed 11` to `17`):
- Ethernet: within 1 ms in 2 min, steady-state p95 < 150 µs.
- Wi-Fi: steady-state p95 < 2 ms.
- The falseticker is never selected.
- On a link that stalls for seconds, the first sync comes within a poll and a stall (45 s) of a server's third
  sample. chronyd would select the server at that point too.
- In holdover, the error stays within the error bound (at most 0.3 of it).
- Model UTC is monotonic and never steps after `make_step`'s limit.

The holdover bound is conservative because of the 1 ppm wander allowance.

These numbers are simulated and cover the algorithm only. On a device, timestamping in lwIP's tcpip task adds
noise, which the simulator only models roughly (10-30 µs, exponential). For real hardware, see
[On hardware](#on-hardware-2026-12-05-to-12-07) above.

## Against chronyd 4.8 (the baseline)

    python3 tests/clknetsim/baseline.py             # ~10 min after the builds (runs side by side)
    python3 tests/clknetsim/baseline.py --no-ours   # chronyd alone, ~1 min
    python3 tests/clknetsim/baseline.py --json a.json   # the numbers, to compare two commits

The yardstick is chronyd 4.8 itself. `baseline.py` runs chronyd as the client in the same clknetsim networks as
our host build, with the same clocks and seed. There are two sets of scenarios:

- the client scenarios of `run.py`, which are chrony's;
- the simulator's ten, ported to clknetsim. The port covers sim.cpp's oscillator, the Ethernet and Wi-Fi delay
  models, server biases, stalls, servers going away, and the simulator's client settings (polls of 16-64 s,
  makestep 1 s / 3).

chronyd runs with our defaults, `iburst` and `makestep 1 3`. The `--json` output also has chronyd as chrony's
tests run it, with no iburst and no makestep. Both clients are measured the same way, as clknetsim's error of
the node's system clock. ntp_sim measures our model instead.

Two things are not ported. One is the KoD of eth_kod, because a chronyd server doesn't send one on cue, so that
scenario uses three servers at max_poll 5. The other is a driftfile for our host build, so eth_saved_freq runs
for chronyd only. chronyd is built from the 4.8 tag, with `./configure` turning NTS, cmdmon and the libraries
off. Set `CHRONYD=` to use it.

The results below are for our code at c415932 and at 7bf2fd8, on 2026-12-04. 7bf2fd8 added maxslewrate 1/12,
the slew re-plan and the fuzzed reference time. They use chronyd 4.8, clknetsim f2ea05b and seed 101:

| chrony's scenario | chronyd: rms / max (µs) | ours c415932 | ours 7bf2fd8 | ours ec50eeb | ours with the asymmetry estimate | ours 7bf2fd8, crystal at 0 ppm (chronyd then) |
| --- | --- | --- | --- | --- | --- | --- |
| defaults | 102 / 216 | 78 / 197 | 78 / 192 | 85 / 189 | 85 / 189 | 102 / 215 (102 / 216) |
| largetimeoffset± | 108 / 215 | 74 / 129 | 74 / 129 | 83 / 134 | 83 / 134 |  |
| externalstep± | 126-135 / 279-294 | 73 / 127 | 73 / 127 | 82 / 134 | 82 / 134 |  |
| largejitter | 14460 / 49787 | 13580 / 50816 | 14019 / 50659 | 20994 / 69082 | 20994 / 69082 |  |
| largewander | 148 / 537 | 159 / 621 | 159 / 600 | 199 / 754 | 199 / 754 | 145 / 504 (148 / 537) |
| sourceselection1, 2 | 108, 103 / 148, 137 | 204, 204 / 251, 254 | 203, 212 / 264, 282 | 177, 181 / 235, 240 | 177, 181 / 235, 240 | 111 / 162 (108 / 148) |
| asymjitter | 54 / 199 | 150 / 516 | 165 / 697 | 247 / 560 | 100 / 204 | 200 / 718 (54 / 199) |
| intermittent | 311 / 878 | 324 / 879 | 338 / 854 | 291 / 676 | 291 / 676 | 335 / 881 (311 / 878) |
| packetloss | 68 / 120 | 153 / 226 | 160 / 241 | 148 / 237 | 148 / 237 | 37 / 73 (37 / 71) |

| simulator's scenario | chronyd: \|err\| p50 / p95 (µs) | ours c415932, same port | ours 7bf2fd8, same port | ours ec50eeb, same port | ours with the asymmetry estimate, same port | ours ntp_sim c415932 / 7bf2fd8 |
| --- | --- | --- | --- | --- | --- | --- |
| eth_1 | 10 / 31 | 16 / 48 (mean +18) | 17 / 48 (mean +18) | 20 / 53 (mean +19) | 20 / 53 (mean +19) | 11 / 31, 11 / 31 |
| eth_3 | 15 / 38 | 34 / 63 (mean -33) | 34 / 62 (mean -33) | 27 / 63 (mean -31) | 27 / 63 (mean -31) | 15 / 32, 15 / 33 |
| wifi_1 | 430 / 702 | 436 / 701 | 444 / 699 | 508 / 801 | 508 / 801 | 384 / 882, 384 / 882 |
| wifi_3 | 272 / 870 | 289 / 797 | 289 / 793 | 400 / 827 (mean +286) | 397 / 827 (mean +284) | 298 / 912, 281 / 767 |
| eth_falseticker | 12 / 36 | 23 / 53 | 23 / 51 | 24.3 / 56.3 (mean +23.1) | 24.3 / 56.3 (mean +23.2) | 14 / 38, 17 / 35 |
| eth_holdover (drift 1 h after) | 12 / 31 (+523) | 16 / 50 (+513) | 15 / 49 (+515) | 13 / 53 (+509) | 13 / 53 (+509) | 11 / 29 (+563), 10 / 27 (+568) |
| wifi_holdover (drift 1 h after) | 488 / 938 (-237) | 290 / 609 (-244) | 292 / 609 (-306) | 341 / 571 (-241) | 341 / 571 (-241) | 98 / 281 (+108), 100 / 281 (+64) |
| eth_kod (no KoD) | 9 / 22 | 20 / 36 | 21 / 37 | 19 / 37 (mean +19) | 20 / 37 (mean +19) | 9 / 22, 9 / 22 |
| eth_saved_freq | 11 / 28 | - | - | - | - | 10 / 25, 10 / 26 |
| wifi_boot_stalls | 142 / 301 (mean +21) | 359 / 409 (mean +358) | 467 / 507 (mean +444) | 635 / 669 (mean +606) | 500 / 809 (mean +532) | 621 / 797, 525 / 775 |

The columns at ec50eeb (main) and with the asymmetry estimate (SPEC 3.3a) were measured for this table, each from a
fresh build; the older columns at c415932 and 7bf2fd8 are not comparable with them row by row. Only eth_falseticker
shows decimals: its two columns agree to the whole microsecond, so one decimal tells them apart. The requests per hour
of the same runs:

| scenario | chronyd | ours ec50eeb | ours with the asymmetry estimate |
| --- | --- | --- | --- |
| defaults | 13.68 | 11.88 | 11.88 |
| largetimeoffset- | 13.68 | 11.88 | 11.88 |
| largetimeoffset+ | 13.68 | 11.88 | 11.88 |
| externalstep- | 15.48 | 11.88 | 11.88 |
| externalstep+ | 15.12 | 11.88 | 11.88 |
| largejitter | 13.32 | 11.88 | 11.88 |
| largewander | 56.52 | 51.84 | 51.84 |
| sourceselection1 | 64.8 | 61.92 | 61.92 |
| sourceselection2 | 65.52 | 61.92 | 61.92 |
| sourceselection3 | 64.8 | 62.64 | 62.64 |
| asymjitter | 7.09 | 4.68 | 6.62 |
| intermittent | 5.9 | 4.36 | 4.36 |
| packetloss | 14.58 | 10.98 | 10.98 |
| eth_1 | 58.5 | 58.33 | 58.33 |
| eth_3 | 176 | 175.67 | 175.67 |
| wifi_1 | 59 | 58.83 | 58.83 |
| wifi_3 | 176.83 | 175.17 | 175.17 |
| eth_falseticker | 175.83 | 175.5 | 175.67 |
| eth_holdover | 119.33 | 118.89 | 118.89 |
| wifi_holdover | 60.44 | 59.78 | 59.78 |
| eth_kod | 339.5 | 338.5 | 338.5 |
| wifi_boot_stalls | 328 | 323 | 324 |

What the comparison shows:

- Where ours is worse on Ethernet and in chrony's scenarios, the cause is the system clock, not the model. The
  host build's follower slews with `adjtime()` once a second and has no frequency to set. So the system clock
  lags the model by about one second of the crystal's error: +18 µs at +20 ppm, -33 µs at -35 ppm, and +98 µs
  at 100 ppm. With the crystal at 0 ppm ours matches chronyd, as the table's last column shows (eth_1:
  10 / 32 µs against 10 / 31 µs). ntp_sim, which measures the model, matches it too.
- asymjitter: with the asymmetry estimate the rms is 99.6 µs, from 247.3 µs without it, and 54.4 µs for chronyd. The
  estimate is used only when its t statistic is over the 99.95 % quantile (a two-sided 99.9 % test), so a window with
  few samples or little spread in the delays keeps k at 0. The rest of the gap to chronyd is not explained.
- In wifi_boot_stalls, ours ends at +532 µs mean error with the estimate, from +606 µs without it, against +21 µs for
  chronyd, with both on the stratum-1 servers. The gap is not explained. Dropping a reply whose round trip is over 3 s,
  the default of the `maxdelay` option of chrony, is not done. Counted as a spike it gives 342 requests per hour,
  against 328 for chronyd. Counted as a reply without a sample it gives 303 requests per hour and a mean error of +653
  µs.
