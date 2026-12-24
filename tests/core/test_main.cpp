#include <cstring>

#include "mini_test.h"

// Usage: core_tests [substring]   runs the cases whose name contains the substring (all by default).
int main(int argc, char **argv) {
  const char *filter = argc > 1 ? argv[1] : nullptr;
  int run = 0, failed_cases = 0;
  for (const auto &c : mini_test::registry()) {
    if (filter != nullptr && std::strstr(c.name, filter) == nullptr)
      continue;
    int before = mini_test::failures();
    try {
      c.fn();
    } catch (const mini_test::Abort &) {
    }
    run++;
    bool ok = mini_test::failures() == before;
    if (!ok)
      failed_cases++;
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", c.name);
  }
  std::printf("\n%d test cases, %d failed, %d failed checks\n", run, failed_cases, mini_test::failures());
  // With a filter a program may select nothing: run.py fails when no program selects a case.
  return failed_cases == 0 && (run > 0 || filter != nullptr) ? 0 : 1;
}
