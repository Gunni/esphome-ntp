#include "statistics.h"

#include <cmath>

namespace esphome::ntp::core {

namespace {

constexpr double PI = 3.14159265358979323846;

// ln(k!) for k = 0 .. RUNS_EXACT_MAX, so that the binomial coefficients of the runs distribution don't overflow
// (SPEC 8.1: computed in log space).
constexpr int RUNS_EXACT_MAX = 128;
struct LogFactorials {
  double v[RUNS_EXACT_MAX + 1];
};
const LogFactorials &log_factorials() {
  static const LogFactorials TABLE = [] {
    LogFactorials t{};
    for (int k = 0; k <= RUNS_EXACT_MAX; k++)
      t.v[k] = std::lgamma(double(k) + 1.0);
    return t;
  }();
  return TABLE;
}

// ln C(a, b); -inf where C(a, b) = 0 (b < 0 or b > a).
double log_choose(int a, int b) {
  if (b < 0 || b > a || a < 0)
    return -INFINITY;
  const LogFactorials &lf = log_factorials();
  return lf.v[a] - lf.v[b] - lf.v[a - b];
}

// P(R = r) of the runs distribution, SPEC 8.1.
double runs_probability(int n1, int n2, int r, double log_total) {
  double log_ways;
  if (r % 2 == 0) {
    const int k = r / 2;
    log_ways = std::log(2.0) + log_choose(n1 - 1, k - 1) + log_choose(n2 - 1, k - 1);
  } else {
    const int k = (r - 1) / 2;
    const double a = log_choose(n1 - 1, k) + log_choose(n2 - 1, k - 1);
    const double b = log_choose(n1 - 1, k - 1) + log_choose(n2 - 1, k);
    const double m = a > b ? a : b;
    if (m == -INFINITY)
      return 0.0;
    log_ways = m + std::log(std::exp(a - m) + std::exp(b - m));
  }
  return log_ways == -INFINITY ? 0.0 : std::exp(log_ways - log_total);
}

// The normal approximation of SPEC 8.1, with continuity correction, for N beyond the exact table.
double runs_lower_tail_normal(int n1, int n2, int runs) {
  const double a = double(n1), b = double(n2), n = a + b;
  const double mean = 2.0 * a * b / n + 1.0;
  const double var = 2.0 * a * b * (2.0 * a * b - n) / (n * n * (n - 1.0));
  if (!(var > 0.0))
    return 1.0;
  const double z = (double(runs) + 0.5 - mean) / std::sqrt(var);
  return 0.5 * std::erfc(-z / std::sqrt(2.0));
}

// A(theta) of SPEC 8.2, with theta = atan(t / sqrt(nu)).
double central_from_theta(double theta, int nu) {
  const double s = std::sin(theta), c = std::cos(theta), c2 = c * c;
  if (nu == 1)
    return 2.0 * theta / PI;
  double sum = 1.0, term = 1.0;
  if (nu % 2 == 1) {
    // 1 + (2/3) c^2 + (2*4)/(3*5) c^4 + ... + (2*4*...*(nu-3))/(3*5*...*(nu-2)) c^(nu-3)
    for (int j = 2; j <= nu - 3; j += 2) {
      term *= double(j) / double(j + 1) * c2;
      sum += term;
    }
    return 2.0 / PI * (theta + s * c * sum);
  }
  // 1 + (1/2) c^2 + (1*3)/(2*4) c^4 + ... + (1*3*...*(nu-3))/(2*4*...*(nu-2)) c^(nu-2)
  for (int j = 1; j <= nu - 3; j += 2) {
    term *= double(j) / double(j + 1) * c2;
    sum += term;
  }
  return s * sum;
}

// Solves A(t) = 0.999 by bisection over theta in (0, pi/2), where A increases; far beyond the 1e-6 relative accuracy
// SPEC 8.2 asks for.
double solve_t_9995(int nu) {
  constexpr double TARGET = 2.0 * 0.9995 - 1.0;
  double lo = 0.0, hi = PI / 2.0;
  for (int i = 0; i < 200 && hi - lo > 1e-15; i++) {
    const double mid = 0.5 * (lo + hi);
    if (central_from_theta(mid, nu) < TARGET) {
      lo = mid;
    } else {
      hi = mid;
    }
  }
  return std::sqrt(double(nu)) * std::tan(0.5 * (lo + hi));
}

struct TQuantiles {
  double v[T_QUANTILE_MAX_NU + 1];
};

}  // namespace

double runs_lower_tail(int n1, int n2, int runs) {
  if (n1 <= 0 || n2 <= 0)
    return 1.0;
  const int n = n1 + n2;
  if (n > RUNS_EXACT_MAX)
    return runs_lower_tail_normal(n1, n2, runs);
  const double log_total = log_choose(n, n1);
  double p = 0.0;
  for (int r = 2; r <= runs && r <= n; r++)
    p += runs_probability(n1, n2, r, log_total);
  return p > 1.0 ? 1.0 : p;
}

bool runs_too_few(int n1, int n2, int runs) {
  if (n1 <= 0 || n2 <= 0)
    return false;
  return runs_lower_tail(n1, n2, runs) < 0.05;
}

double student_t_central(double t, int nu) {
  if (nu < 1)
    nu = 1;
  return central_from_theta(std::atan(std::fabs(t) / std::sqrt(double(nu))), nu);
}

double student_t_9995(int nu) {
  static const TQuantiles TABLE = [] {
    TQuantiles q{};
    for (int k = 1; k <= T_QUANTILE_MAX_NU; k++)
      q.v[k] = solve_t_9995(k);
    return q;
  }();
  if (nu < 1)
    nu = 1;
  if (nu > T_QUANTILE_MAX_NU)
    nu = T_QUANTILE_MAX_NU;
  return TABLE.v[nu];
}

double median_in_place(double *v, int n) {
  if (n <= 0)
    return 0.0;
  for (int i = 1; i < n; i++) {  // insertion sort: at most 64 values
    const double x = v[i];
    int j = i - 1;
    for (; j >= 0 && v[j] > x; j--)
      v[j + 1] = v[j];
    v[j + 1] = x;
  }
  return n % 2 == 1 ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

}  // namespace esphome::ntp::core
