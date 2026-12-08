#include "sample_filter.h"

#include <cmath>

#include "statistics.h"

namespace esphome::ntp::core {

namespace {

constexpr int MAX = SampleFilter::MAX_SAMPLES;

// SPEC 2.5 step 1: offsets with the oscillator's drift over the filter period taken out.
void detrend(const Sample *s, int n, double freq, double *o) {
  for (int k = 0; k < n; k++)
    o[k] = s[k].y_us - freq * double(s[k].raw - s[0].raw);
}

// The output's raw time: the mean of the held samples' raw times, rounded (from the first, so nothing overflows).
int64_t mean_raw(const Sample *s, int n) {
  double sum = 0.0;
  for (int k = 0; k < n; k++)
    sum += double(s[k].raw - s[0].raw);
  return s[0].raw + int64_t(std::llround(sum / double(n)));
}

struct Means {
  double delay{0.0}, dispersion{0.0}, root_delay{0.0}, root_dispersion{0.0};
};
Means means(const Sample *s, int n) {
  Means m;
  for (int k = 0; k < n; k++) {
    m.delay += s[k].delay_us;
    m.dispersion += s[k].dispersion_us;
    m.root_delay += s[k].root_delay_us;
    m.root_dispersion += s[k].root_dispersion_us;
  }
  m.delay /= double(n);
  m.dispersion /= double(n);
  m.root_delay /= double(n);
  m.root_dispersion /= double(n);
  return m;
}

}  // namespace

Sample median_sample(const Sample *s, int n, double freq) {
  double o[MAX], sorted[MAX];
  detrend(s, n, freq, o);
  for (int k = 0; k < n; k++)
    sorted[k] = o[k];
  const double med = median_in_place(sorted, n);
  // Normal-consistent MAD (Hampel 1974); the median's standard error is sqrt(pi/2) times the mean's.
  double dev[MAX];
  for (int k = 0; k < n; k++)
    dev[k] = std::fabs(o[k] - med);
  const double scale = 1.4826 * median_in_place(dev, n);
  const double se = 1.2533 * scale / std::sqrt(double(n));
  const Means m = means(s, n);

  Sample out = s[n - 1];  // stratum and reference ID: the newest sample's
  out.raw = mean_raw(s, n);
  out.y_us = med + freq * double(out.raw - s[0].raw);
  out.delay_us = m.delay;
  out.root_delay_us = m.root_delay;
  out.dispersion_us = m.dispersion > se ? m.dispersion : se;
  out.root_dispersion_us = m.root_dispersion > se ? m.root_dispersion : se;
  return out;
}

Sample trimmed_mean_sample(const Sample *s, int n, double freq, double rho_us) {
  double o[MAX];
  detrend(s, n, freq, o);
  median_in_place(o, n);  // sorts
  const int g = n / 5;    // floor(0.2 n) from each end (Tukey & McLaughlin 1963)
  double sum = 0.0;
  for (int k = g; k < n - g; k++)
    sum += o[k];
  const double tm = sum / double(n - 2 * g);
  double se = rho_us;
  if (n >= 2) {
    // The sd of the winsorised sample: each trimmed value replaced by the nearest kept one.
    double wsum = 0.0, w[MAX];
    for (int k = 0; k < n; k++) {
      w[k] = k < g ? o[g] : k >= n - g ? o[n - g - 1] : o[k];
      wsum += w[k];
    }
    const double wmean = wsum / double(n);
    double ss = 0.0;
    for (int k = 0; k < n; k++)
      ss += (w[k] - wmean) * (w[k] - wmean);
    const double sw = std::sqrt(ss / double(n - 1));
    se = sw / (0.6 * std::sqrt(double(n)));
  }
  const Means m = means(s, n);
  const double disp = m.dispersion > se ? m.dispersion : se;

  Sample out{};
  out.raw = mean_raw(s, n);
  out.y_us = tm + freq * double(out.raw - s[0].raw);
  out.dispersion_us = disp;
  out.root_dispersion_us = disp;
  return out;
}

}  // namespace esphome::ntp::core
