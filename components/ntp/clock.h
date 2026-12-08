// Clock interfaces shared by the client, gps_pps and consumers such as synced audio:
//  RawClock      the monotonic counter everything is measured against.
//  PreciseClock  raw <-> UTC, an error bound, and a generation that changes on every step (re-anchor then).
//  ModelClock    a PreciseClock over a published ModelSnapshot: lock-free from any task.
#pragma once

#include <cstdint>

#include "clock_model.h"
#include "seqlock.h"

namespace esphome::ntp::core {

class RawClock {
 public:
  virtual ~RawClock() = default;
  virtual int64_t raw_us() const = 0;
};

class PreciseClock {
 public:
  virtual ~PreciseClock() = default;
  virtual int64_t raw_now_us() const = 0;
  virtual int64_t raw_to_utc_us(int64_t raw_us) const = 0;
  virtual int64_t utc_to_raw_us(int64_t utc_us) const = 0;
  // Error bound at raw_us (µs), saturating.
  virtual uint32_t error_us(int64_t raw_us) const = 0;
  virtual uint32_t generation() const = 0;
  // True once the time has been set from a reference (it may still be in holdover: check error_us).
  virtual bool valid() const = 0;

  int64_t now_utc_us() const { return this->raw_to_utc_us(this->raw_now_us()); }
};

class ModelClock final : public PreciseClock {
 public:
  ModelClock(const SeqLock<ModelSnapshot> &model, const RawClock &raw) : model_(model), raw_(raw) {}
  int64_t raw_now_us() const override { return this->raw_.raw_us(); }
  int64_t raw_to_utc_us(int64_t raw_us) const override { return this->model_.load().raw_to_utc(raw_us).us; }
  int64_t utc_to_raw_us(int64_t utc_us) const override { return this->model_.load().utc_to_raw(UtcUs{utc_us}); }
  uint32_t error_us(int64_t raw_us) const override {
    double e = this->model_.load().error_us(raw_us);
    return e >= 4294967295.0 ? 0xFFFFFFFFu : uint32_t(e);
  }
  uint32_t generation() const override { return this->model_.load().generation; }
  bool valid() const override { return this->model_.load().valid != 0; }
  // One consistent snapshot, for callers that need several values from the same model version.
  ModelSnapshot snapshot() const { return this->model_.load(); }

 private:
  const SeqLock<ModelSnapshot> &model_;
  const RawClock &raw_;
};

}  // namespace esphome::ntp::core
