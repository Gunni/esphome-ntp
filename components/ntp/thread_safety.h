// Clang's thread-safety analysis for the contexts this library runs in (docs/dev/CONCURRENCY.md):
//   main_loop  ESPHome's main loop, as a role.
//   lwip_core  lwIP's core lock: the raw API and the tcpip thread's callbacks (the main loop on the host; a no-op).
//   irq_mask   interrupts masked on the main loop's core, which keeps the GPIO ISR out (a no-op on the host).
// Attributes only: under GCC they expand to nothing, so none of this costs code or RAM.
#pragma once

#ifdef USE_ESP32
#include "esphome/core/helpers.h"  // LwIPLock, InterruptLock
#endif

#if defined(__clang__)
#define NTP_TSA_(x) __attribute__((x))
#else
#define NTP_TSA_(x)
#endif

#define NTP_CAPABILITY(x) NTP_TSA_(capability(x))
#define NTP_SCOPED_CAPABILITY NTP_TSA_(scoped_lockable)
#define NTP_GUARDED_BY(x) NTP_TSA_(guarded_by(x))
#define NTP_REQUIRES(...) NTP_TSA_(requires_capability(__VA_ARGS__))
#define NTP_ACQUIRE(...) NTP_TSA_(acquire_capability(__VA_ARGS__))
#define NTP_RELEASE(...) NTP_TSA_(release_capability(__VA_ARGS__))
#define NTP_ASSERT_CAPABILITY(x) NTP_TSA_(assert_capability(x))
// For the few places whose safety comes from ordering rather than a lock (set up before the other context can
// run); say why next to it.
#define NTP_NO_THREAD_SAFETY_ANALYSIS NTP_TSA_(no_thread_safety_analysis)

namespace esphome::ntp {

class NTP_CAPABILITY("role") Context {};
class NTP_CAPABILITY("mutex") Lock {};

inline Context main_loop;  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
inline Lock lwip_core;     // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
inline Lock irq_mask;      // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

// Entry points state where they run: ESPHome's setup() / loop() / update() and actions (main loop), lwIP's
// callbacks (they run with the core lock held).
inline void assert_main_loop() NTP_ASSERT_CAPABILITY(main_loop) {}
inline void assert_lwip_core() NTP_ASSERT_CAPABILITY(lwip_core) {}

// lwIP's core lock for a scope (ESPHome's LwIPLock, which is re-entrant), or nothing on the host.
class NTP_SCOPED_CAPABILITY CoreLock {
 public:
  CoreLock() NTP_ACQUIRE(lwip_core) {}
  ~CoreLock() NTP_RELEASE() {}
  CoreLock(const CoreLock &) = delete;
  CoreLock &operator=(const CoreLock &) = delete;

 private:
#ifdef USE_ESP32
  LwIPLock lock_;
#endif
};

// Interrupts masked on this core for a scope (ESPHome's InterruptLock), or nothing on the host.
class NTP_SCOPED_CAPABILITY IrqLock {
 public:
  IrqLock() NTP_ACQUIRE(irq_mask) {}
  ~IrqLock() NTP_RELEASE() {}
  IrqLock(const IrqLock &) = delete;
  IrqLock &operator=(const IrqLock &) = delete;

 private:
#ifdef USE_ESP32
  InterruptLock lock_;
#endif
};

}  // namespace esphome::ntp
