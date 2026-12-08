# Brief: implement the NTP client core

This is the brief for the implementer who writes the core. It is given verbatim.

---

**Project:** esphome-ntp (an NTP client, NTP server and GPS/PPS time source for ESPHome).

**Job:** write the NTP client core under `components/ntp/` from `docs/cleanroom/SPEC.md` and
`docs/cleanroom/INTERFACE.md`, wire the new server-name unit into the glue (INTERFACE.md section 4), write unit
tests for it from the specification, and make every existing test suite pass.

**What you may read, and nothing else:**

- `docs/cleanroom/SPEC.md`, `docs/cleanroom/INTERFACE.md`, this brief;
- the RFC folder you are given (plain-text RFCs; SPEC.md section 12 lists them);
- ESPHome's own source (the installed package, or a checkout you are pointed at), for its code style and APIs;
- the kept files that INTERFACE.md section 1.3 lists, and the test suites of its section 6.

**What you must not read or use:**

- the files INTERFACE.md section 1.1 lists, in any version: they are deleted on your branch; do not restore them,
  and do not look at them in git history;
- `git log`, `git blame`, `git show` of older commits, or diffs against them; the issue tracker and pull requests;
- the internet, and other NTP implementations' source or documentation; the literature SPEC.md cites only as you
  remember it, the formulas you need are in SPEC.md.

If SPEC.md is unclear or seems wrong somewhere, or a kept file or test seems to need behaviour SPEC.md doesn't give,
stop and report the question with options; don't fill the gap by guessing or by looking elsewhere.

**How to write it:**

- KISS. One responsibility per class and per function; small functions; plain data where a struct will do.
- Your own names and structure. Names say what a thing is in the terms of SPEC.md, not where it came from.
- ESPHome's C++ style (`.clang-format` in the repository, `this->` for members, `snake_case` functions,
  `trailing_underscore_` private members, `CamelCase` types, `UPPER_CASE` constants), C++17, no exceptions, no
  RTTI, no allocation after setup, no ESPHome or ESP-IDF includes in the core (INTERFACE.md 1.1).
- Comments explain why, not what; cite SPEC.md sections and RFC sections where a rule comes from.
- Everything runs on the main loop (INTERFACE.md section 5); the model is published through the kept `SeqLock`
  after every change.
- Statistical tables are computed from the formulas in SPEC.md section 8 (at start-up or first use), never typed in.

**Tests:**

- New unit tests in `tests/core/` (the kept `mini_test.h` harness), written from SPEC.md, one file per
  responsibility: polling and poll level, reply tests and sample intake, the spike test, both filters, the
  estimator (weights, fit, trimming, bounds; check the runs test and the t quantile against values you compute
  independently in the test from the same formulas, and against the limits SPEC.md states), reference clocks,
  selection, hysteresis and combining, the discipline, server names. Test behaviour through the public API where
  you can.
- These must pass (INTERFACE.md section 6): `python3 tests/run.py` (and with `--sanitize address`,
  `--sanitize thread`), `python3 tests/glue/run.py`, every `tests/host/*_test.py`, `python3 tests/clknetsim/run.py`,
  `python3 tests/components/build.py --config-only` and `python3 tests/components/build.py`, and
  `python3 tests/lint.py --esphome <ESPHome checkout>`. Run each once at the end; if one fails and the cause isn't
  clear after a look, report it instead of looping.
- Do not change a kept test to make it pass. If a kept test checks something SPEC.md changes on purpose
  (SPEC.md section 11), report it with the test, the check and the numbers.

**Scope:** `components/ntp/` (the core files and the glue's name-handling call sites only), `tests/core/` (your new
tests), `tests/CMakeLists.txt` (the list of core sources). Nothing else.

**Commits:** logical commits on your branch, each building, as you go (the session may stop at any point). Don't
merge, rebase or push unless told.

**Report:** result; commits; how each suite was run and its outcome; every place where you had to interpret SPEC.md
(section, what you decided, why); open questions.
