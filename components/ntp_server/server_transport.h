// UDP transport of the NTP responder. It answers in the receive context (raw lwIP on ESP-IDF; on the host a polled
// socket with kernel stamps), so both stamps sit next to the packet; see ntp/transport.h.
#pragma once

#include <cstdint>

#include "esphome/components/ntp/ip_address.h"
#include "esphome/core/defines.h"  // USE_OTA_STATE_LISTENER: the class is the same in every file that includes it
#include "server_core.h"

#ifdef USE_OTA_STATE_LISTENER
#include <atomic>

#include "esphome/components/ntp/thread_safety.h"
#endif

namespace esphome::ntp_server {

class ServerTransport {
 public:
  virtual ~ServerTransport() = default;
  virtual bool open(uint16_t port, core::Responder *responder) = 0;
  virtual void close() = 0;
  virtual void poll() {}

#ifdef USE_OTA_STATE_LISTENER
  // While paused (an OTA runs), requests are dropped before the responder sees them: the clients see silence.
  void set_paused(bool paused) NTP_REQUIRES(ntp::main_loop) { this->paused_.store(paused, std::memory_order_relaxed); }
  bool paused() const { return this->paused_.load(std::memory_order_relaxed); }

 private:
  std::atomic<bool> paused_{false};  // main loop -> receive context; nothing else rides on it
#endif
};

ServerTransport *make_server_transport();

}  // namespace esphome::ntp_server
