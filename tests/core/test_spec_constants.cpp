// Pins for the constants and limits that docs/dev/cleanroom/SPEC.md fixes, each against the value in the SPEC text.
// A failure names the SPEC section. It is a set of static_assert lines for constants that are public and constexpr,
// followed by test cases that check the configuration defaults, the clamps of the configuration and the behaviour that
// a limit sets, through the public interface only. Values the SPEC leaves configurable are not pinned, only the
// defaults it lists in section 10.
//
// Values of SPEC section 10 that are not pinned in this file:
//   pinned by behaviour in test_spike.cpp: spike ratio 10 (SPEC 2.4 and 10); the 6 samples are pinned here
//   pinned by behaviour in test_estimator.cpp ("provisional samples leave the fit ... once 3 settled ones are in"):
//     settled samples, 3 (SPEC 2.5 step 6)
//   pinned by behaviour in test_discipline.cpp ("RMS offset over slewed updates"): RMS warm-up 10 and gain 0.1
//     (SPEC 6.8)
//   pinned by behaviour in test_server_names.cpp: name back-off 32 s to 3600 s, replacement window 3600 s, refresh
//     14 days, 4 bad selections (SPEC 7.1, 7.2, 7.3 and 10)
//   not pinned: reference clock W_floor, 6 (SPEC 4 and 10): only a wandered window of a reference clock shows it
//   not pinned: Estimator W_floor clamp to 1..W_cap (SPEC 10): the value is read only as the bound of the trimming,
//     beside the fixed bound of 3 samples, so no value outside the range acts differently from the clamped one
//   pinned by behaviour in test_poll_level.cpp: the adjustment of the poll level by a new sample (SPEC 1.1, step
//     P / (4 N_t), 4 jitters, bias gain 1/4 and limit 1.5)
//   not pinned: M at least 1 (SPEC 10): a majority always has a survivor, so a value of 0 acts as 1
//   not pinned: R_slew at most 0.1, S_lim, X and X_ign limits, and the YAML defaults and ranges of the poll levels,
//     W_floor, W_cap and N_t (SPEC 10): the configuration schema in time.py applies them, not this code
//
// Checks that other test files also make, kept here beside the other values of SPEC 10:
//   test_poll.cpp: Poller::MISSED ("a request still unanswered ... raises the level by 1/4"); the RATE push
//     ("KoD RATE pushes the next poll back by 4 more intervals"); the burst
//   test_estimator.cpp: the asymmetry limit ("the asymmetry is held to -0.5 .. 0.5") and the 4 samples it needs;
//     the t quantile for nu = 1 (SPEC 8.2)
//   test_discipline.cpp: the slew duration (SPEC 6.4), whose floor of 1 s is checked here too
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "../../components/ntp/client_core.h"
#include "../../components/ntp/discipline.h"
#include "../../components/ntp/estimator.h"
#include "../../components/ntp/poller.h"
#include "../../components/ntp/refclock.h"
#include "../../components/ntp/regression.h"
#include "../../components/ntp/sample_filter.h"
#include "../../components/ntp/selection.h"
#include "../../components/ntp/server_names.h"
#include "../../components/ntp/source.h"
#include "../../components/ntp/statistics.h"
#include "mini_test.h"
#include "test_util.h"

using namespace esphome::ntp::core;
using test_util::make_reply;
using test_util::ReplyOptions;

namespace {

constexpr int64_t S = 1000000;

// A compile-time pin: the message names the SPEC section and the expression.
#define SPEC_STATIC(section, expected, actual) static_assert((actual) == (expected), "SPEC " section ": " #actual)

// A run-time pin of a number.
void spec_eq(const char *section, const char *what, double expected, double actual, int line, double tol = 0.0) {
  if (std::fabs(expected - actual) <= tol)
    return;
  char buf[256];
  std::snprintf(buf, sizeof(buf), "SPEC %s: %s is %.12g in the code, the SPEC says %.12g", section, what, actual,
                expected);
  mini_test::fail(__FILE__, line, buf);
}
#define SPEC(section, expected, actual) spec_eq(section, #actual, double(expected), double(actual), __LINE__)
#define SPEC_NEAR(section, expected, actual, tol) \
  spec_eq(section, #actual, double(expected), double(actual), __LINE__, double(tol))

void spec_true(const char *section, const char *what, bool ok, int line) {
  if (ok)
    return;
  char buf[256];
  std::snprintf(buf, sizeof(buf), "SPEC %s: %s does not hold", section, what);
  mini_test::fail(__FILE__, line, buf);
}
#define SPEC_TRUE(section, expr) spec_true(section, #expr, bool(expr), __LINE__)

// SPEC 1.1: the adjustments of the poll level.
SPEC_STATIC("1.1 (missed request)", 1.0 / 4.0, Poller::MISSED);
SPEC_STATIC("1.1 (reply that is no sample)", 1.0 / 8.0, Poller::NO_SAMPLE);
SPEC_STATIC("1.1 (spike or stamps held up)", 1.0 / 32.0, Poller::SPIKE);
// SPEC 1.2 and 10: P_lo is at least 4; 2.1 test 2: a reply is exactly 48 bytes.
SPEC_STATIC("1.2 and 10 (P_lo floor)", 4, NTP_MINPOLL);
SPEC_STATIC("2.1 test 2 (packet length)", 48u, NTP_PACKET_SIZE);
// SPEC 1.2, 4 and 10: the leap guard is 5 s either side.
SPEC_STATIC("1.2 and 10 (leap guard)", 5 * S, ClientCore::LEAP_GUARD_US);
#if NTP_HAS_SERVED
// SPEC 2.3: a reply built just before a publication still carries the older values for 1 s.
SPEC_STATIC("2.3 (served overlap)", 1 * S, SERVED_OVERLAP_US);
// SPEC 2.3 and 10: up to 12 local reference IDs for loop detection; at most 12 candidates in all.
SPEC_STATIC("2.3 and 10 (local reference IDs)", 12, SourceContext::MAX_LOCAL_REFIDS);
#endif  // NTP_HAS_SERVED
// SPEC 10: the NTP median filter is 0 to 16 polls; W_cap and the reference clock filter are at most 64.
SPEC_STATIC("10 (F limit)", 16, MAX_NTP_FILTER);
SPEC_STATIC("10 (reference clock filter limit)", 64, SampleFilter::MAX_SAMPLES);
SPEC_STATIC("3.1 and 10 (W_cap limit)", 64, Regression::MAX);
// SPEC 3.7 test 1: at least 3 samples in the fit.
SPEC_STATIC("3.7 test 1 (samples to be selectable)", 3, Source::MIN_SAMPLES);
// SPEC 10: the defaults of a server, N_t 8 and W_floor 6.
SPEC_STATIC("10 (N_t default)", 8, DEFAULT_POLL_TARGET);
SPEC_STATIC("10 (W_floor default)", 6, DEFAULT_MIN_SAMPLES);

// A selectable NTP source with its interval [centre - distance, centre + distance]; the other fields as the
// selection tests have them.
SelectInput source(double centre, double distance, uint8_t stratum = 2, bool ntp = true) {
  SelectInput s;
  s.active = true;
  s.ntp = ntp;
  s.est.usable = true;
  s.est.has_stats = true;
  s.est.status = SourceStatus::SOURCE_STATUS_OK;
  s.est.centre_us = centre;
  s.est.offset_us = centre;
  s.est.distance_us = distance;
  s.est.stratum = stratum;
  s.est.freq_valid = true;
  s.est.freq_ppm = 10.0;
  s.est.freq_sd_ppm = 0.1;
  s.est.skew_ppm = 0.3;
  s.est.offset_sd_us = 5.0;
  s.est.newest_raw = 1000 * S;
  s.reach = 0xFF;
  s.known_reach = 0xFF;
  s.reach_size = 8;
  return s;
}

struct Inputs {
  SelectInput in[MAX_SELECTION]{};
  SelectInput &operator[](int i) { return this->in[i]; }
};

// A selection started by a new sample of `updated`; every listed source is fresh, so that the choice is followed.
SelectionResult run(Selector &sel, Inputs &in, int updated, bool all_fresh = false) {
  if (all_fresh) {
    for (int i = 0; i < MAX_SELECTION; i++) {
      if (in[i].active)
        sel.set_fresh(i);
    }
  }
  sel.set_fresh(updated);
  return sel.select(in.in, updated, 1, 1.0);
}

// A random source that always gives one number.
class FixedRng final : public RandomSource {
 public:
  explicit FixedRng(uint32_t v) : v_(v) {}
  uint32_t next_u32() override { return this->v_; }

 private:
  uint32_t v_;
};

// SPEC 8.1: the exact distribution of the number of runs, from its formulas.
double log_choose(int a, int b) {
  if (b < 0 || b > a)
    return -INFINITY;
  return std::lgamma(a + 1.0) - std::lgamma(b + 1.0) - std::lgamma(a - b + 1.0);
}
double choose(int a, int b) { return b < 0 || b > a ? 0.0 : std::exp(log_choose(a, b)); }
double runs_pmf(int n1, int n2, int r) {
  const double total = choose(n1 + n2, n1);
  if (r % 2 == 0) {
    const int k = r / 2;
    return 2.0 * choose(n1 - 1, k - 1) * choose(n2 - 1, k - 1) / total;
  }
  const int k = (r - 1) / 2;
  return (choose(n1 - 1, k) * choose(n2 - 1, k - 1) + choose(n1 - 1, k - 1) * choose(n2 - 1, k)) / total;
}

}  // namespace

TEST_CASE("spec constants: the defaults of section 10 in the configuration structs") {
  const DisciplineConfig d{};
  SPEC("10 (S_thr 1 s)", 1e6, d.step_threshold_us);
  SPEC("10 (S_lim 3 updates)", 3, d.step_limit);
  SPEC("10 (X off)", 0.0, d.max_step_us);
  SPEC_NEAR("10 (R_slew 1/12, 83333 ppm)", 83333.0, d.max_slew_rate * 1e6, 0.5);
  SPEC("10 (R_slew 1/12)", 1.0 / 12.0, d.max_slew_rate);
  SPEC_NEAR("10 (F_max 500 ppm)", 500.0, d.max_frequency * 1e6, 1e-9);
  SPEC("10 (omega 1 ppm)", 1.0, d.wander_ppm);
  SPEC("10 (B_upd 1000 ppm)", 1000.0, d.max_freq_bound_ppm);
  SPEC("10 (X_start 1)", 1, d.unchecked_updates);
  SPEC("10 (X_ign 2)", 2, d.ignored_corrections);
  SPEC("10 (K_corr 3)", 3.0, d.correction_ratio);

  const SourceContext c{};
  SPEC("10 (rho 1 us)", 1.0, c.local_precision_us);
  SPEC("10 (D_max 3 s)", 3e6, c.max_distance_us);
  SPEC("10 (J_max 1 s)", 1e6, c.max_jitter_us);
  SPEC_NEAR("10 (PHI 15 ppm)", 15.0, c.phi * 1e6, 1e-9);
  SPEC("10 (omega 1 ppm)", 1.0, c.max_clock_error_ppm);

  const ClientConfig cc{};
  SPEC("10 (M 1)", 1, cc.min_sources);
  SPEC("10 (H 1 h)", 3600 * S, cc.holdover_us);
  SPEC("10 (E_max 100 ms)", 100000.0, cc.max_error_us);
  SPEC("6.1 (the saved frequency bound is 1e6 ppm when none)", 1e6, cc.initial_freq_skew.ppm);

  const SourceConfig sc{};
  SPEC("10 (P_lo 4)", 4, sc.min_poll);
  SPEC("10 (P_hi 6 core default)", 6, sc.max_poll);
  SPEC("10 (burst on)", 1, sc.iburst ? 1 : 0);
  SPEC("10 (N_t 8)", 8, sc.poll_target);
  SPEC("10 (F off)", 0, sc.filter);
  SPEC("10 (W_floor 6)", 6, sc.min_samples);
  SPEC("10 (W_cap 0 means 64)", 0, sc.max_samples);

  const PollConfig pc{};
  SPEC("10 (P_lo 4)", 4, pc.min_poll);
  SPEC("10 (P_hi 6 core default)", 6, pc.max_poll);
  SPEC("10 (burst on)", 1, pc.burst ? 1 : 0);

  const RefclockConfig rc{};
  SPEC("4 and 10 (reference clock poll 4)", 4, rc.poll);
  SPEC("4 and 10 (reference clock filter 64)", 64, rc.filter);
  SPEC("4 (reference clock stratum 0)", 0, rc.stratum);
}

TEST_CASE("spec constants: sources, reference clocks and candidates (section 10)") {
  SPEC("10 (4 sources, build-time define)", 4, MAX_SOURCES);
#if NTP_MAX_REFCLOCKS > 0
  SPEC("10 (4 reference clocks)", 4, MAX_REFCLOCKS);
#endif  // NTP_MAX_REFCLOCKS > 0
}

TEST_CASE("spec constants: W_cap is clamped as section 10 says; 3 samples make a source selectable") {
  Estimator e;
  e.configure(0, 6);
  SPEC("10 (W_cap 0 means 64)", 64, e.regression().capacity());
  e.configure(-3, 6);
  SPEC("10 (W_cap below 0 means 64)", 64, e.regression().capacity());
  e.configure(100, 6);
  SPEC("10 (W_cap clamped to 64)", 64, e.regression().capacity());
  e.configure(1, 6);
  SPEC("10 (W_cap 1)", 1, e.regression().capacity());

  // SPEC 3.7 test 1: 3 samples, or W_cap of them when W_cap is 1 or 2.
  Sample s;
  s.stratum = 2;
  s.delay_us = 100.0;
  s.dispersion_us = 50.0;
  Estimator f;
  f.configure(8, 6);
  for (int i = 0; i < 3; i++) {
    s.raw = (i + 1) * 16 * S;
    SPEC_TRUE("3.7 test 1 (fewer than 3 samples are no statistics)", !f.has_stats());
    f.add(s, 0.0, 0.0, 0.0, 1.0);
  }
  SPEC_TRUE("3.7 test 1 (3 samples are statistics)", f.has_stats());
  for (int cap = 1; cap <= 2; cap++) {
    Estimator g;
    g.configure(cap, 1);
    for (int i = 0; i < cap; i++) {
      s.raw = (i + 1) * 16 * S;
      SPEC_TRUE("3.7 test 1 (W_cap samples are statistics when W_cap is 1 or 2)", !g.has_stats());
      g.add(s, 0.0, 0.0, 0.0, 1.0);
    }
    SPEC_TRUE("3.7 test 1 (W_cap samples are statistics when W_cap is 1 or 2)", g.has_stats());
  }
}

TEST_CASE("spec constants: the slope is valid when the x variance exceeds 0.25 s^2 (SPEC 3.3)") {
  // Three equally weighted samples a seconds apart have an x variance of 2 a^2 / 3: 0.24 at 0.6 s, 0.2563 at 0.62 s.
  for (int pass = 0; pass < 2; pass++) {
    const int64_t spacing = pass == 0 ? 600000 : 620000;
    Regression r;
    for (int i = 0; i < 3; i++)
      r.add(i * spacing, 10.0 * i, 100.0);
    r.fit(0.0, 1.0, 3);
    SPEC_TRUE("3.3 (slope validity threshold 0.25 s^2)", r.slope_valid() == (pass == 1));
  }
  // Without a valid slope the bounds are the fixed ones.
  Regression r;
  r.add(0, 0.0, 100.0);
  r.add(1000, 1.0, 100.0);
  r.fit(0.0, 1.0, 3);
  SPEC("3.3 (slope sd 2000 ppm)", 2000.0, r.freq_sd_ppm());
  SPEC("3.5 (skew 2000 ppm)", 2000.0, r.skew_ppm());
  SPEC("3.3 (offset sd 4 s)", 4e6, r.offset_sd_us());
}

TEST_CASE("spec constants: the runs test rejects at the 5 % level (SPEC 8.1)") {
  int below_2 = 0, between_2_and_5 = 0, between_5_and_10 = 0;
  for (int n1 = 1; n1 <= 14; n1++) {
    for (int n2 = 1; n2 <= 14; n2++) {
      double lower_tail = 0.0;
      const int n = n1 + n2;
      for (int r = 2; r <= n; r++) {
        lower_tail += runs_pmf(n1, n2, r);
        if (std::fabs(lower_tail - 0.05) < 1e-9)
          continue;  // on the boundary: the rounding of the sum decides
        SPEC_TRUE("8.1 (too few runs when P(runs up to R) < 0.05)", runs_too_few(n1, n2, r) == (lower_tail < 0.05));
        below_2 += lower_tail < 0.02 ? 1 : 0;
        between_2_and_5 += lower_tail >= 0.02 && lower_tail < 0.05 ? 1 : 0;
        between_5_and_10 += lower_tail >= 0.05 && lower_tail < 0.10 ? 1 : 0;
      }
    }
  }
  // The sweep has cases on both sides of the neighbouring levels, so that 2 % or 10 % would be seen.
  SPEC_TRUE("8.1 (sweep covers the levels around 5 %)", below_2 > 0 && between_2_and_5 > 0 && between_5_and_10 > 0);
  SPEC_TRUE("8.1 (never rejects without both signs)", !runs_too_few(0, 9, 1) && !runs_too_few(9, 0, 1));
}

TEST_CASE("spec constants: Student t quantile at p = 0.9995 (SPEC 8.2, 3.5)") {
  const double pi = 3.14159265358979323846;
  // nu = 1: tan(pi * 0.4995), about 636.6.
  SPEC_NEAR("8.2 (t for nu = 1)", std::tan(pi * 0.4995), student_t_9995(1), 1e-6 * 636.6);
  SPEC_NEAR("8.2 (t for nu = 1, about 636.6)", 636.6, student_t_9995(1), 0.1);
  // nu = 2: A = sin(theta) = 0.999.
  SPEC_NEAR("8.2 (t for nu = 2)", std::sqrt(2.0) * std::tan(std::asin(0.999)), student_t_9995(2), 1e-4);
  // The central probability at the quantile is 0.999 for every nu; it falls towards 3.2905 as nu grows.
  for (int nu : {1, 2, 3, 4, 5, 10, 31, 62, 126})
    SPEC_NEAR("8.2 (A(t) = 2p - 1 at the quantile)", 0.999, student_t_central(student_t_9995(nu), nu), 1e-6);
  SPEC_TRUE("8.2 (falls towards 3.2905)", student_t_9995(126) > 3.2905 && student_t_9995(126) < 3.4);
  SPEC_NEAR("8.2 (A for nu = 1 at t = 1 is 2 theta / pi = 0.5)", 0.5, student_t_central(1.0, 1), 1e-12);
}

TEST_CASE("spec constants: the median filter output (SPEC 2.5 steps 2 to 4)") {
  // Offsets 0, 1, 2, 3, 10 at one frequency of 0: median 2, deviations 2, 1, 0, 1, 8 with median 1.
  Sample s[5];
  const double o[5] = {0.0, 1.0, 2.0, 3.0, 10.0};
  for (int k = 0; k < 5; k++) {
    s[k].raw = (k + 1) * 16 * S;
    s[k].y_us = o[k];
  }
  const Sample m = median_sample(s, 5, 0.0);
  SPEC("2.5 step 2 (median)", 2.0, m.y_us);
  // s = 1.4826 * MAD, se = 1.2533 * s / sqrt(n); the mean dispersion is 0, so the dispersion is the standard error.
  const double se = 1.2533 * (1.4826 * 1.0) / std::sqrt(5.0);
  SPEC_NEAR("2.5 step 4 (dispersion is max(mean, se))", se, m.dispersion_us, 1e-12);
  SPEC_NEAR("2.5 step 4 (root dispersion is max(mean, se))", se, m.root_dispersion_us, 1e-12);
}

TEST_CASE("spec constants: the reference clock filter is a 20 % trimmed mean with the winsorised sd (SPEC 4)") {
  // The expected values from SPEC 4: drop floor(0.2 n) from each end, standard error s_w / (0.6 sqrt(n)).
  for (int n : {4, 5, 10, 11}) {
    std::vector<double> v;
    Sample s[64];
    for (int k = 0; k < n; k++) {
      v.push_back(k == n - 1 ? 100.0 : double(k) * 1.5);
      s[k].raw = (k + 1) * 4 * S;
      s[k].y_us = v.back();
    }
    const int g = int(std::floor(0.2 * n));
    double sum = 0.0;
    for (int k = g; k < n - g; k++)
      sum += v[k];
    const double mean = sum / (n - 2 * g);
    std::vector<double> w(v);
    for (int k = 0; k < g; k++) {
      w[k] = v[g];
      w[n - 1 - k] = v[n - 1 - g];
    }
    double wm = 0.0;
    for (double x : w)
      wm += x;
    wm /= n;
    double ss = 0.0;
    for (double x : w)
      ss += (x - wm) * (x - wm);
    const double se = std::sqrt(ss / (n - 1)) / (0.6 * std::sqrt(double(n)));
    const Sample out = trimmed_mean_sample(s, n, 0.0, 1.0);
    // The output time is the mean raw time, and with freq 0 the output is the mean itself.
    SPEC_NEAR("4 (20 % trimmed mean)", mean, out.y_us, 1e-9);
    SPEC_NEAR("4 (standard error s_w / (0.6 sqrt(n)))", se, out.dispersion_us, 1e-9);
  }
  Sample one;
  one.raw = S;
  SPEC("4 (standard error is rho with fewer than 2 samples)", 7.0,
       trimmed_mean_sample(&one, 1, 0.0, 7.0).dispersion_us);
}

TEST_CASE("spec constants: the poll interval is randomised in [0, 2 %), lengthening only (SPEC 1.2)") {
  PollConfig cfg;
  cfg.burst = false;
  for (int pass = 0; pass < 2; pass++) {
    Poller p;
    p.start(cfg, 0);
    FixedRng rng(pass == 0 ? 0u : 0xFFFFFFFFu);
    p.on_send(0, rng);
    const int64_t nominal = 16 * S;  // 2^4 s
    if (pass == 0) {
      SPEC("1.2 (never below the nominal interval)", nominal, p.next_poll());
    } else {
      SPEC_TRUE("1.2 (under 2 % longer)", p.next_poll() < nominal + nominal / 50);
      SPEC_TRUE("1.2 (up to 2 % longer)", p.next_poll() > nominal + nominal / 50 - 100);
    }
  }
}

TEST_CASE("spec constants: the burst is 4 good samples or 8 requests, 2 s apart (SPEC 1.3)") {
  FixedRng rng(0);
  Poller p;
  p.start(PollConfig{}, 0);
  for (int k = 1; k <= 8; k++) {
    p.on_send(0, rng);
    if (k < 8)
      SPEC("1.3 (requests 2 s apart)", 2 * S, p.next_poll());
  }
  SPEC_TRUE("1.3 (the 8th request ends the burst)", !p.in_burst());

  Poller q;
  q.start(PollConfig{}, 0);
  q.on_send(0, rng);
  q.on_reply(true);
  for (int k = 1; k <= 4; k++)
    SPEC_TRUE("1.3 (the 4th good sample ends the burst)", q.on_good_sample() == (k == 4));
}

TEST_CASE("spec constants: a RATE reply pushes the next poll back by 4 intervals, once (SPEC 1.8)") {
  // SPEC 1.8 says the push is the due time of the next request (from the last request) plus 4 further intervals,
  // and also that it is "measured from the reply". The code puts it at the reply time plus one interval plus 4
  // intervals. The two readings differ by the time between the request and the reply, so the reply here comes at
  // the time of the request, where they agree: only the 4 further intervals are pinned, not the base.
  PollConfig cfg;
  cfg.burst = false;
  Poller p;
  p.start(cfg, 0);
  FixedRng rng(0);
  p.on_send(0, rng);
  p.on_reply(true);
  const int64_t plain_due = p.next_poll();
  const int64_t interval = 16 * S;  // 2^4 s
  p.on_rate(0, rng);
  SPEC("1.8 (4 further intervals after the plain due time)", 4 * interval, p.next_poll() - plain_due);
  SPEC("1.8 (P is not changed by the RATE)", 4, p.poll());
  // Once: the request after it is due one plain interval later.
  const int64_t t1 = p.next_poll();
  p.on_send(t1, rng);
  SPEC("1.8 (the push is not repeated)", t1 + interval, p.next_poll());
}

TEST_CASE("spec constants: the reach register holds 8 polls (SPEC 1.4)") {
  FixedRng rng(0);
  Poller p;
  p.start(PollConfig{}, 0);
  for (int k = 0; k < 12; k++)
    p.on_send(k * S, rng);
  SPEC("1.4 (size is at most 8)", 8, p.reach_size());
}

namespace {
struct Bench {
  SourceContext ctx;
  Source src;
  ClockModel model;
  test_util::TestRng rng{11};
  int64_t epoch{0};
  bool epoch_set{false};
  uint8_t req[NTP_PACKET_SIZE]{};
  int64_t sent_at{0};
  static constexpr int64_t UTC0 = 1795780800LL * S;

  explicit Bench(const SourceConfig &cfg = SourceConfig{}) {
    this->src.start(cfg, 0, &this->ctx);
    this->model.init(0, UtcUs{UTC0}, 0.0);
    this->model.step(0, 0.0);
  }
  RxStatus exchange(int64_t raw, const ReplyOptions &o = {}, size_t len = NTP_PACKET_SIZE) {
    this->src.make_request(raw, this->req, this->rng);
    uint8_t rep[NTP_PACKET_SIZE + 8]{};
    const int64_t t = UTC0 + raw;
    make_reply(this->req, (t + 1000) * 1000, (t + 1050) * 1000, rep, o);
    return this->src.on_response(rep, len, raw + 2050, this->model.snapshot(), this->epoch, this->epoch_set,
                                 UTC0 / S - 86400, this->rng, false);
  }
};
}  // namespace

TEST_CASE("spec constants: reply limits of SPEC 2.1 (versions, length, root distance 16 s)") {
  Bench b;
  ReplyOptions far;
  far.root_delay_s = 20.0;
  far.root_dispersion_s = 6.0;  // 10 + 6 = 16 s: over
  SPEC_TRUE("2.1 test 10 (root distance of 16 s is too far)",
            b.exchange(16 * S, far) == RxStatus::RX_STATUS_BAD_DISTANCE);
  far.root_dispersion_s = 5.99;
  SPEC_TRUE("2.1 test 10 (root distance just under 16 s is accepted)",
            b.exchange(32 * S, far) != RxStatus::RX_STATUS_BAD_DISTANCE);
  for (int v = 2; v <= 5; v++) {
    ReplyOptions o;
    o.version = uint8_t(v);
    SPEC_TRUE("2.1 test 4 (versions 3 and 4 are accepted, others not)",
              (b.exchange((48 + 16 * v) * S, o) == RxStatus::RX_STATUS_BAD_VERSION) == (v != 3 && v != 4));
  }
  SPEC_TRUE("2.1 test 2 (47 bytes are too short)",
            b.exchange(200 * S, {}, NTP_PACKET_SIZE - 1) == RxStatus::RX_STATUS_BAD_LENGTH);
  SPEC_TRUE("2.1 test 2 (49 bytes are too long)",
            b.exchange(216 * S, {}, NTP_PACKET_SIZE + 1) == RxStatus::RX_STATUS_BAD_LENGTH);
}

TEST_CASE("spec constants: the configuration limits a source forces (SPEC 10)") {
  SourceConfig c;
  c.min_poll = 2;
  c.max_poll = 1;
  c.poll_target = 0;
  c.filter = 40;
  Bench low(c);
  SPEC("10 (P_lo >= 4 forced)", 4, low.src.config().min_poll);
  SPEC("10 (P_hi >= P_lo forced)", 4, low.src.config().max_poll);
  SPEC("10 (N_t >= 1 forced)", 1, low.src.config().poll_target);
  SPEC("10 (F at most 16)", 16, low.src.config().filter);
  c.filter = -2;
  Bench off(c);
  SPEC("10 (F at least 0)", 0, off.src.config().filter);
}

TEST_CASE("spec constants: choice distance weights, the NTP margin and the switch factor (SPEC 5.4, 5.5)") {
  // Stratum weight 1 ms: a source one stratum further needs to be more than 1 ms closer.
  for (int pass = 0; pass < 2; pass++) {
    const double closer = pass == 0 ? 900.0 : 1100.0;
    Selector sel;
    Inputs in;
    in[0] = source(0, 5000.0, 2);
    in[1] = source(0, 5000.0 - closer, 3);
    const SelectionResult r = run(sel, in, 0, true);
    SPEC("5.4 (stratum weight 1 ms)", pass == 0 ? 0 : 1, r.chosen);
  }
#if NTP_MAX_REFCLOCKS > 0
  // NTP margin 100 us: a reference clock wins a tie against a server by that much.
  for (int pass = 0; pass < 2; pass++) {
    Selector sel;
    Inputs in;
    in[0] = source(0, 5000.0, 2);
    in[MAX_SOURCES] = source(0, 5000.0 + (pass == 0 ? 90.0 : 110.0), 2, false);
    const SelectionResult r = run(sel, in, 0, true);
    SPEC("5.4 (NTP margin 100 us)", pass == 0 ? MAX_SOURCES : 0, r.chosen);
  }
#endif  // NTP_MAX_REFCLOCKS > 0
  // Switch factor 10: a source closer by a ratio over 10 takes over from the followed one in one selection.
  for (int pass = 0; pass < 2; pass++) {
    Selector sel;
    Inputs in;
    in[0] = source(0, 10000.0);
    SPEC("5.5 (the only source is followed)", 0, run(sel, in, 0).chosen);
    const double choice = pass == 0 ? 999.0 : 1001.0;  // the stratum distance of the followed source is 10000
    in[1] = source(0, choice - 100.0);                 // plus the NTP margin of 100 us
    const SelectionResult r = run(sel, in, 1);
    SPEC("5.5 (switch factor 10)", pass == 0 ? 1 : 0, r.chosen);
    if (pass == 1)  // a source that takes over starts with a clean slate (5.5)
      SPEC_NEAR("5.5 (the score is the distance ratio)", 10000.0 / choice, r.score[1], 1e-9);
  }
}

TEST_CASE("spec constants: combining admits within 3 times the distance and frequency spread (SPEC 5.8)") {
  // Distance: j is admitted when its distance is at most 3 * (distance of the selected + 100 us).
  for (int pass = 0; pass < 2; pass++) {
    Selector sel;
    Inputs in;
    in[0] = source(0, 1000.0);
    in[1] = source(0, pass == 0 ? 3300.0 : 3301.0);
    const SelectionResult r = run(sel, in, 0, true);
    SPEC("5.8 (distance ratio 3, including the 100 us)", pass == 0 ? 2 : 1, r.combined.used);
  }
  // Frequency: |f_j - f_sel| <= 3 * (skew_j + skew_sel + omega); here 3 * (0.3 + 0.3 + 1) = 4.8 ppm.
  for (int pass = 0; pass < 2; pass++) {
    Selector sel;
    Inputs in;
    in[0] = source(0, 1000.0);
    in[1] = source(0, 1000.0);
    in[1].est.freq_ppm = in[0].est.freq_ppm + (pass == 0 ? 4.7 : 4.9);
    const SelectionResult r = run(sel, in, 0, true);
    SPEC("5.8 (frequency ratio 3)", pass == 0 ? 2 : 1, r.combined.used);
  }
}

TEST_CASE("spec constants: an excluded source passes 32 combinations in a row, 1 during start-up (SPEC 5.8)") {
  for (int history : {8, 7}) {
    Selector sel;
    Inputs in;
    in[0] = source(0, 1000.0);
    in[1] = source(0, 3301.0);  // too far: excluded
    in[1].reach_size = history;
    SPEC("5.8 (a distant source is not combined)", 1, run(sel, in, 0, true).combined.used);
    in[1] = source(0, 1000.0);  // passes from now on
    in[1].reach_size = history;
    const int need = history < 8 ? 1 : 32;
    for (int k = 1; k <= 34; k++) {
      const int used = run(sel, in, 0, true).combined.used;
      SPEC_TRUE("5.8 (32 passes in a row, 1 while the reach size is under 8)", used == (k >= need ? 2 : 1));
    }
  }
}

TEST_CASE("spec constants: the limits of the reference clock configuration (SPEC 10)") {
  RefclockConfig c;
  c.poll = -3;
  RefclockSource low;
  low.start(nullptr, c, 0);
  SPEC("10 (reference clock poll at least 0)", 0, low.config().poll);
  c.poll = 99;
  RefclockSource high;
  high.start(nullptr, c, 0);
  SPEC("10 (reference clock poll at most 10)", 10, high.config().poll);
  c.poll = 10;
  RefclockSource top;
  top.start(nullptr, c, 0);
  SPEC("10 (reference clock poll 10 is allowed)", 10, top.config().poll);

  // The filter keeps 1 .. 64 samples.
  for (int pass = 0; pass < 2; pass++) {
    SampleFilter f;
    f.set_capacity(pass == 0 ? 0 : 100);
    Sample s;
    for (int i = 1; i <= 70; i++) {
      s.raw = i * S;
      f.add(s);
    }
    SPEC(pass == 0 ? "10 (reference clock filter at least 1)" : "10 (reference clock filter at most 64)",
         pass == 0 ? 1 : 64, f.size());
  }
}

TEST_CASE("spec constants: the combined frequency sd and skew are floored at 1e-6 ppm (SPEC 5.8)") {
  Selector sel;
  Inputs in;
  in[0] = source(0, 1000.0);
  in[0].est.freq_sd_ppm = 0.0;
  in[0].est.skew_ppm = 0.0;
  const SelectionResult r = run(sel, in, 0, true);
  SPEC_TRUE("5.8 (a frequency is combined)", r.combined.freq_valid);
  SPEC_NEAR("5.8 (sd weight floor 1e-6 ppm)", 1e-6, r.combined.freq_sd_ppm, 1e-12);
  SPEC_NEAR("5.8 (skew floor 1e-6 ppm)", 1e-6, r.combined.skew_ppm, 1e-12);
}

TEST_CASE("spec constants: a slew lasts at least 1 s (SPEC 6.4)") {
  Discipline d;
  d.init(DisciplineConfig{}, 0, UtcUs{1795780800LL * S}, 0.0, Ppm{1e6});
  Combined c;
  c.ok = true;
  c.freq_valid = true;
  c.freq_sd_ppm = 0.3;
  c.skew_ppm = 1.0;
  c.distance_us = 500.0;
  c.offset_sd_us = 0.01;
  c.used = 1;
  c.offset_us = 0.0;
  d.update(0, c);
  c.offset_us = 5.0;  // small and certain: the other two terms are well under 1 s
  d.update(16 * S, c);
  SPEC_NEAR("6.4 (slew floor 1 s)", 1.0, double(d.model().slew_end - 16 * S) * 1e-6, 1e-5);
}

namespace {
// n samples 16 s apart whose offsets lean with the delay by k, as in the estimator tests.
Regression leaning(int n, double k, double spread_us, uint64_t seed = 11) {
  Regression r;
  test_util::TestRng rng(seed);
  for (int i = 0; i < n; i++) {
    const double delay = 200.0 - spread_us * std::log((double(rng.next_u32()) + 1.0) / 4294967297.0);
    r.add(int64_t(i) * 16 * S, k * (delay - 200.0), delay / 2.0 + 5.0, delay);
  }
  r.fit(0.0, 1.0, 64);
  return r;
}
}  // namespace

TEST_CASE("spec constants: the asymmetry is held to +-0.5 and needs 4 samples (SPEC 3.3a)") {
  SPEC("3.3a (k at most +0.5)", 0.5, leaning(48, 0.9, 150.0).asymmetry());
  SPEC("3.3a (k at least -0.5)", -0.5, leaning(48, -0.9, 150.0).asymmetry());
  // Delays 30 ms apart, so that one degree of freedom is enough for a significant lean.
  for (uint64_t seed = 1; seed <= 20; seed++)
    SPEC("3.3a (3 samples: no k)", 0.0, leaning(3, 0.4, 30000.0, seed).asymmetry());
  SPEC_NEAR("3.3a (4 samples: k is used)", 0.4, leaning(4, 0.4, 30000.0).asymmetry(), 0.05);
}

TEST_CASE("spec constants: the status stratum is 16 when no source is followed (SPEC 6.8)") {
  test_util::TestRng rng(7);
  ClientConfig cfg;
  ClientCore core(cfg, rng, 0);
  SPEC("6.8 (stratum 16 when none)", 16, core.status(0).stratum);
}

TEST_CASE("spec constants: the spike test starts when the fit holds 6 samples (SPEC 2.4)") {
  for (int n = 5; n <= 6; n++) {
    Estimator e;
    e.configure(0, 6);
    test_util::TestRng rng(7);
    Sample s;
    s.stratum = 2;
    s.dispersion_us = 2.0;
    for (int i = 0; i < n; i++) {
      s.raw = int64_t(i) * 16 * S;
      s.y_us = rng.normal();
      s.delay_us = 1000.0 + std::fabs(rng.normal());
      e.add(s, 1000.0, 2.0, 0.0, 1.0);
    }
    // A delay 50 ms over the best one with the offset on the line: far over any allowance.
    s.raw = int64_t(n) * 16 * S;
    s.y_us = 0.0;
    s.delay_us = 51000.0;
    SPEC_TRUE("2.4 (a spike is found from 6 samples, not before)", e.is_spike(s, 1.0) == (n == 6));
  }
}

TEST_CASE("spec constants: a reference clock sample older than 4 s is dropped at poll 0 (SPEC 4)") {
  struct OneShot final : Refclock {
    std::vector<RefclockSample> q;
    int take_samples(int64_t, RefclockSample *out, int max) override {
      int n = 0;
      while (n < max && !this->q.empty()) {
        out[n++] = this->q.front();
        this->q.erase(this->q.begin());
      }
      return n;
    }
  } clock;
  constexpr int64_t utc0 = 1795780800LL * S;
  // max(2 * 2^0 s, 4 s) is 4 s: a sample 4.1 s old is dropped, one 3.9 s old is kept.
  clock.q.push_back(RefclockSample{95900000, UtcUs{utc0 + 95900000}, 2.0, 0});
  clock.q.push_back(RefclockSample{96100000, UtcUs{utc0 + 96100000}, 2.0, 0});
  RefclockConfig cfg;
  cfg.poll = 0;
  RefclockSource rc;
  rc.start(&clock, cfg, 100 * S);
  ClockModel model;
  model.init(0, UtcUs{utc0}, 0.0);
  model.step(0, 0.0);
  int64_t epoch = 0;
  bool epoch_set = false;
  rc.tick(100 * S, model.snapshot(), epoch, epoch_set, 1.0);
  SPEC("4 (a sample over 4 s old is dropped, 4 s floor at poll 0)", 1, rc.dropped());
}
