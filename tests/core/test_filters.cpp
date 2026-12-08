// The two sample filters: the NTP median filter (SPEC 2.5) and the reference-clock filter (SPEC 4).
#include <cmath>
#include <vector>

#include "../../components/ntp/sample_filter.h"
#include "mini_test.h"

using namespace esphome::ntp::core;

namespace {
constexpr int64_t S = 1000000;

Sample sample(int64_t raw, double y, double disp = 3.0) {
  Sample s;
  s.raw = raw;
  s.y_us = y;
  s.delay_us = 1000.0;
  s.dispersion_us = disp;
  s.root_delay_us = 200.0;
  s.root_dispersion_us = 100.0;
  s.stratum = 2;
  s.reference_id = uint32_t(raw / S);
  return s;
}

std::vector<Sample> at_seconds(const std::vector<double> &ys) {
  std::vector<Sample> v;
  for (size_t i = 0; i < ys.size(); i++)
    v.push_back(sample(int64_t(i) * S, ys[i]));
  return v;
}
}  // namespace

TEST_CASE("filters: the median filter's output: median, MAD standard error, means, newest stratum") {
  // Odd count: the middle value. MAD of {0, 10, 20, 100, 500} around 20 is median{20, 10, 0, 80, 480} = 20.
  const std::vector<Sample> odd = at_seconds({20, 100, 0, 500, 10});
  const Sample m = median_sample(odd.data(), 5, 0.0);
  CHECK_NEAR(m.y_us, 20.0, 1e-12);
  CHECK(m.raw == 2 * S);  // the mean raw time
  const double se = 1.2533 * 1.4826 * 20.0 / std::sqrt(5.0);
  CHECK_NEAR(m.dispersion_us, se, 1e-9);          // over the mean dispersion (3)
  CHECK_NEAR(m.root_dispersion_us, 100.0, 1e-9);  // the mean, over se
  CHECK_NEAR(m.delay_us, 1000.0, 1e-9);
  CHECK(m.reference_id == 4);  // the newest sample's
  // Even count: the mean of the two middle values; a small spread leaves the mean dispersion.
  const std::vector<Sample> even = at_seconds({1, 2, 3, 4});
  const Sample e = median_sample(even.data(), 4, 0.0);
  CHECK_NEAR(e.y_us, 2.5, 1e-12);
  CHECK_NEAR(e.dispersion_us, 3.0, 1e-12);
  CHECK(e.raw == 1500000);  // the mean raw time
}

TEST_CASE("filters: detrended at the model's frequency: drift doesn't widen the spread") {
  // y drifting at 20 ppm (20 µs per second) on top of 7 µs: detrended, the spread is gone.
  std::vector<Sample> v;
  for (int i = 0; i < 9; i++)
    v.push_back(sample(int64_t(i) * S, 7.0 + 20.0 * i));
  const Sample m = median_sample(v.data(), 9, 20e-6);
  CHECK(m.raw == 4 * S);
  CHECK_NEAR(m.y_us, 7.0 + 80.0, 1e-9);  // the median plus f times the output time's distance from the first
  CHECK_NEAR(m.dispersion_us, 3.0, 1e-9);
  const Sample t = trimmed_mean_sample(v.data(), 9, 20e-6, 1.0);
  CHECK_NEAR(t.y_us, 87.0, 1e-9);
  CHECK_NEAR(t.dispersion_us, 3.0, 1e-9);
}

TEST_CASE("filters: out-of-order samples are rejected; capacity keeps the newest") {
  NtpFilter f;
  f.set_capacity(3);
  CHECK(f.add(sample(1 * S, 0)));
  CHECK(!f.add(sample(1 * S, 0)));  // not later
  CHECK(!f.add(sample(0, 0)));
  CHECK(f.add(sample(2 * S, 0)) && f.add(sample(3 * S, 0)) && f.add(sample(4 * S, 0)));
  CHECK(f.size() == 3 && f.samples()[0].raw == 2 * S);
  f.shift(-1e6);
  CHECK_NEAR(f.samples()[2].y_us, -1e6, 0.0);
  CHECK(SampleFilter::MAX_SAMPLES == 64 && MAX_NTP_FILTER == 16);
}

TEST_CASE("filters: the reference-clock filter's 20 % trimmed mean and its winsorised standard error") {
  // 10 samples: floor(0.2 * 10) = 2 dropped from each end, here the two wild ones.
  const std::vector<double> ys{0, 1, -1, 2, -2, 0, 1, -1, 200, -200};
  const std::vector<Sample> v = at_seconds(ys);
  const Sample t = trimmed_mean_sample(v.data(), 10, 0.0, 1.0);
  // Sorted: -200 -2 -1 -1 0 0 1 1 2 200; kept -1 -1 0 0 1 1: mean 0.
  CHECK_NEAR(t.y_us, 0.0, 1e-12);
  // Winsorised: -1 -1 -1 -1 0 0 1 1 1 1 (mean 0, sum of squares 8): sd sqrt(8 / 9); se sd / (0.6 sqrt(10)).
  const double se = std::sqrt(8.0 / 9.0) / (0.6 * std::sqrt(10.0));
  CHECK_NEAR(t.dispersion_us, se > 3.0 ? se : 3.0, 1e-12);
  CHECK(t.raw == 4500000);  // the mean raw time
  CHECK(t.delay_us == 0.0 && t.root_delay_us == 0.0);
  CHECK_NEAR(t.root_dispersion_us, t.dispersion_us, 0.0);
  // Larger spread: the standard error wins over the mean dispersion.
  const std::vector<Sample> w = at_seconds({0, 40, -40, 80, -80, 0, 40, -40, 80, -80});
  const Sample tw = trimmed_mean_sample(w.data(), 10, 0.0, 1.0);
  CHECK(tw.dispersion_us > 3.0);
  // One sample: its value, rho as the standard error.
  const std::vector<Sample> one = at_seconds({5});
  const Sample t1 = trimmed_mean_sample(one.data(), 1, 0.0, 4.0);
  CHECK_NEAR(t1.y_us, 5.0, 0.0);
  CHECK_NEAR(t1.dispersion_us, 4.0, 0.0);
}
