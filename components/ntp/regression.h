// The per-source estimator's line fit (SPEC 3.1-3.6): a weighted least-squares line through a source's samples
// against raw time, trimmed from the oldest end by a runs test, with its frequency bound and the sample that bounds
// the source's error best. gps_pps uses it for its pulse fit (no trimming).
#pragma once

#include <cmath>
#include <cstdint>

#include "statistics.h"

namespace esphome::ntp::core {

template<int N> class BasicRegression {
 public:
  static constexpr int MAX = N;

  // The sample that bounds the source's error most tightly (SPEC 3.6).
  struct Best {
    int64_t raw{0};
    double y_us{0.0};
    double root_distance_us{0.0};
    double root_delay_us{0.0};
    double root_dispersion_us{0.0};
  };

  // W_cap: the most samples in the fit window (1 .. N).
  void set_capacity(int cap) { this->cap_ = cap < 1 ? 1 : cap > N ? N : cap; }
  int capacity() const { return this->cap_; }

  // A sample at raw with value y. distance: its peer distance (the weights, SPEC 3.2); the rest: its delay (the spike
  // test's minimum) and its root delay and root dispersion to the primary (the best sample).
  // provisional: SPEC 2.5 step 6 (removed later by remove_provisional()).
  void add(int64_t raw, double y_us, double distance_us, double delay_us = 0.0, double root_delay_us = 0.0,
           double root_dispersion_us = 0.0, bool provisional = false) {
    if (this->n_ == this->cap_)
      this->retire_oldest_(1);
    this->fit_[this->n_++] = Point{raw, y_us, distance_us, delay_us, root_delay_us, root_dispersion_us, provisional};
    this->limit_past_();
  }

  // Fit samples that are / aren't provisional, and removing the provisional ones everywhere (refit afterwards).
  int provisional_count() const {
    int k = 0;
    for (int i = 0; i < this->n_; i++)
      k += this->fit_[i].provisional ? 1 : 0;
    for (int i = 0; i < this->np_; i++)
      k += this->past_[i].provisional ? 1 : 0;
    return k;
  }
  int settled_count() const {
    int k = 0;
    for (int i = 0; i < this->n_; i++)
      k += this->fit_[i].provisional ? 0 : 1;
    return k;
  }
  void remove_provisional() {
    int k = 0;
    for (int i = 0; i < this->n_; i++) {
      if (!this->fit_[i].provisional)
        this->fit_[k++] = this->fit_[i];
    }
    this->n_ = k;
    k = 0;
    for (int i = 0; i < this->np_; i++) {
      if (!this->past_[i].provisional)
        this->past_[k++] = this->past_[i];
    }
    this->np_ = k;
    this->limit_past_();
    this->fitted_ = false;
  }

  // Drops fit samples older than raw_min (the newest stays) and look-back samples older than it.
  void expire(int64_t raw_min) {
    int k = 0;
    while (k < this->n_ - 1 && this->fit_[k].raw < raw_min)
      k++;
    this->remove_fit_front_(k);
    int p = 0;
    while (p < this->np_ && this->past_[p].raw < raw_min)
      p++;
    this->remove_past_front_(p);
  }

  // SPEC 3.2-3.5. prior_slope_ppm: the slope when it can't be fitted; precision_us: rho; min_samples: W_floor
  // (min_samples >= N: no trimming).
  void fit(double prior_slope_ppm, double precision_us, int min_samples) {
    if (this->n_ == 0) {
      this->fitted_ = false;
      return;
    }
    this->rho_ = precision_us;
    this->asym_ = 0.0;
    this->d_ref_ = this->min_fit_delay_();
    this->compute_weights_();
    int first = 0;
    this->line_ = this->fit_from_(first, prior_slope_ppm);
    if (this->estimate_asymmetry_())
      this->line_ = this->fit_from_(first, prior_slope_ppm);
    // SPEC 3.4: trim from the oldest end while the residual signs are too few runs for chance.
    while (this->line_.valid && this->n_ - first > 3 && this->n_ - first > min_samples && this->runs_reject_(first)) {
      first++;
      this->line_ = this->fit_from_(first, prior_slope_ppm);
    }
    if (first > 0) {
      this->runs_drops_ += uint32_t(first);
      this->retire_oldest_(first);
      this->limit_past_();
    }
    this->skew_ = this->line_.valid ? this->line_.sd_b * student_t_9995(this->n_ - 2) : NO_SLOPE_SD_PPM;
    this->find_best_();
    this->fitted_ = true;
  }

  void clear() {
    this->n_ = 0;
    this->np_ = 0;
    this->asym_ = 0.0;
    this->d_ref_ = 0.0;
    this->fitted_ = false;
  }
  // Every stored value moves by us (a leap second, SPEC 3.1).
  void shift(double us) {
    for (int i = 0; i < this->n_; i++)
      this->fit_[i].y += us;
    for (int i = 0; i < this->np_; i++)
      this->past_[i].y += us;
    this->line_.a += us;
    this->best_.y_us += us;
  }

  bool fitted() const { return this->fitted_; }
  // SPEC 3.3a: k, the share of the extra delay of a sample that its offset leans by, and y with that share removed.
  double asymmetry() const { return this->asym_; }
  double adjusted_y(double y_us, double delay_us) const { return y_us - this->asym_ * (delay_us - this->d_ref_); }
  int size() const { return this->n_; }
  double predict(int64_t raw) const { return this->line_.a + this->line_.b * double(raw - this->line_.raw_ref) * 1e-6; }
  double slope_ppm() const { return this->line_.b; }
  bool slope_valid() const { return this->fitted_ && this->line_.valid; }
  double freq_sd_ppm() const { return this->line_.sd_b; }  // sd_b
  double skew_ppm() const { return this->skew_; }          // SPEC 3.5
  double sd_us() const { return std::sqrt(this->line_.var); }
  double offset_sd_us() const { return this->line_.sd_a; }  // sd_a, at the newest sample
  int64_t newest_raw() const { return this->n_ > 0 ? this->fit_[this->n_ - 1].raw : 0; }
  int64_t oldest_raw() const { return this->n_ > 0 ? this->fit_[0].raw : 0; }
  double newest_y() const { return this->n_ > 0 ? this->fit_[this->n_ - 1].y : 0.0; }
  uint32_t runs_drops() const { return this->runs_drops_; }
  const Best &best() const { return this->best_; }
  // The smallest delay among the samples kept (fit window and look-back, SPEC 2.4).
  double min_delay_us() const {
    double m = INFINITY;
    for (int i = 0; i < this->n_; i++)
      m = this->fit_[i].delay < m ? this->fit_[i].delay : m;
    for (int i = 0; i < this->np_; i++)
      m = this->past_[i].delay < m ? this->past_[i].delay : m;
    return m;
  }

 private:
  // Without a valid slope: SPEC 3.3, 3.5.
  static constexpr double NO_SLOPE_SD_PPM = 2000.0;
  static constexpr double NO_SLOPE_OFFSET_SD_US = 4e6;
  // SPEC 3.3a: an extra delay moves the offset by at most half of it.
  static constexpr double MAX_ASYMMETRY = 0.5;

  struct Point {
    int64_t raw;
    double y;
    double distance;
    double delay;
    double root_delay;
    double root_dispersion;
    bool provisional;
  };
  struct Past {  // a sample that left the fit window: kept for the runs test only (SPEC 3.1)
    int64_t raw;
    double y;
    double delay;
    bool provisional;
  };
  struct Line {
    bool valid{false};
    double a{0.0};  // at raw_ref, µs
    double b{0.0};  // ppm
    double var{0.0};
    double sd_b{NO_SLOPE_SD_PPM};
    double sd_a{NO_SLOPE_OFFSET_SD_US};
    int64_t raw_ref{0};
  };

  // SPEC 3.2: w = 1 / (s^2 + x^2), x the excess over the window's best distance, s = max(rho, median x); normalised
  // to sum to n. Computed once per fit, before trimming; the trimmed fits use the same weights (only sum(w) enters).
  void compute_weights_() {
    double d_min = INFINITY;
    for (int i = 0; i < this->n_; i++)
      d_min = this->fit_[i].distance < d_min ? this->fit_[i].distance : d_min;
    double x[N];
    for (int i = 0; i < this->n_; i++) {
      const double e = this->fit_[i].distance - d_min;
      x[i] = e > 0.0 ? e : 0.0;
    }
    double sorted[N];
    for (int i = 0; i < this->n_; i++)
      sorted[i] = x[i];
    const double med = median_in_place(sorted, this->n_);
    const double s = med > this->rho_ ? med : this->rho_;
    double sum = 0.0;
    for (int i = 0; i < this->n_; i++) {
      this->w_[i] = 1.0 / (s * s + x[i] * x[i]);
      sum += this->w_[i];
    }
    for (int i = 0; i < this->n_; i++)
      this->w_[i] *= double(this->n_) / sum;
  }

  double adjusted_(const Point &p) const { return this->adjusted_y(p.y, p.delay); }
  double min_fit_delay_() const {
    double m = INFINITY;
    for (int i = 0; i < this->n_; i++)
      m = this->fit_[i].delay < m ? this->fit_[i].delay : m;
    return m;
  }

  // SPEC 3.3a: k from the residuals of the line against the sample delays, over the whole window with the weights
  // of 3.2. True when it is significant, so the line has to be fitted again with the offsets adjusted.
  bool estimate_asymmetry_() {
    const int n = this->n_;
    // Three parameters are fitted, so t needs n - 3 >= 1 degrees of freedom.
    if (n < 4 || !this->line_.valid)
      return false;
    double sw = 0.0, swx = 0.0, swd = 0.0;
    for (int i = 0; i < n; i++) {
      sw += this->w_[i];
      swx += this->w_[i] * this->x_of_(this->fit_[i].raw);
      swd += this->w_[i] * (this->fit_[i].delay - this->d_ref_);
    }
    const double xm = swx / sw, dm = swd / sw;
    double sxx = 0.0, sxd = 0.0, sdd = 0.0, srd = 0.0, srr = 0.0;
    for (int i = 0; i < n; i++) {
      const double dx = this->x_of_(this->fit_[i].raw) - xm, dd = this->fit_[i].delay - this->d_ref_ - dm;
      const double r = this->fit_[i].y - (this->line_.a + this->line_.b * this->x_of_(this->fit_[i].raw));
      sxx += this->w_[i] * dx * dx;
      sxd += this->w_[i] * dx * dd;
      sdd += this->w_[i] * dd * dd;
      srd += this->w_[i] * r * dd;
      srr += this->w_[i] * r * r;
    }
    // The part of the delays that the line does not explain: without it there is nothing to estimate.
    const double dd2 = sdd - sxd * sxd / sxx;
    if (!(dd2 > 0.0))
      return false;
    const double k = srd / dd2;
    double var = (srr - k * k * dd2) / double(n - 3);
    var = var > this->rho_ * this->rho_ ? var : this->rho_ * this->rho_;
    if (!(std::fabs(k) > student_t_9995(n - 3) * std::sqrt(var / dd2)))
      return false;
    this->asym_ = k < -MAX_ASYMMETRY ? -MAX_ASYMMETRY : k > MAX_ASYMMETRY ? MAX_ASYMMETRY : k;
    return true;
  }

  double x_of_(int64_t raw) const { return double(raw - this->fit_[this->n_ - 1].raw) * 1e-6; }

  // SPEC 3.3 over the fit samples first .. n-1, x in seconds from the newest.
  Line fit_from_(int first, double prior_slope_ppm) const {
    Line l;
    l.raw_ref = this->fit_[this->n_ - 1].raw;
    const int m = this->n_ - first;
    double sw = 0.0, swx = 0.0, swy = 0.0;
    for (int i = first; i < this->n_; i++) {
      const double x = this->x_of_(this->fit_[i].raw);
      sw += this->w_[i];
      swx += this->w_[i] * x;
      swy += this->w_[i] * this->adjusted_(this->fit_[i]);
    }
    const double xm = swx / sw, ym = swy / sw;
    double sxx = 0.0, sxy = 0.0;
    for (int i = first; i < this->n_; i++) {
      const double dx = this->x_of_(this->fit_[i].raw) - xm;
      sxx += this->w_[i] * dx * dx;
      sxy += this->w_[i] * dx * (this->adjusted_(this->fit_[i]) - ym);
    }
    // Three points spread over about a second at least.
    l.valid = m >= 3 && sxx / sw > 0.25;
    l.b = l.valid ? sxy / sxx : prior_slope_ppm;
    l.a = ym - l.b * xm;
    const double rho2 = this->rho_ * this->rho_;
    double var = rho2;
    if (m > 2) {
      double swr2 = 0.0;
      for (int i = first; i < this->n_; i++) {
        const double r = this->adjusted_(this->fit_[i]) - (l.a + l.b * this->x_of_(this->fit_[i].raw));
        swr2 += this->w_[i] * r * r;
      }
      var = swr2 / sw * double(m) / double(m - 2);
    }
    l.var = var > rho2 ? var : rho2;  // collinear points don't give zero
    if (l.valid) {
      l.sd_b = std::sqrt(l.var / (double(m) * sxx / sw));
      l.sd_a = std::sqrt(l.var / double(m) + (xm * l.sd_b) * (xm * l.sd_b));
    }
    return l;
  }

  // SPEC 3.4 steps 3-5: the signs of the residuals of the m fit samples and of up to m older ones (the trimmed part,
  // then the look-back store, newest first), in time order; true when they form too few runs.
  bool runs_reject_(int first) const {
    const int m = this->n_ - first;
    bool older[N * 2];
    int n_older = 0;
    for (int i = first - 1; i >= 0 && n_older < m; i--)
      older[n_older++] = this->residual_(this->fit_[i].raw, this->adjusted_(this->fit_[i])) > 0.0;
    for (int i = this->np_ - 1; i >= 0 && n_older < m; i--)
      older[n_older++] =
          this->residual_(this->past_[i].raw, this->adjusted_y(this->past_[i].y, this->past_[i].delay)) > 0.0;
    int n1 = 0, n2 = 0, runs = 0;
    bool prev = false;
    auto count = [&](bool positive) {
      if (positive) {
        n1++;
      } else {
        n2++;
      }
      if (runs == 0 || positive != prev)
        runs++;
      prev = positive;
    };
    for (int k = n_older - 1; k >= 0; k--)
      count(older[k]);
    for (int i = first; i < this->n_; i++)
      count(this->residual_(this->fit_[i].raw, this->adjusted_(this->fit_[i])) > 0.0);
    return runs_too_few(n1, n2, runs);
  }
  double residual_(int64_t raw, double y) const { return y - this->predict(raw); }

  // SPEC 3.6: the smallest root distance grown at the skew to the newest sample.
  void find_best_() {
    const int64_t newest = this->fit_[this->n_ - 1].raw;
    double best = INFINITY;
    for (int i = 0; i < this->n_; i++) {
      const Point &p = this->fit_[i];
      const double rd = p.root_delay / 2.0 + p.root_dispersion;
      const double grown = rd + this->skew_ * double(newest - p.raw) * 1e-6;
      if (!(grown >= best)) {
        best = grown;
        this->best_ = Best{p.raw, this->adjusted_(p), rd, p.root_delay, p.root_dispersion};
      }
    }
  }

  void retire_oldest_(int k) {
    for (int i = 0; i < k; i++) {
      if (this->np_ == N)
        this->remove_past_front_(1);
      this->past_[this->np_++] =
          Past{this->fit_[i].raw, this->fit_[i].y, this->fit_[i].delay, this->fit_[i].provisional};
    }
    this->remove_fit_front_(k);
  }
  void remove_fit_front_(int k) {
    if (k <= 0)
      return;
    for (int i = k; i < this->n_; i++) {
      this->fit_[i - k] = this->fit_[i];
      this->w_[i - k] = this->w_[i];
    }
    this->n_ -= k;
  }
  void remove_past_front_(int k) {
    if (k <= 0)
      return;
    for (int i = k; i < this->np_; i++)
      this->past_[i - k] = this->past_[i];
    this->np_ -= k;
  }
  // The look-back store holds at most as many samples as the fit window (SPEC 3.1).
  void limit_past_() { this->remove_past_front_(this->np_ - this->n_); }

  Point fit_[N]{};
  double w_[N]{};
  int n_{0};
  int cap_{N};
  Past past_[N]{};
  int np_{0};
  double rho_{1.0};
  double asym_{0.0};
  double d_ref_{0.0};
  Line line_{};
  double skew_{NO_SLOPE_SD_PPM};
  Best best_{};
  bool fitted_{false};
  uint32_t runs_drops_{0};
};

extern template class BasicRegression<16>;
extern template class BasicRegression<64>;

}  // namespace esphome::ntp::core
