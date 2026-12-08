// The PPS edges' raw stamps, from the GPIO ISR to the main loop (docs/dev/CONCURRENCY.md). The ISR never waits or
// drops: an undrained ring overwrites its oldest stamps (counted as overruns). The loop drains with interrupts
// masked on the ISR's core, so it never reads a half-written 64-bit slot.
#pragma once

#include <atomic>
#include <cstdint>

#include "esphome/components/ntp/thread_safety.h"

namespace esphome::gps_pps {

class PpsRing;

class PpsRingProducer {
 public:
  PpsRingProducer(const PpsRingProducer &) = delete;
  PpsRingProducer &operator=(const PpsRingProducer &) = delete;

  // From the ISR: always inlined, so it stays in the ISR's IRAM.
  inline void push(int64_t raw) __attribute__((always_inline));

 protected:
  PpsRingProducer() = default;
};

class PpsRingConsumer {
 public:
  PpsRingConsumer(const PpsRingConsumer &) = delete;
  PpsRingConsumer &operator=(const PpsRingConsumer &) = delete;

  inline bool empty() const;
  // The stamps since the last drain, oldest first, into out (room for N); their count. Those overwritten before
  // this drain got to them are added to *overruns. With the ISR kept out.
  inline uint32_t drain(int64_t *out, uint32_t *overruns) NTP_REQUIRES(ntp::irq_mask);

 protected:
  PpsRingConsumer() = default;
};

class PpsRing final : public PpsRingProducer, public PpsRingConsumer {
 public:
  static constexpr uint32_t N = 8;  // power of two; the loop drains it many times a second

  PpsRing() = default;
  PpsRingProducer &producer() { return *this; }
  PpsRingConsumer &consumer() { return *this; }

 private:
  friend class PpsRingProducer;
  friend class PpsRingConsumer;
  int64_t ring_[N]{};
  std::atomic<uint32_t> head_{0};
  uint32_t tail_{0};  // the consumer's
};

void PpsRingProducer::push(int64_t raw) {
  PpsRing &r = static_cast<PpsRing &>(*this);
  const uint32_t head = r.head_.load(std::memory_order_relaxed);
  r.ring_[head & (PpsRing::N - 1)] = raw;
  r.head_.store(head + 1, std::memory_order_release);
}

bool PpsRingConsumer::empty() const {
  const PpsRing &r = static_cast<const PpsRing &>(*this);
  return r.head_.load(std::memory_order_acquire) == r.tail_;
}

uint32_t PpsRingConsumer::drain(int64_t *out, uint32_t *overruns) {
  PpsRing &r = static_cast<PpsRing &>(*this);
  const uint32_t head = r.head_.load(std::memory_order_relaxed);
  if (head - r.tail_ > PpsRing::N) {
    *overruns += head - r.tail_ - PpsRing::N;
    r.tail_ = head - PpsRing::N;
  }
  const uint32_t n = head - r.tail_;
  for (uint32_t i = 0; i < n; i++)
    out[i] = r.ring_[(r.tail_ + i) & (PpsRing::N - 1)];
  r.tail_ = head;
  return n;
}

}  // namespace esphome::gps_pps
