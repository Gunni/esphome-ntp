// When the SPI flash was last written or erased (ESP32). Meanwhile ESP-IDF turns the flash cache off and the tcpip
// thread stalls, so a packet arriving then is stamped late (a sector erase is ~18 ms); the client and the server drop
// what it can have touched. The hook wraps the main flash chip's esp_flash_os_functions_t start / end. Not built
// with CONFIG_SPI_FLASH_AUTO_SUSPEND (nothing stalls) or an ESP-IDF before 5.5.6; the glue tests bring a fake.
#pragma once

#include <cstdint>

#ifdef USE_ESP32
#include "esp_flash.h"
#include "sdkconfig.h"
// ESP_FLASH_START_FLAG_NO_READ (ESP-IDF 5.5.6 and later) is what tells a write or erase from a read; an older
// ESP-IDF calls `start` the same way for both, so there the hook is not built and nothing is dropped.
#if defined(ESP_FLASH_START_FLAG_NO_READ) && \
    (!defined(CONFIG_SPI_FLASH_AUTO_SUSPEND) || defined(CONFIG_SPI_FLASH_DISABLE_SCHEDULER_IN_SUSPEND))
#define NTP_WATCH_FLASH_OPS
#endif
#elif defined(NTP_TEST_TRANSPORT)
#define NTP_WATCH_FLASH_OPS
#endif

#ifdef NTP_WATCH_FLASH_OPS
namespace esphome::ntp {

// Starts noting the main flash's writes and erases (main loop, setup(); a second call does nothing).
void watch_flash_ops();

// The raw clock (µs) when the last write or erase of the main flash ended; INT64_MIN: none yet, INT64_MAX: one is
// ending right now. From any task.
int64_t last_flash_op_end_us();

}  // namespace esphome::ntp
#endif
