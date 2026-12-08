#include "flash_ops.h"

#if defined(USE_ESP32) && defined(NTP_WATCH_FLASH_OPS)

#include <atomic>

#include "esp_attr.h"
#include "esp_flash.h"
#include "esp_timer.h"

namespace esphome::ntp {

namespace {

// ESP-IDF calls `start` and `end` with the cache off, so they are in IRAM and touch only DRAM: nothing here is
// const (that would be in flash), and the atomics are plain 32-bit loads and stores.
const esp_flash_os_functions_t *idf_funcs = nullptr;  // the driver's table, which ours calls
esp_flash_os_functions_t watched_funcs;               // its copy, with our start and end
bool writing = false;                                 // the operation between start and end writes or erases

// The end of the last write or erase: a 64-bit time in two words, and a count that is odd while they are written.
// One writer at a time (the driver runs one operation on the chip at a time: `end` is still inside it); a reader
// never waits for it, a half-written time reads as "now".
std::atomic<uint32_t> end_seq{0};
std::atomic<uint32_t> end_lo{0};
std::atomic<uint32_t> end_hi{0x80000000u};  // INT64_MIN: none yet

esp_err_t IRAM_ATTR watched_start(void *arg, uint32_t flags) {
  const esp_err_t err = idf_funcs->start(arg, flags);
  if (err == ESP_OK)
    writing = (flags & ESP_FLASH_START_FLAG_NO_READ) != 0;
  return err;
}

// Before the driver's `end` turns the cache back on: whoever was held up runs after this store.
esp_err_t IRAM_ATTR watched_end(void *arg) {
  if (writing) {
    const uint64_t now = uint64_t(esp_timer_get_time());
    const uint32_t seq = end_seq.load(std::memory_order_relaxed);
    end_seq.store(seq + 1, std::memory_order_release);
    end_lo.store(uint32_t(now), std::memory_order_release);
    end_hi.store(uint32_t(now >> 32), std::memory_order_release);
    end_seq.store(seq + 2, std::memory_order_release);
  }
  return idf_funcs->end(arg);
}

}  // namespace

void watch_flash_ops() {
  esp_flash_t *chip = esp_flash_default_chip;
  if (idf_funcs != nullptr || chip == nullptr || chip->os_func == nullptr || chip->os_func->start == nullptr ||
      chip->os_func->end == nullptr)
    return;
  // An operation another task has between its start and end right now ends through our `end` with `writing`
  // unset: that one is not noted.
  watched_funcs = *chip->os_func;
  idf_funcs = chip->os_func;
  watched_funcs.start = watched_start;
  watched_funcs.end = watched_end;
  // Release: a flash operation on the other core that sees the new table must also see idf_funcs and the copy.
  __atomic_store_n(&chip->os_func, &watched_funcs, __ATOMIC_RELEASE);
}

int64_t last_flash_op_end_us() {
  const uint32_t seq = end_seq.load(std::memory_order_acquire);
  const uint32_t lo = end_lo.load(std::memory_order_acquire);
  const uint32_t hi = end_hi.load(std::memory_order_acquire);
  if ((seq & 1) != 0 || end_seq.load(std::memory_order_acquire) != seq)
    return INT64_MAX;
  return int64_t((uint64_t(hi) << 32) | lo);
}

}  // namespace esphome::ntp

#endif  // USE_ESP32 && NTP_WATCH_FLASH_OPS
