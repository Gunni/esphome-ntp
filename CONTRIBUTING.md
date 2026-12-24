# Contributing

Issues and pull requests are welcome. Keep each one to one fix or one feature.

## Code

The code follows [ESPHome's code style](https://developers.esphome.io/contributing/code/). Run
`python3 tests/lint.py --esphome <path to an ESPHome checkout>` before a pull request. CI runs the same check.

The protocol and clock code in `components/ntp/` is plain C++17. It does not include ESPHome or ESP-IDF headers
and does not allocate after setup. Build-time settings come from defines that the code generator sets with
`cg.add_define`.

## Tests

Run these from the repo root:

    python3 tests/run.py
    python3 tests/components/build.py --config-only
    python3 tests/lint.py --esphome <path to an ESPHome checkout>

The first runs the unit tests and the simulator. It needs CMake and a C++17 compiler, but not ESPHome. The
second checks the compile tests' configs with ESPHome. Leave out `--config-only` to compile them as well.
The third compiles an ESP32-C3 image for its thread-safety check, so it needs the ESP-IDF toolchain that ESPHome
downloads on the first run, and `clang++` on the PATH.

A change to the protocol or the clock needs a unit test that fails without it.

CI runs every test on each pull request, including the host and clknetsim tests. The other suites are in
[docs/dev/testing.md](docs/dev/testing.md). On Windows, run `tests/run.py`, the host tests and the clknetsim
tests in WSL, or leave them to CI.

## Docs

Update the README, `docs/` and `examples/` when an option or its behaviour changes.

## AI-assisted contributions

They are welcome. You are responsible for them. Say so in the pull request.

## Licence

By contributing you agree that your work is published under this repo's [licence](LICENSE): C++ under GPLv3,
Python and everything else under MIT, as in ESPHome.
