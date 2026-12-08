// Statistical functions of the estimator (SPEC 8), computed from their formulas, never typed in as tables.
#pragma once

namespace esphome::ntp::core {

// SPEC 8.1: P(R' <= runs) for n1 positives and n2 non-positives in random order (Wald & Wolfowitz 1940), exact for
// N = n1 + n2 <= 128, the normal approximation above. 1 when n1 or n2 is 0.
double runs_lower_tail(int n1, int n2, int runs);
// Too few runs for chance at the 5 % level (one-sided). Never when n1 or n2 is 0.
bool runs_too_few(int n1, int n2, int runs);

// SPEC 8.2: A(t) = P(|T| <= t) for Student's t with nu >= 1 degrees of freedom (Abramowitz & Stegun 26.7.3-4).
double student_t_central(double t, int nu);
// The 0.9995 quantile of Student's t with nu degrees of freedom (a two-sided 99.9 % interval). Filled at first use;
// nu is clamped to 1 .. T_QUANTILE_MAX_NU.
constexpr int T_QUANTILE_MAX_NU = 126;
double student_t_9995(int nu);

// The median of v[0 .. n-1] (the mean of the two middle values for an even n); sorts v. 0 for n <= 0.
double median_in_place(double *v, int n);

}  // namespace esphome::ntp::core
