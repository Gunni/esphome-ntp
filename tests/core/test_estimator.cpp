// The per-source estimator (SPEC 3, 8): the statistics it is built on, checked against values computed here in
// other ways (enumeration, numerical integration); the weights, the fit, the trimming and the bounds.
#include <cmath>
#include <vector>

#include "../../components/ntp/estimator.h"
#include "../../components/ntp/regression.h"
#include "../../components/ntp/statistics.h"
#include "mini_test.h"
#include "test_util.h"

using namespace esphome::ntp::core;

namespace {
constexpr int64_t S = 1000000;

// P(R <= r) by enumerating every arrangement of n1 positives among n slots.
double runs_tail_by_enumeration(int n1, int n2, int r) {
  const int n = n1 + n2;
  long total = 0, hits = 0;
  for (uint32_t m = 0; m < (1u << n); m++) {
    if (__builtin_popcount(m) != n1)
      continue;
    total++;
    int runs = 1;
    for (int i = 1; i < n; i++)
      runs += ((m >> i) & 1u) != ((m >> (i - 1)) & 1u) ? 1 : 0;
    hits += runs <= r ? 1 : 0;
  }
  return double(hits) / double(total);
}

// P(|T| <= t) by Simpson's rule over Student's t density.
double t_central_by_integration(double t, int nu) {
  const double v = double(nu);
  const double c = std::exp(std::lgamma((v + 1.0) / 2.0) - std::lgamma(v / 2.0)) / std::sqrt(v * 3.14159265358979);
  auto pdf = [&](double x) { return c * std::pow(1.0 + x * x / v, -(v + 1.0) / 2.0); };
  const int steps = 200000;
  const double h = t / steps;
  double sum = pdf(0.0) + pdf(t);
  for (int i = 1; i < steps; i++)
    sum += (i % 2 == 1 ? 4.0 : 2.0) * pdf(h * i);
  return 2.0 * sum * h / 3.0;
}

// A fit window from (x seconds, y µs) points with equal distances.
BasicRegression<64> line_of(const std::vector<double> &xs, const std::vector<double> &ys, double distance = 10.0) {
  BasicRegression<64> r;
  for (size_t i = 0; i < xs.size(); i++)
    r.add(int64_t(xs[i] * 1e6), ys[i], distance);
  return r;
}
}  // namespace

TEST_CASE("estimator: the runs test's exact distribution matches enumeration (SPEC 8.1)") {
  for (int n1 = 1; n1 <= 7; n1++) {
    for (int n2 = 1; n2 <= 7; n2++) {
      for (int r = 2; r <= n1 + n2; r++)
        CHECK_NEAR(runs_lower_tail(n1, n2, r), runs_tail_by_enumeration(n1, n2, r), 1e-12);
    }
  }
  // Too few runs at the 5 % level, one-sided, for 6 + 6: P(R <= 3) = (2 + 10) / C(12, 6) = 0.013 rejects,
  // P(R <= 4) = 62 / 924 = 0.067 doesn't.
  CHECK(runs_too_few(6, 6, 2) && runs_too_few(6, 6, 3));
  CHECK_NEAR(runs_lower_tail(6, 6, 4), 62.0 / 924.0, 1e-12);
  CHECK(!runs_too_few(6, 6, 4));
  // One sign only (degenerate data): never rejects.
  CHECK(!runs_too_few(0, 10, 1));
  CHECK(!runs_too_few(10, 0, 1));
  // N up to 128 stays finite (log space): a proper, increasing distribution.
  double prev = 0.0;
  for (int r = 2; r <= 128; r++) {
    const double p = runs_lower_tail(64, 64, r);
    CHECK(std::isfinite(p) && p >= prev - 1e-12 && p <= 1.0 + 1e-12);
    prev = p;
  }
  CHECK_NEAR(runs_lower_tail(64, 64, 128), 1.0, 1e-9);
  CHECK(runs_too_few(64, 64, 40) && !runs_too_few(64, 64, 65));
}

TEST_CASE("estimator: the t quantile solves A(t) = 0.999, and follows the curve to the normal (SPEC 8.2)") {
  // Closed forms: nu = 1, tan(pi * 0.4995); nu = 2, A = t / sqrt(t^2 + 2).
  CHECK_NEAR(student_t_9995(1) / std::tan(3.14159265358979 * 0.4995), 1.0, 1e-6);
  const double a = 0.999;
  CHECK_NEAR(student_t_9995(2) / std::sqrt(2.0 * a * a / (1.0 - a * a)), 1.0, 1e-6);
  // Against the density integrated numerically, and the series of A&S 26.7 evaluated at the quantile.
  for (int nu : {3, 4, 5, 10, 30, 62}) {
    const double t = student_t_9995(nu);
    CHECK_NEAR(t_central_by_integration(t, nu), 0.999, 2e-6);
    CHECK_NEAR(student_t_central(t, nu), 0.999, 1e-9);
  }
  // Decreasing towards the normal quantile 3.2905 (no jump to a fixed 3.5 above 40: SPEC 11.2).
  double prev = INFINITY;
  for (int nu = 1; nu <= T_QUANTILE_MAX_NU; nu++) {
    const double t = student_t_9995(nu);
    CHECK(t < prev && t > 3.2905);
    prev = t;
  }
  CHECK(student_t_9995(41) > 3.5 && student_t_9995(62) < 3.5);
  CHECK(student_t_9995(T_QUANTILE_MAX_NU) - 3.2905 < 0.1);
  CHECK_NEAR(student_t_9995(1), 636.6, 0.1);
}

TEST_CASE("estimator: equal distances give ordinary least squares, with its standard errors (SPEC 3.3)") {
  const std::vector<double> xs{0, 16, 32, 48, 64, 80, 96, 112};
  std::vector<double> ys;
  test_util::TestRng rng(3);
  for (double x : xs)
    ys.push_back(50.0 + 2.5 * x + 3.0 * rng.normal());
  BasicRegression<64> r = line_of(xs, ys);
  r.fit(0.0, 1.0, 64);
  // OLS by hand, x from the newest sample.
  const double n = double(xs.size());
  double xm = 0, ym = 0;
  for (size_t i = 0; i < xs.size(); i++) {
    xm += (xs[i] - xs.back()) / n;
    ym += ys[i] / n;
  }
  double sxx = 0, sxy = 0;
  for (size_t i = 0; i < xs.size(); i++) {
    sxx += (xs[i] - xs.back() - xm) * (xs[i] - xs.back() - xm);
    sxy += (xs[i] - xs.back() - xm) * (ys[i] - ym);
  }
  const double b = sxy / sxx, a = ym - b * xm;
  double ss = 0;
  for (size_t i = 0; i < xs.size(); i++) {
    const double res = ys[i] - (a + b * (xs[i] - xs.back()));
    ss += res * res;
  }
  const double var = ss / (n - 2);
  CHECK(r.fitted() && r.slope_valid());
  CHECK_NEAR(r.slope_ppm(), b, 1e-9);
  CHECK_NEAR(r.predict(int64_t(xs.back() * 1e6)), a, 1e-9);
  CHECK_NEAR(r.sd_us(), std::sqrt(var), 1e-9);
  CHECK_NEAR(r.freq_sd_ppm(), std::sqrt(var / sxx), 1e-9);
  CHECK_NEAR(r.offset_sd_us(), std::sqrt(var / n + xm * xm * var / sxx), 1e-9);
  CHECK_NEAR(r.skew_ppm(), r.freq_sd_ppm() * student_t_9995(6), 1e-9);
}

TEST_CASE("estimator: without a valid slope the prior is the slope and the bounds are wide (SPEC 3.3, 3.5)") {
  // Three points within half a second: Sxx / sum(w) < 0.25 s^2.
  BasicRegression<64> r = line_of({0.0, 0.2, 0.4}, {10.0, 11.0, 12.0});
  r.fit(7.0, 1.0, 64);
  CHECK(r.fitted() && !r.slope_valid());
  CHECK_NEAR(r.slope_ppm(), 7.0, 0.0);
  CHECK_NEAR(r.freq_sd_ppm(), 2000.0, 0.0);
  CHECK_NEAR(r.skew_ppm(), 2000.0, 0.0);
  CHECK_NEAR(r.offset_sd_us(), 4e6, 0.0);
  // Two points: residual variance rho^2.
  BasicRegression<64> two = line_of({0.0, 10.0}, {5.0, 5.0});
  two.fit(0.0, 2.0, 64);
  CHECK_NEAR(two.sd_us(), 2.0, 1e-12);
  // Collinear points never give a zero residual sd: at least rho.
  BasicRegression<64> flat = line_of({0, 16, 32, 48}, {1.0, 1.0, 1.0, 1.0});
  flat.fit(0.0, 0.5, 64);
  CHECK_NEAR(flat.sd_us(), 0.5, 1e-12);
}

TEST_CASE("estimator: the weights favour samples near the window's best distance (SPEC 3.2)") {
  // Eight samples on y = 0 at the best distance, one 400 µs off with 400 µs of extra distance (queueing).
  std::vector<double> xs, ys;
  BasicRegression<64> r;
  for (int i = 0; i < 9; i++) {
    const bool congested = i == 4;
    r.add(int64_t(i) * 16 * S, congested ? 400.0 : 0.0, congested ? 410.0 : 10.0);
  }
  r.fit(0.0, 1.0, 64);
  // s = max(rho, median excess) = rho = 1: the congested sample weighs 1 / (1 + 400^2) of the others.
  CHECK(std::fabs(r.predict(8 * 16 * S)) < 0.1);
  // With a common distance it would pull the line by 400 / 9 µs.
  BasicRegression<64> same;
  for (int i = 0; i < 9; i++)
    same.add(int64_t(i) * 16 * S, i == 4 ? 400.0 : 0.0, 10.0);
  same.fit(0.0, 1.0, 64);
  CHECK(std::fabs(same.predict(8 * 16 * S)) > 30.0);
  // Scale-free: when every sample has a different excess, the floor is the median excess, so a uniformly jittery
  // path is weighted like a quiet one (weights depend on x / s only).
  BasicRegression<64> quiet, noisy;
  for (int i = 0; i < 9; i++) {
    quiet.add(int64_t(i) * 16 * S, double(i % 3), 10.0 + double(i % 3));
    noisy.add(int64_t(i) * 16 * S, 100.0 * double(i % 3), 10.0 + 100.0 * double(i % 3));
  }
  quiet.fit(0.0, 1e-3, 64);
  noisy.fit(0.0, 1e-3, 64);
  CHECK_NEAR(noisy.slope_ppm(), 100.0 * quiet.slope_ppm(), 1e-6);
}

namespace {
// n samples 16 s apart on y = k * (delay - 200) + noise: delays of 200 µs and up (exponential, mean excess spread_us),
// the offsets leaning with them.
BasicRegression<64> leaning(int n, double k, double noise_us, uint64_t seed, double spread_us = 150.0) {
  BasicRegression<64> r;
  test_util::TestRng rng(seed);
  for (int i = 0; i < n; i++) {
    const double delay = 200.0 - spread_us * std::log((double(rng.next_u32()) + 1.0) / 4294967297.0);
    r.add(int64_t(i) * 16 * S, k * (delay - 200.0) + noise_us * rng.normal(), delay / 2.0 + 5.0, delay);
  }
  r.fit(0.0, 1.0, 64);
  return r;
}
}  // namespace

TEST_CASE("estimator: the lean of the offsets with their delay is estimated and taken out (SPEC 3.3a)") {
  for (const double k : {-0.4, -0.1, 0.25, 0.45}) {
    const BasicRegression<64> r = leaning(48, k, 5.0, 11);
    CHECK_NEAR(r.asymmetry(), k, 0.05);
    // The line is the offset at the smallest delay in the window, which is the true offset of 0 plus the lean.
    CHECK(std::fabs(r.predict(47 * 16 * S) - k * (r.min_delay_us() - 200.0)) < 3.0);
    CHECK_NEAR(r.adjusted_y(100.0, r.min_delay_us()), 100.0, 1e-12);
    CHECK_NEAR(r.adjusted_y(100.0, r.min_delay_us() + 400.0), 100.0 - 400.0 * r.asymmetry(), 1e-9);
  }
}

TEST_CASE("estimator: offsets that do not lean with their delay are left as they are (SPEC 3.3a)") {
  for (uint64_t seed = 1; seed <= 20; seed++)
    CHECK(leaning(48, 0.0, 5.0, seed).asymmetry() == 0.0);
}

TEST_CASE("estimator: the asymmetry is held to -0.5 .. 0.5 (SPEC 3.3a)") {
  CHECK(leaning(48, 0.9, 5.0, 11).asymmetry() == 0.5);
  CHECK(leaning(48, -0.9, 5.0, 11).asymmetry() == -0.5);
}

TEST_CASE("estimator: clearing the regression drops the asymmetry (SPEC 3.3a)") {
  BasicRegression<64> r = leaning(48, 0.4, 5.0, 11);
  CHECK(r.asymmetry() != 0.0);
  r.clear();
  CHECK(r.asymmetry() == 0.0);
  CHECK_NEAR(r.adjusted_y(100.0, 900.0), 100.0, 1e-12);
}

TEST_CASE("estimator: the asymmetry needs 4 samples, 3 are not enough (SPEC 3.3a)") {
  // Delays 30 ms apart, so that one degree of freedom is enough for a significant lean. With 3 samples nothing is left
  // to judge the lean by, and what a fit would make of it depends on the rounding, so 20 sets of delays are tried.
  for (uint64_t seed = 1; seed <= 20; seed++)
    CHECK(leaning(3, 0.4, 0.0, seed, 30000.0).asymmetry() == 0.0);
  CHECK_NEAR(leaning(4, 0.4, 0.0, 11, 30000.0).asymmetry(), 0.4, 0.05);
}

TEST_CASE("estimator: a window that wandered is trimmed from the oldest end by the runs test (SPEC 3.4)") {
  // 40 samples 16 s apart: the older 20 on a line 1 ppm steeper (the oscillator wandered), the newer 20 on y = 0.
  BasicRegression<64> r;
  test_util::TestRng rng(5);
  for (int i = 0; i < 40; i++) {
    const double t = double(i) * 16.0;
    const double y = i < 20 ? (t - 19 * 16.0) * -1.0 : 0.0;
    r.add(int64_t(t * 1e6), y + 0.5 * rng.normal(), 10.0);
  }
  r.fit(0.0, 0.1, 6);
  CHECK(r.size() <= 26);
  CHECK(r.runs_drops() >= 14);
  CHECK(std::fabs(r.slope_ppm()) < 0.05);
  // Never below W_floor.
  BasicRegression<64> f;
  for (int i = 0; i < 40; i++) {
    const double t = double(i) * 16.0;
    f.add(int64_t(t * 1e6), i < 20 ? (t - 19 * 16.0) * -1.0 : 0.0, 10.0);
  }
  f.fit(0.0, 0.1, 30);
  CHECK(f.size() >= 30);
  // No trimming when min_samples covers the whole window (gps_pps).
  BasicRegression<16> g;
  for (int i = 0; i < 16; i++)
    g.add(int64_t(i) * S, i < 8 ? double(i) * 50.0 : 0.0, 1.0);
  g.fit(0.0, 1.0, 16);
  CHECK(g.size() == 16 && g.runs_drops() == 0);
  // Random residuals around one line: rarely trimmed (a 5 % test).
  int trimmed = 0;
  for (uint64_t seed = 1; seed <= 40; seed++) {
    test_util::TestRng n(seed);
    BasicRegression<64> h;
    for (int i = 0; i < 40; i++)
      h.add(int64_t(i) * 16 * S, 3.0 * n.normal(), 10.0);
    h.fit(0.0, 1.0, 6);
    trimmed += h.runs_drops() > 0 ? 1 : 0;
  }
  CHECK(trimmed <= 8);
}

TEST_CASE("estimator: capacity, look-back, expiry and the best sample (SPEC 3.1, 3.6)") {
  BasicRegression<64> r;
  r.set_capacity(8);
  for (int i = 0; i < 12; i++)
    r.add(int64_t(i) * S, 0.0, 10.0, /*delay=*/i == 1 ? 50.0 : 100.0);
  CHECK(r.size() == 8);
  CHECK(r.oldest_raw() == 4 * S && r.newest_raw() == 11 * S);
  // The smallest delay is still known from the look-back store.
  CHECK_NEAR(r.min_delay_us(), 50.0, 0.0);
  r.expire(9 * S);
  CHECK(r.size() == 3 && r.oldest_raw() == 9 * S);
  r.expire(20 * S);  // the newest stays
  CHECK(r.size() == 1);

  // The best sample: the smallest root distance grown at the skew to the newest.
  BasicRegression<64> b;
  for (int i = 0; i < 6; i++) {
    const double root_disp = i == 2 ? 5.0 : 50.0;
    b.add(int64_t(i) * 16 * S, 0.1 * double(i % 2), 10.0, 100.0, 1000.0, root_disp);
  }
  b.fit(0.0, 1.0, 64);
  CHECK(b.best().raw == 2 * 16 * S);
  CHECK_NEAR(b.best().root_distance_us, 500.0 + 5.0, 1e-9);
  // A leap second moves every value.
  const double before = b.predict(5 * 16 * S);
  b.shift(-1e6);
  CHECK_NEAR(b.predict(5 * 16 * S), before - 1e6, 1e-6);
}

TEST_CASE("estimator: a leap second moves the look-back samples of the runs test too (SPEC 3.1, 6.6)") {
  BasicRegression<64> a, b;
  test_util::TestRng rng(2);
  a.set_capacity(32);
  b.set_capacity(32);
  for (int k = 0; k < 100; k++) {
    const double shifted = k >= 50 ? -1e6 : 0.0, y = 5.0 * rng.normal();
    if (k == 50) {
      CHECK(a.runs_drops() == 0);
      b.shift(-1e6);
    }
    a.add(int64_t(k) * 16 * S, y, 100.0);
    a.fit(0.0, 1.0, 6);
    b.add(int64_t(k) * 16 * S, y + shifted, 100.0);
    b.fit(0.0, 1.0, 6);
    CHECK(a.runs_drops() == b.runs_drops() && a.size() == b.size());
  }
  CHECK(a.runs_drops() > 0);  // the runs test did cut the window after the leap second
}

TEST_CASE("estimator: a source's estimate and its selectability (SPEC 3.6, 3.7)") {
  SourceContext ctx;
  ClockModel cm;
  cm.init(0, UtcUs{1795780800LL * S}, 0.0);
  cm.step(0, 0.0);
  const ModelSnapshot m = cm.snapshot();
  const int64_t epoch = 1795780800LL * S;  // y = 0 means no offset against this model
  auto sample = [](int64_t raw, double y, double delay = 1000.0) {
    Sample s;
    s.raw = raw;
    s.y_us = y;
    s.delay_us = delay;
    s.dispersion_us = 5.0;
    s.root_delay_us = 200.0;
    s.root_dispersion_us = 100.0;
    s.stratum = 2;
    return s;
  };
  Estimator e;
  e.configure(0, 6);
  e.add(sample(0, 300.0), 1200.0, 105.0, 0.0, 1.0);
  e.add(sample(16 * S, 300.0), 1200.0, 105.0, 0.0, 1.0);
  CHECK(!e.has_stats());
  CHECK(e.estimate(16 * S, m, epoch, ctx).status == SourceStatus::SOURCE_STATUS_BAD_STATS);
  e.add(sample(32 * S, 300.0), 1200.0, 105.0, 0.0, 1.0);
  SourceEstimate est = e.estimate(32 * S, m, epoch, ctx);
  CHECK(est.usable && est.status == SourceStatus::SOURCE_STATUS_OK);
  CHECK_NEAR(est.offset_us, 300.0, 1e-6);
  CHECK_NEAR(est.centre_us, 300.0, 1e-6);
  // Distance: the best sample's root distance (1200 / 2 + 105) grown at the skew over its age.
  CHECK_NEAR(est.distance_us, 705.0 + est.skew_ppm * double(32 * S - e.regression().best().raw) * 1e-6, 1e-6);
  CHECK(est.stratum == 2 && est.delay_us == 1000.0);
  // Silent for longer than the window spans: the distance grows by omega on top.
  const SourceEstimate later = e.estimate(32 * S + 100 * S, m, epoch, ctx);
  // 100 s more of age at the skew, and 100 s of silence minus the 32 s the window spans at omega.
  const double grown = est.skew_ppm * 100.0 + ctx.max_clock_error_ppm * (100.0 - 32.0);
  CHECK_NEAR(later.distance_us - est.distance_us, grown, 1e-3);
  // A predicted y before the next sample: the line.
  CHECK_NEAR(e.predict_y(48 * S, m, epoch), 300.0, 1e-6);

  // Too far, too jittery.
  SourceContext tight = ctx;
  tight.max_distance_us = 500.0;
  CHECK(e.estimate(32 * S, m, epoch, tight).status == SourceStatus::SOURCE_STATUS_BAD_DISTANCE);
  Estimator j;
  j.configure(0, 6);
  for (int i = 0; i < 4; i++)
    j.add(sample(int64_t(i) * 16 * S, i % 2 == 0 ? 0.0 : 3000.0), 1200.0, 105.0, 0.0, 1.0);
  SourceContext calm = ctx;
  calm.max_jitter_us = 100.0;
  CHECK(j.estimate(48 * S, m, epoch, calm).status == SourceStatus::SOURCE_STATUS_JITTERY);

  // W_cap 2: selectable with 2 samples, its jitter taken as J_max.
  Estimator two;
  two.configure(2, 6);
  two.add(sample(0, 10.0), 1200.0, 105.0, 0.0, 1.0);
  CHECK(!two.has_stats());
  two.add(sample(16 * S, 10.0), 1200.0, 105.0, 0.0, 1.0);
  const SourceEstimate e2 = two.estimate(16 * S, m, epoch, ctx);
  CHECK(e2.usable && e2.jitter_us == ctx.max_jitter_us);
  // Before any sample: the model itself is the prediction.
  Estimator none;
  CHECK_NEAR(none.predict_y(5 * S, m, epoch), 0.0, 1e-6);
}

TEST_CASE("estimator: provisional samples leave the fit, look-back included, once 3 settled ones are in") {
  BasicRegression<64> r;
  r.set_capacity(4);
  for (int i = 0; i < 6; i++)
    r.add(int64_t(i) * 16 * S, 100.0, 10.0, 0.0, 0.0, 0.0, /*provisional=*/true);
  CHECK(r.size() == 4 && r.provisional_count() == 6);  // two of them in the look-back store
  r.add(6 * 16 * S, 0.0, 10.0);
  r.add(7 * 16 * S, 0.0, 10.0);
  CHECK(r.settled_count() == 2);
  r.remove_provisional();
  CHECK(r.size() == 2 && r.provisional_count() == 0 && !r.fitted());
  r.fit(0.0, 1.0, 64);
  CHECK(std::fabs(r.predict(7 * 16 * S)) < 1e-9);

  // Through the estimator: removed as the third settled sample comes in.
  Estimator e;
  e.configure(0, 6);
  Sample s;
  s.dispersion_us = 5.0;
  s.stratum = 1;
  for (int i = 0; i < 5; i++) {
    s.raw = int64_t(i) * 16 * S;
    s.y_us = i < 3 ? 30.0 : 0.0;
    e.add(s, 0.0, 5.0, 0.0, 1.0, i < 3);
  }
  CHECK(e.size() == 5);
  s.raw = 5 * 16 * S;
  e.add(s, 0.0, 5.0, 0.0, 1.0);
  CHECK(e.size() == 3);
  CHECK(std::fabs(e.regression().predict(5 * 16 * S)) < 1e-6);
}

TEST_CASE("sample: the error bound is half of both delays plus both dispersions") {
  Sample s;
  s.root_delay_us = 2000.0;
  s.root_dispersion_us = 300.0;
  s.delay_us = 500.0;
  s.dispersion_us = 7.0;
  CHECK(sample_error_bound_us(s) == 1000.0 + 300.0 + 250.0 + 7.0);
}

TEST_CASE("estimator: the statistics hand out the offset of a sample without its lean (SPEC 3.3a)") {
  Estimator e;
  e.configure(0, 6);
  test_util::TestRng rng(11);
  for (int i = 0; i < 48; i++) {
    Sample s;
    s.raw = int64_t(i) * 16 * S;
    s.delay_us = 200.0 - 150.0 * std::log((double(rng.next_u32()) + 1.0) / 4294967297.0);
    s.y_us = 0.3 * (s.delay_us - 200.0) + 5.0 * rng.normal();
    s.dispersion_us = 2.0;
    e.add(s, 1000.0, 2.0, 0.0, 1.0);
  }
  CHECK_NEAR(e.regression().asymmetry(), 0.3, 0.05);
  Sample probe;
  probe.y_us = 100.0;
  probe.delay_us = e.regression().min_delay_us() + 400.0;
  CHECK_NEAR(e.adjusted_y(probe), 100.0 - 400.0 * e.regression().asymmetry(), 1e-9);
  probe.delay_us = e.regression().min_delay_us();
  CHECK_NEAR(e.adjusted_y(probe), 100.0, 1e-12);
}
