// The glue tests' main (tests/glue/run.py builds it as an ESPHome host program): it replaces the generated main,
// as ESPHome's C++ unit tests do (tests/components/main.cpp there). The generated setup code never runs; the
// tests make the NTPClient objects.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#include "esphome/components/logger/logger.h"
#include "esphome/core/application.h"

// Auto generated code by esphome
// ========== AUTO GENERATED INCLUDE BLOCK BEGIN ===========
// ========== AUTO GENERATED INCLUDE BLOCK END ==========="

void original_setup() {
  // This function won't be run.

  // ========== AUTO GENERATED CODE BEGIN ===========
  // =========== AUTO GENERATED CODE END ============
}

void setup() {
  // App as the generated code would construct it, and a logger before anything logs.
  new (&esphome::App) esphome::Application;
  static esphome::logger::Logger test_logger(0);
  test_logger.set_log_level(ESPHOME_LOG_LEVEL);
  test_logger.pre_setup();

  int run = 0, failed_cases = 0;
  for (const auto &c : mini_test::registry()) {
    int before = mini_test::failures();
    c.fn();  // no exceptions in ESPHome's build: a failed REQUIRE ends the run (mini_test.h)
    run++;
    bool ok = mini_test::failures() == before;
    if (!ok)
      failed_cases++;
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", c.name);
  }
  std::printf("\n%d test cases, %d failed, %d failed checks\n", run, failed_cases, mini_test::failures());
  std::fflush(stdout);
  std::exit(failed_cases == 0 && run > 0 ? 0 : 1);
}

void loop() {}
