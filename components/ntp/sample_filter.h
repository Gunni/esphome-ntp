// The two sample filters (own designs): the NTP median filter (SPEC 2.5) and the reference-clock filter (SPEC 4).
// Both hold samples in increasing raw order and make one sample of them, detrended at the model's frequency.
#pragma once

#include <cstdint>

#include "sample.h"

namespace esphome::ntp::core {

// The longest NTP median filter (time.py keeps a copy of this limit).
constexpr int MAX_NTP_FILTER = 16;

template<int N> class BasicSampleFilter {
 public:
  static constexpr int MAX_SAMPLES = N;

  // How many samples it keeps (the newest), 1 .. N.
  void set_capacity(int cap) { this->cap_ = cap < 1 ? 1 : cap > N ? N : cap; }
  // False when s is not later than the newest held sample (SPEC 2.5 step 5): it is not taken.
  bool add(const Sample &s) {
    if (this->n_ > 0 && s.raw <= this->s_[this->n_ - 1].raw)
      return false;
    if (this->n_ == this->cap_) {
      for (int i = 1; i < this->n_; i++)
        this->s_[i - 1] = this->s_[i];
      this->n_--;
    }
    this->s_[this->n_++] = s;
    return true;
  }
  int size() const { return this->n_; }
  void clear() { this->n_ = 0; }
  void shift(double us) {
    for (int i = 0; i < this->n_; i++)
      this->s_[i].y_us += us;
  }
  const Sample *samples() const { return this->s_; }

 private:
  Sample s_[N]{};
  int n_{0};
  int cap_{N};
};

using SampleFilter = BasicSampleFilter<64>;
using NtpFilter = BasicSampleFilter<MAX_NTP_FILTER>;

// SPEC 2.5 steps 1-4: the median sample of s[0 .. n-1] (n >= 1, increasing raw), detrended at freq (dimensionless).
Sample median_sample(const Sample *s, int n, double freq);
// SPEC 4: the 20 % trimmed mean of s[0 .. n-1] with the Tukey-McLaughlin standard error (rho with fewer than 2
// samples). Delay, root delay, stratum and reference ID are left 0 (the caller's).
Sample trimmed_mean_sample(const Sample *s, int n, double freq, double rho_us);

}  // namespace esphome::ntp::core
