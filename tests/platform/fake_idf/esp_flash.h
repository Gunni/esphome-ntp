// The part of the SPI flash driver interface of ESP-IDF that flash_ops.cpp hooks, for the host test.
#pragma once

#include <cstddef>
#include <cstdint>

using esp_err_t = int;
constexpr esp_err_t ESP_OK = 0;
constexpr esp_err_t ESP_FAIL = -1;

// A macro, as in ESP-IDF 5.5.6 and later: flash_ops.h tests it with #if defined().
#define ESP_FLASH_START_FLAG_NO_READ 0x1

struct esp_flash_os_functions_t {
  esp_err_t (*start)(void *arg, uint32_t flags);
  esp_err_t (*end)(void *arg);
  esp_err_t (*region_protected)(void *arg, uint32_t start_addr, uint32_t size, bool *out_protected);
  esp_err_t (*delay_us)(void *arg, uint32_t us);
  void *(*get_temp_buffer)(void *arg, size_t request_size, size_t *out_size);
  void (*release_temp_buffer)(void *arg, void *temp_buf);
  esp_err_t (*check_yield)(void *arg, uint32_t chip_status, uint32_t *out_request);
  esp_err_t (*yield)(void *arg, uint32_t *out_status);
  int64_t (*get_system_time)(void *arg);
  uint32_t (*set_flash_op_status)(uint32_t op_status);
};

struct esp_flash_t {
  const esp_flash_os_functions_t *os_func;
  void *os_func_data;
};

extern esp_flash_t *esp_flash_default_chip;
