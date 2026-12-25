// The flash hook (components/ntp/flash_ops.cpp) against a fake of the flash driver table of ESP-IDF: it notes when a
// write or erase ended, not a read, takes the time before the driver turns the cache back on, installs once and
// passes everything through to the driver. The hook keeps its state for the life of the process. Every case sets up
// what it needs and compares against what it finds, so one case runs alone with --test-filter. Only the two cases
// about an absent or incomplete chip need a program that has not installed the hook yet, so they only mean something
// when no other case ran before them.
#include <atomic>
#include <chrono>
#include <climits>
#include <cstdint>
#include <mutex>
#include <thread>

#include "../core/mini_test.h"
#include "esp_flash.h"
#include "flash_ops.h"

using esphome::ntp::last_flash_op_end_us;
using esphome::ntp::watch_flash_ops;

esp_flash_t *esp_flash_default_chip = nullptr;

namespace {

int64_t g_now = 0;               // the fake esp_timer
std::atomic<int64_t> g_step{0};  // added to g_now by every esp_timer_get_time() call (the threaded case)
std::mutex g_time_mutex;

// What the fake driver saw.
struct Driver {
  int starts{0};
  int ends{0};
  void *start_arg{nullptr};
  void *end_arg{nullptr};
  uint32_t flags{0};
  int64_t end_seen{0};  // what last_flash_op_end_us() said when the driver end ran
  esp_err_t start_result{ESP_OK};
};
Driver g_driver;
int g_token;

esp_err_t driver_start(void *arg, uint32_t flags) {
  g_driver.starts++;
  g_driver.start_arg = arg;
  g_driver.flags = flags;
  return g_driver.start_result;
}

esp_err_t driver_end(void *arg) {
  g_driver.ends++;
  g_driver.end_arg = arg;
  g_driver.end_seen = last_flash_op_end_us();
  return ESP_OK;
}

// The other members of the table are only copied by the hook: each one is a separate function here, so a copy
// that takes the wrong member shows.
esp_err_t driver_region_protected(void *, uint32_t, uint32_t, bool *) { return ESP_OK; }
esp_err_t driver_delay_us(void *, uint32_t) { return ESP_OK; }
void *driver_get_temp_buffer(void *, size_t, size_t *) { return nullptr; }
void driver_release_temp_buffer(void *, void *) {}
esp_err_t driver_check_yield(void *, uint32_t, uint32_t *) { return ESP_OK; }
esp_err_t driver_yield(void *, uint32_t *) { return ESP_OK; }
int64_t driver_get_system_time(void *) { return 0; }
uint32_t driver_set_flash_op_status(uint32_t) { return 0; }

const esp_flash_os_functions_t g_table{driver_start,
                                       driver_end,
                                       driver_region_protected,
                                       driver_delay_us,
                                       driver_get_temp_buffer,
                                       driver_release_temp_buffer,
                                       driver_check_yield,
                                       driver_yield,
                                       driver_get_system_time,
                                       driver_set_flash_op_status};
esp_flash_t g_chip{&g_table, &g_token};

// The state of the fake: what the driver saw, the clock and the step of the clock. The hook is not touched.
void reset() {
  g_driver = Driver{};
  g_now = 0;
  g_step = 0;
}

// The hook on the chip of the fake (it installs the first time only).
void install() {
  esp_flash_default_chip = &g_chip;
  watch_flash_ops();
  reset();
}

// One operation the way the driver runs it: through the table of the chip as it is now. A start that fails is not
// followed by an end: ESP-IDF returns the error at once.
esp_err_t run_op(uint32_t flags) {
  const esp_err_t err = g_chip.os_func->start(g_chip.os_func_data, flags);
  if (err == ESP_OK)
    g_chip.os_func->end(g_chip.os_func_data);
  return err;
}

}  // namespace

int64_t esp_timer_get_time() {
  const std::lock_guard<std::mutex> lock(g_time_mutex);
  g_now += g_step.load();
  return g_now;
}

TEST_CASE("flash_ops: no operation has been seen: the time reads as none") {
  CHECK(last_flash_op_end_us() == INT64_MIN);
}

TEST_CASE("flash_ops: no chip, or a chip without start and end: nothing is installed") {
  watch_flash_ops();  // esp_flash_default_chip is null
  CHECK(last_flash_op_end_us() == INT64_MIN);
  esp_flash_os_functions_t half{};
  half.start = driver_start;
  esp_flash_t chip{&half, nullptr};
  esp_flash_default_chip = &chip;
  watch_flash_ops();
  CHECK(chip.os_func == &half);
  half = {};
  half.end = driver_end;
  watch_flash_ops();
  CHECK(chip.os_func == &half);
  esp_flash_t bare{nullptr, nullptr};
  esp_flash_default_chip = &bare;
  watch_flash_ops();
  CHECK(bare.os_func == nullptr);
}

TEST_CASE("flash_ops: the table is replaced once; the driver is called with the argument and the flags it was given") {
  install();
  const esp_flash_os_functions_t *installed = g_chip.os_func;
  CHECK(installed != &g_table);
  CHECK(g_table.start == driver_start && g_table.end == driver_end);  // the table of the driver is left alone
  CHECK(installed->start != driver_start && installed->end != driver_end);
  CHECK(installed->region_protected == driver_region_protected);
  CHECK(installed->delay_us == driver_delay_us);
  CHECK(installed->get_temp_buffer == driver_get_temp_buffer);
  CHECK(installed->release_temp_buffer == driver_release_temp_buffer);
  CHECK(installed->check_yield == driver_check_yield);
  CHECK(installed->yield == driver_yield);
  CHECK(installed->get_system_time == driver_get_system_time);
  CHECK(installed->set_flash_op_status == driver_set_flash_op_status);
  watch_flash_ops();
  CHECK(g_chip.os_func == installed);
  CHECK(run_op(0x10) == ESP_OK);
  CHECK(g_driver.starts == 1 && g_driver.ends == 1);  // once each: the second call did not wrap the wrapper
  CHECK(g_driver.start_arg == &g_token && g_driver.end_arg == &g_token);
  CHECK(g_driver.flags == 0x10u);
}

TEST_CASE("flash_ops: a read is not noted") {
  install();
  g_now = 1000;
  const int64_t before = last_flash_op_end_us();
  CHECK(run_op(0) == ESP_OK);
  CHECK(last_flash_op_end_us() == before);
}

TEST_CASE("flash_ops: a write is noted at its end, before the driver turns the cache back on") {
  install();
  g_now = 5000;
  CHECK(run_op(ESP_FLASH_START_FLAG_NO_READ) == ESP_OK);
  CHECK(last_flash_op_end_us() == 5000);
  CHECK(g_driver.end_seen == 5000);  // already stored when the driver end ran
  CHECK(g_driver.flags == ESP_FLASH_START_FLAG_NO_READ);
}

TEST_CASE("flash_ops: a read after a write leaves the time of the write") {
  install();
  g_now = 5000;
  run_op(ESP_FLASH_START_FLAG_NO_READ);
  g_now = 9000;
  CHECK(run_op(0) == ESP_OK);
  CHECK(last_flash_op_end_us() == 5000);
}

TEST_CASE("flash_ops: a time past 32 bits comes back whole") {
  install();
  g_now = (int64_t(7) << 32) + 123456;
  run_op(ESP_FLASH_START_FLAG_NO_READ);
  CHECK(last_flash_op_end_us() == (int64_t(7) << 32) + 123456);
}

TEST_CASE("flash_ops: a start error of the driver is passed on, and the driver end is not called") {
  install();
  g_now = 4000;
  run_op(ESP_FLASH_START_FLAG_NO_READ);
  const int64_t noted = last_flash_op_end_us();
  reset();
  g_now = 6000;
  g_driver.start_result = ESP_FAIL;
  CHECK(run_op(ESP_FLASH_START_FLAG_NO_READ) == ESP_FAIL);
  CHECK(g_driver.starts == 1 && g_driver.ends == 0);
  CHECK(last_flash_op_end_us() == noted);  // the failed write is not noted
  g_driver.start_result = ESP_OK;
  CHECK(run_op(0) == ESP_OK);  // a read after it is not taken for a write
  CHECK(last_flash_op_end_us() == noted);
}

// Three tasks write (one at a time, as the driver does), one reads without waiting. Every time handed out has the
// same value in both 32-bit halves (a step of 2^32 + 1), so a read that mixes two writes shows. A read is either
// "one is ending now" or such a time, and times never go back. The writers go on until the reader has met the
// marker of a write in progress several times, so the reads overlap writes in every run that passes. It reads two
// million times as well, or for 20 s on a slow machine: a write between the first and the last load of one read is
// rare.
TEST_CASE("flash_ops: reads during writes from three tasks see a whole time or the ending-now marker") {
  install();
  g_now = 0;
  run_op(ESP_FLASH_START_FLAG_NO_READ);  // a time with equal halves to start from
  g_step = (int64_t(1) << 32) + 1;
  std::mutex driver_lock;
  std::atomic<bool> stop{false};
  std::atomic<int> bad{0};
  std::atomic<int> overlapped{0};
  std::thread reader([&] {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    int64_t last = INT64_MIN;
    int reads = 0;
    while ((overlapped < 10 || reads < 2000000) && std::chrono::steady_clock::now() < deadline) {
      const int64_t t = last_flash_op_end_us();
      reads++;
      if (t == INT64_MAX) {
        overlapped++;
        continue;
      }
      if (t != INT64_MIN && (t >> 32) != (t & 0xffffffff))
        bad++;
      if (t < last)
        bad++;
      last = t;
    }
    stop = true;
  });
  std::thread writers[3];
  for (auto &w : writers) {
    w = std::thread([&] {
      while (!stop.load()) {
        const std::lock_guard<std::mutex> lock(driver_lock);
        run_op(ESP_FLASH_START_FLAG_NO_READ);
      }
    });
  }
  for (auto &w : writers)
    w.join();
  reader.join();
  g_step = 0;
  CHECK(bad == 0);
  CHECK(overlapped >= 10);
  const int64_t last = last_flash_op_end_us();
  CHECK(last != INT64_MAX && (last >> 32) == (last & 0xffffffff));
}
