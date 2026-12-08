// Single-writer publication of a small trivially copyable value: one writing task, readers in any task, no mutex.
// Two copies, each with a sequence number; the writer only writes the copy that is not current, then switches.
// So a reader never spins on a stalled store (a plain seqlock can, forever, when the reader's task has the higher
// priority) and retries only when a whole store completed during its read. Atomic words only: no data race.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace esphome::ntp::core {

template<typename T> class SeqLock {
  static_assert(std::is_trivially_copyable<T>::value, "SeqLock needs a trivially copyable type");
  static constexpr size_t WORDS = (sizeof(T) + sizeof(uint32_t) - 1) / sizeof(uint32_t);

 public:
  SeqLock(const SeqLock &) = delete;
  SeqLock &operator=(const SeqLock &) = delete;

  // Any task. See the top of the file for why this ends.
  T load() const {
    uint32_t buf[WORDS];
    for (;;) {
      const Slot &slot = this->slots_[this->current_.load(std::memory_order_acquire)];
      const uint32_t s1 = slot.seq.load(std::memory_order_acquire);
      if (s1 & 1u)
        continue;  // this copy is being rewritten, so it is no longer the current one: look again
      for (size_t i = 0; i < WORDS; i++)
        buf[i] = slot.words[i].load(std::memory_order_acquire);  // keeps the re-check below after them
      if (slot.seq.load(std::memory_order_relaxed) == s1)
        break;
    }
    T out;
    std::memcpy(&out, buf, sizeof(T));
    return out;
  }

  // The number of stores so far (wraps).
  uint32_t sequence() const { return this->stores_.load(std::memory_order_acquire); }

 protected:
  SeqLock() : SeqLock(T{}) {}
  explicit SeqLock(const T &initial) {
    for (Slot &slot : this->slots_)
      write_words_(slot, initial, std::memory_order_relaxed);
  }

  // SeqLockWriter::store() in its two halves (separate only so that a test can stop between them): write the copy that
  // is not current, then make it the current one.
  void store_prepare_(const T &value) {
    Slot &slot = this->slots_[this->current_.load(std::memory_order_relaxed) ^ 1u];
    const uint32_t seq = slot.seq.load(std::memory_order_relaxed);
    slot.seq.store(seq + 1, std::memory_order_relaxed);
    // Release stores: a reader that sees any new word also sees the odd sequence number before it.
    write_words_(slot, value, std::memory_order_release);
    slot.seq.store(seq + 2, std::memory_order_release);
  }
  void store_commit_() {
    this->current_.store(this->current_.load(std::memory_order_relaxed) ^ 1u, std::memory_order_release);
    this->stores_.store(this->stores_.load(std::memory_order_relaxed) + 1, std::memory_order_release);
  }

 private:
  struct Slot {
    std::atomic<uint32_t> seq{0};
    std::atomic<uint32_t> words[WORDS];
  };
  static void write_words_(Slot &slot, const T &value, std::memory_order order) {
    uint32_t buf[WORDS] = {};
    std::memcpy(buf, &value, sizeof(T));
    for (size_t i = 0; i < WORDS; i++)
      slot.words[i].store(buf[i], order);
  }

  Slot slots_[2];
  std::atomic<uint32_t> current_{0};
  std::atomic<uint32_t> stores_{0};
};

template<typename T> class SeqLockWriter : public SeqLock<T> {
 public:
  SeqLockWriter() = default;
  explicit SeqLockWriter(const T &initial) : SeqLock<T>(initial) {}

  void store(const T &value) {
    this->store_prepare_(value);
    this->store_commit_();
  }
};

}  // namespace esphome::ntp::core
