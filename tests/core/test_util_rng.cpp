// The seeded generator of the unit tests (test_util.h): distinct seeds give distinct streams, and the stream
// has no outlier at its start.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <set>

#include "mini_test.h"
#include "test_util.h"

using test_util::TestRng;

TEST_CASE("test rng: seeds 0 to 1000 give different first values") {
  std::set<uint32_t> first;
  for (uint64_t seed = 0; seed <= 1000; seed++)
    first.insert(TestRng(seed).next_u32());
  CHECK(first.size() == 1001);
}

TEST_CASE("test rng: no outlier among the first 8 normal values of 1000 seeds") {
  double worst = 0.0;
  for (uint64_t seed = 0; seed < 1000; seed++) {
    TestRng rng(seed);
    for (int i = 0; i < 8; i++)
      worst = std::max(worst, std::fabs(rng.normal()));
  }
  // 8000 standard normal values: P(|x| > 4.5) is 6.8e-6, so a larger value is expected with probability 5%.
  CHECK(worst < 4.5);
}

TEST_CASE("test rng: the first normal values of 1000 seeds have mean 0 and variance 1") {
  double sum = 0.0, sum2 = 0.0;
  const int n = 1000;
  for (uint64_t seed = 0; seed < uint64_t(n); seed++) {
    double x = TestRng(seed).normal();
    sum += x;
    sum2 += x * x;
  }
  double mean = sum / n;
  double var = sum2 / n - mean * mean;
  // The standard error of the mean is 0.032 and that of the variance 0.045 at n = 1000: the bounds are 4 sigma.
  CHECK(std::fabs(mean) < 0.13);
  CHECK(std::fabs(var - 1.0) < 0.18);
}

TEST_CASE("test rng: the stream of one seed has mean 0.5 and variance 1/12 as a uniform") {
  TestRng rng(1);
  double sum = 0.0, sum2 = 0.0;
  const int n = 100000;
  for (int i = 0; i < n; i++) {
    double u = double(rng.next_u32()) / 4294967296.0;
    sum += u;
    sum2 += u * u;
  }
  double mean = sum / n;
  double var = sum2 / n - mean * mean;
  CHECK(std::fabs(mean - 0.5) < 0.005);
  CHECK(std::fabs(var - 1.0 / 12.0) < 0.002);
}
