// The spike test (SPEC 2.4): extra delay large against how well the source's offsets are known.
#include <cmath>

#include "../../components/ntp/estimator.h"
#include "mini_test.h"
#include "test_util.h"

using namespace esphome::ntp::core;

namespace {
constexpr int64_t S = 1000000;

Sample sample(int64_t raw, double y, double delay) {
  Sample s;
  s.raw = raw;
  s.y_us = y;
  s.delay_us = delay;
  s.dispersion_us = 2.0;
  s.stratum = 2;
  return s;
}

// n samples 16 s apart on y = 0 with 1 µs of noise and a 1000 µs delay.
Estimator steady(int n) {
  Estimator e;
  e.configure(0, 6);
  test_util::TestRng rng(7);
  for (int i = 0; i < n; i++)
    e.add(sample(int64_t(i) * 16 * S, rng.normal(), 1000.0 + std::fabs(rng.normal())), 1000.0, 2.0, 0.0, 1.0);
  return e;
}
}  // namespace

TEST_CASE("spike: no test before the fit holds 6 samples") {
  const Estimator e = steady(5);
  CHECK(!e.is_spike(sample(5 * 16 * S, 0.0, 50000.0), 1.0));
}

TEST_CASE("spike: half the extra delay against 10 sd plus the age at skew + omega") {
  const Estimator e = steady(10);
  const auto &r = e.regression();
  const int64_t raw = r.newest_raw() + 16 * S;
  const double allow = 10.0 * r.sd_us() + 16.0 * (r.skew_ppm() + 1.0);
  const double base = r.min_delay_us();
  // Just inside and just outside the allowance, with the offset the line predicts.
  CHECK(!e.is_spike(sample(raw, r.predict(raw), base + 2.0 * allow * 0.95), 1.0));
  CHECK(e.is_spike(sample(raw, r.predict(raw), base + 2.0 * allow * 1.05), 1.0));
  // At the time of the newest sample the age term is 0 and the allowance is the 10 sd alone.
  const int64_t newest = r.newest_raw();
  CHECK(!e.is_spike(sample(newest, r.predict(newest), base + 2.0 * 10.0 * r.sd_us() * 0.95), 1.0));
  CHECK(e.is_spike(sample(newest, r.predict(newest), base + 2.0 * 10.0 * r.sd_us() * 1.05), 1.0));
  // The same delay, much later: the age term has grown the allowance.
  const int64_t later = r.newest_raw() + 4000 * S;
  CHECK(!e.is_spike(sample(later, r.predict(later), base + 2.0 * allow * 1.05), 1.0));
}

TEST_CASE("spike: a sample whose offset moved by more than its extra delay explains passes (the path changed)") {
  const Estimator e = steady(10);
  const auto &r = e.regression();
  const int64_t raw = r.newest_raw() + 16 * S;
  const double allow = 10.0 * r.sd_us() + 16.0 * (r.skew_ppm() + 1.0);
  const double excess = 2.0 * allow;  // over the allowance
  const double delay = r.min_delay_us() + 2.0 * excess;
  CHECK(e.is_spike(sample(raw, r.predict(raw) + excess + 0.5 * allow, delay), 1.0));
  CHECK(!e.is_spike(sample(raw, r.predict(raw) + excess + 1.5 * allow, delay), 1.0));
  CHECK(!e.is_spike(sample(raw, r.predict(raw) - excess - 1.5 * allow, delay), 1.0));
}
