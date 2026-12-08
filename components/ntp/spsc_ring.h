// A lock-free single-producer / single-consumer ring of N items (docs/dev/CONCURRENCY.md): the client transport's
// packets from the tcpip thread to the main loop. A full ring drops the new item and counts it. The two ends are two
// types, SpscProducer and SpscConsumer: each side gets only its end.
#pragma once

#include <atomic>
#include <cstdint>

namespace esphome::ntp {

template<typename T, uint8_t N> class SpscRing;

template<typename T, uint8_t N> class SpscProducer {
 public:
  SpscProducer(const SpscProducer &) = delete;
  SpscProducer &operator=(const SpscProducer &) = delete;

  // Fills the next free slot in place (fill(T &)) and hands it to the consumer. False when the ring is full: the
  // item is dropped and counted, and fill isn't called.
  template<typename Fill> bool push(Fill fill) {
    SpscRing<T, N> &r = this->ring_();
    const uint8_t head = r.head_.load(std::memory_order_relaxed);
    if (uint8_t(head - r.tail_.load(std::memory_order_acquire)) >= N) {
      r.dropped_.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    fill(r.slots_[head % N]);
    r.head_.store(uint8_t(head + 1), std::memory_order_release);
    return true;
  }

 protected:
  SpscProducer() = default;

 private:
  SpscRing<T, N> &ring_() { return static_cast<SpscRing<T, N> &>(*this); }
};

template<typename T, uint8_t N> class SpscConsumer {
 public:
  SpscConsumer(const SpscConsumer &) = delete;
  SpscConsumer &operator=(const SpscConsumer &) = delete;

  bool pop(T *out) {
    SpscRing<T, N> &r = this->ring_();
    const uint8_t tail = r.tail_.load(std::memory_order_relaxed);
    if (tail == r.head_.load(std::memory_order_acquire))
      return false;
    *out = r.slots_[tail % N];
    r.tail_.store(uint8_t(tail + 1), std::memory_order_release);
    return true;
  }
  // Items the producer had no room for, so far (wraps).
  uint32_t dropped() const { return this->ring_().dropped_.load(std::memory_order_relaxed); }

 protected:
  SpscConsumer() = default;

 private:
  SpscRing<T, N> &ring_() { return static_cast<SpscRing<T, N> &>(*this); }
  const SpscRing<T, N> &ring_() const { return static_cast<const SpscRing<T, N> &>(*this); }
};

template<typename T, uint8_t N> class SpscRing final : public SpscProducer<T, N>, public SpscConsumer<T, N> {
  static_assert(N > 0 && 256 % N == 0, "the 8-bit indices wrap: N must divide 256");

 public:
  SpscRing() = default;
  SpscProducer<T, N> &producer() { return *this; }
  SpscConsumer<T, N> &consumer() { return *this; }

 private:
  friend class SpscProducer<T, N>;
  friend class SpscConsumer<T, N>;
  T slots_[N]{};
  std::atomic<uint8_t> head_{0};
  std::atomic<uint8_t> tail_{0};
  std::atomic<uint32_t> dropped_{0};
};

}  // namespace esphome::ntp
