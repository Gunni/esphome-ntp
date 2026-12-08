// A tiny test harness (no dependencies): TEST_CASE registers a function, CHECK* record failures and carry on,
// REQUIRE* stop the test case. main() is in test_main.cpp.
#pragma once

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace mini_test {

struct Case {
  const char *name;
  void (*fn)();
};

inline std::vector<Case> &registry() {
  static std::vector<Case> cases;
  return cases;
}

struct Registrar {
  Registrar(const char *name, void (*fn)()) { registry().push_back({name, fn}); }
};

struct Abort {};

inline int &failures() {
  static int n = 0;
  return n;
}

inline void fail(const char *file, int line, const char *expr) {
  std::printf("  FAIL %s:%d: %s\n", file, line, expr);
  failures()++;
}

}  // namespace mini_test

#define MT_CONCAT2(a, b) a##b
#define MT_CONCAT(a, b) MT_CONCAT2(a, b)

#define TEST_CASE(name) \
  static void MT_CONCAT(mt_case_, __LINE__)(); \
  static mini_test::Registrar MT_CONCAT(mt_reg_, __LINE__)(name, &MT_CONCAT(mt_case_, __LINE__)); \
  static void MT_CONCAT(mt_case_, __LINE__)()

#define CHECK(expr) \
  do { \
    if (!(expr)) \
      mini_test::fail(__FILE__, __LINE__, #expr); \
  } while (0)

#if defined(__cpp_exceptions)
#define MT_ABORT() throw mini_test::Abort()
#else  // without exceptions (ESPHome's host build, tests/glue): a failed REQUIRE ends the whole run
#define MT_ABORT() (std::printf("  REQUIRE failed: stopping\n"), std::exit(1))
#endif

#define REQUIRE(expr) \
  do { \
    if (!(expr)) { \
      mini_test::fail(__FILE__, __LINE__, #expr); \
      MT_ABORT(); \
    } \
  } while (0)

#define CHECK_NEAR(a, b, tol) \
  do { \
    double mt_a = double(a), mt_b = double(b); \
    if (!(std::fabs(mt_a - mt_b) <= double(tol))) { \
      std::printf("  FAIL %s:%d: %s ~ %s (%.9g vs %.9g, tol %.3g)\n", __FILE__, __LINE__, #a, #b, mt_a, mt_b, \
                  double(tol)); \
      mini_test::failures()++; \
    } \
  } while (0)
