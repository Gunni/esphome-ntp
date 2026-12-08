<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/img/header-dark.svg">
    <img src="docs/img/header-light.svg" alt="esphome-ntp: NTP for ESPHome that behaves like chrony: client, server, GPS + PPS stratum 1" width="880">
  </picture>
</p>

<p align="center">
  <a href="https://github.com/Gunni/esphome-ntp/actions/workflows/tests.yml"><img src="https://github.com/Gunni/esphome-ntp/actions/workflows/tests.yml/badge.svg?branch=main" alt="Tests"></a>
  <a href="https://github.com/Gunni/esphome-ntp/tags"><img src="https://img.shields.io/github/v/tag/Gunni/esphome-ntp?sort=semver" alt="Latest version"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/licence-GPLv3%20%2B%20MIT-blue" alt="Licence: GPLv3 + MIT"></a>
  <img src="https://img.shields.io/badge/framework-ESP--IDF-informational" alt="Framework: ESP-IDF">
</p>

I wanted my ESP devices to keep time as well as my servers do, so I wrote this. It is a drop-in
replacement for ESPHome's `time:` platforms that works the way chrony does: it compares several servers,
throws out the one that is wrong, and nudges the clock instead of jumping it. Give it a GPS module with
PPS and it will happily be the stratum 1 server for your network.

- **`ntp`**: the client (`time: - platform: ntp`).
- **`ntp_info`**: its state and statistics as Home Assistant entities (optional).
- **`gps_pps`**: a GPS + PPS reference clock.
- **`ntp_server`**: serves the time on UDP 123.

## How accurate

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/img/chart-dark.svg">
  <img src="docs/img/chart-light.svg" alt="Box plots of how far off the clock is, in milliseconds on a log scale, one box per 6 h run. Medians: esphome-ntp with GPS + PPS 0.019-0.020 ms; on Ethernet with one LAN server 0.015-0.028 ms, with a local chronyd and pool servers 0.66 ms; on Wi-Fi 0.28-0.38 ms with one LAN server, 0.31-1.4 ms with a local chronyd and pool servers; ESPHome sntp on Wi-Fi 0.63-1.6 ms; Home Assistant time on Wi-Fi 17-63 ms." width="880">
</picture>

The boards were measured against an independent GPS PPS reference. It was one run of four 6 h blocks, and each source ran on one board per block, so board and source effects are mixed. Wi-Fi results depend on the local network, and the reference is a single GPS receiver. [docs/accuracy.md](docs/accuracy.md) has the method, the caveats, every number, and the simulator and chronyd results.

## Quick start

```yaml
external_components:
  - source: github://Gunni/esphome-ntp@v0.1.0
    components: [ntp]

time:
  - platform: ntp
    servers:
      - 2.pool.ntp.org
      - 0.pool.ntp.org
      - 1.pool.ntp.org
```

[examples/](examples/) has complete configs for a client, a server, a GPS + PPS node and a node with an RTC.

## Documentation

| Page | What's in it |
| --- | --- |
| [ntp](components/ntp/README.md) | The client: requirements, options, examples, how it works, the log, IPv6 |
| [ntp_info](components/ntp_info/README.md) | The client's state and statistics as entities, grouped into sub-devices if you like |
| [gps_pps](components/gps_pps/README.md) | The GPS + PPS clock, on its own or as a reference clock of the client |
| [ntp_server](components/ntp_server/README.md) | The server: what it serves, the rate limit, address families |
| [Status](docs/status.md) | What has run on real hardware, what has only run in host builds and simulation, and what is left to test |
| [Accuracy](docs/accuracy.md) | The hardware measurement behind the chart, the simulator results and the comparison with chronyd 4.8 |
| [Standards](docs/standards.md) | Which parts of the RFCs are met, and which are not |

## Development

| Page | What's in it |
| --- | --- |
| [Contributing](CONTRIBUTING.md) | Code style, the tests to run, and the licence of contributions |
| [Design](docs/dev/design.md) | How the components work, the design choices and the source layout |
| [Testing](docs/dev/testing.md) | Every test suite and how to run it |
| [Concurrency](docs/dev/CONCURRENCY.md) | Which context runs which code, and how shared state is protected |
| [Clean-room spec](docs/dev/cleanroom/SPEC.md) | The behaviour spec that the client core was written from. See also its [interface](docs/dev/cleanroom/INTERFACE.md) and [brief](docs/dev/cleanroom/IMPLEMENTER_BRIEF.md) |
| [Release gates](docs/dev/gates-v0.1.0.md) | The checks that v0.1.0 must pass before release |
| [TODO](TODO.md) | Open work |

---

<sub>Made by Gunnar Guðvarðarson with Anthropic's Claude models Claude Opus 5.5, Claude Fable 5.2 and Claude Sonnet 5.5. The design, code, tests and docs were written in AI-assisted sessions and reviewed by the author.</sub>

The C++ code is under GPLv3. The Python code and everything else is under MIT. See [LICENSE](LICENSE).
