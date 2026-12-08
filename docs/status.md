# Status: what has run where

Part of the [esphome-ntp README](../README.md) documentation.

## Status: what has run where

This table shows what has run on real hardware, and what has only run in host builds and simulation:

| | on hardware | host builds and simulation only |
| --- | --- | --- |
| `ntp` client | two ESP32-P4 boards (dual-core RISC-V): one on Ethernet (IP101), one on Wi-Fi through an ESP32-C6 co-processor (ESP-Hosted); each against a chronyd on the local network plus public pool servers. In the accuracy run (2026-12-05 to 12-07): an ESP32-P4 on Ethernet and two ESP32-C6 boards (single-core RISC-V) on Wi-Fi, against one LAN server or a local chronyd plus two pool servers | |
| `ntp_info` | the two ESP32-P4 boards above | |
| DHCP option 42 | on a device with a real router: the two servers it offered became sources, one answered (first connect; now Ethernet only, see "`dhcp: true` is Ethernet only") | |
| IPv6 on a device | | compile-tested only |
| `ntp_server` | on an ESP32-P4 on Ethernet (the GPS-PPS node of the accuracy run), serving the run's esphome-ntp clients | also its host test |
| `gps_pps` | for days on that ESP32-P4 node with its GPS module, including the accuracy run | also unit tests on simulated NMEA and PPS streams |

- **Chips.** ESP32-P4 and ESP32-C6 boards have run it. No classic ESP32 (Xtensa) has, and the ESP32-C3 build
  is compile-tested only. ESP8266, RP2040 and LibreTiny are not supported.
- **Accuracy.** The boards were measured against an independent GPS PPS reference in four blocks of about 6 h,
  from 2026-12-05 to 12-07. The reference timed each board's once-a-second pulse. It was one run, and each
  clock source ran on one board per block. The results and their caveats are in
  [Accuracy](accuracy.md#on-hardware-2026-12-05-to-12-07).
- **Logs.** After a boot, the two ESP32-P4 boards synchronized to the local chronyd. On Ethernet, for example,
  the log showed a jitter of 64-94 µs, a delay of about 1 ms and an estimated error of about 3 ms.
- **Other figures.** The other accuracy figures in these docs come from the simulator, the host tests and
  clknetsim. They were measured in simulation or in host builds on loopback, and are labelled as such.

On-device tests still to do:

- the accuracy run again, with each clock source on every board under the same conditions, and on a Wi-Fi
  ESP32 (Xtensa) and a single-core ESP32-C3;
- IPv6: SLAAC, a name with an AAAA record first, and the fallback to IPv4;
- `ntp_server` on a device with a chronyd as its client;
- the ISR latency of `gps_pps` and its spikes while the flash cache is off;
- 8 servers at once beside `ntp_server`, to check lwIP's UDP pcb limit, and a check that each server gets a
  different source port.
