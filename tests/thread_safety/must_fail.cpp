// Code that must not compile (a missing capability, the wrong end of a ring or of the seqlock, a time or unit where
// another belongs): tests/lint.py
// builds each CASE separately (clang++, -Wthread-safety -Werror) and expects it to fail with the text after its
// "expect:". CASE 0, the same code done right, must build.
// So the analysis is known to be on, and the contracts in components/ntp/thread_safety.h to hold.
#include <cstdint>

#include "esphome/components/gps_pps/pps_ring.h"
#include "esphome/components/ntp/clock_model.h"
#include "esphome/components/ntp/seqlock.h"
#include "esphome/components/ntp/spsc_ring.h"
#include "esphome/components/ntp/system_clock.h"
#include "esphome/components/ntp/thread_safety.h"
#include "esphome/components/ntp_server/server_core.h"

namespace ntp = esphome::ntp;
namespace srv = esphome::ntp_server::core;

namespace {
uint8_t req[48], out[48];
const srv::Address FROM = srv::Address::v4(0x0100007F, 40000);
}  // namespace

// The receive callback's shape: it runs with the core lock held.
void tcpip_callback(srv::Responder &r) {
  ntp::assert_lwip_core();
  r.handle(req, sizeof(req), 0, FROM, out);
  r.stamp_transmit(out, 0);
// CASE 2 expect: requires holding role 'main_loop'
#if CASE == 2
  r.publish(srv::SourceInfo{});  // the tcpip thread publishing what it reads
#endif
}

void main_loop_tick(srv::Responder &r) {
  ntp::assert_main_loop();
  r.publish(srv::SourceInfo{});
// CASE 1 expect: requires holding mutex 'lwip_core'
#if CASE == 1
  r.handle(req, sizeof(req), 0, FROM, out);  // a request handled outside the receive callback
#endif
// CASE 3 expect: requires holding mutex 'lwip_core'
#if CASE == 3
  ntp::system_note_step();  // the step count moved without the step, outside the core lock
#endif
  {
    ntp::CoreLock lock;
    ntp::system_note_step();
  }
}

// The two ends of the rings and the seqlock: each side gets only its end.
void handles(const ntp::core::SeqLock<ntp::core::ModelSnapshot> &model, ntp::SpscProducer<int, 8> &rx,
             esphome::gps_pps::PpsRingConsumer &pps) {
  ntp::core::ModelSnapshot s = model.load();
  (void) s;
  rx.push([](int &slot) { slot = 1; });
  int64_t stamps[esphome::gps_pps::PpsRing::N];
  uint32_t overruns = 0;
  {
    ntp::IrqLock lock;
    pps.drain(stamps, &overruns);
  }
// CASE 4 expect: requires holding mutex 'irq_mask'
#if CASE == 4
  pps.drain(stamps, &overruns);  // the PPS ring read while the ISR may rewrite a slot
#endif
// CASE 5 expect: no member named 'store'
#if CASE == 5
  const_cast<ntp::core::SeqLock<ntp::core::ModelSnapshot> &>(model).store(s);  // a reader writing
#endif
// CASE 6 expect: no member named 'pop'
#if CASE == 6
  int item;
  rx.pop(&item);  // the producer consuming
#endif
// CASE 7 expect: call to deleted constructor
#if CASE == 7
  ntp::SpscProducer<int, 8> second = rx;  // a second producer
  (void) second;
#endif
}

// The time bases and units (units.h).
void units(const ntp::core::ModelSnapshot &m, int64_t raw) {
  const ntp::core::UtcUs utc = m.raw_to_utc(raw);
  ntp::core::unix_ns_to_ntp(ntp::core::to_unix_ns(utc));
// CASE 8 expect: no viable conversion from 'int64_t'
#if CASE == 8
  m.utc_to_raw(raw);  // a raw time taken for UTC
#endif
// CASE 9 expect: to 'UnixNs'
#if CASE == 9
  ntp::core::unix_ns_to_ntp(utc);  // µs taken for ns
#endif
}

int main() {
  srv::Responder r;
  r.init(srv::ServerConfig{}, nullptr, nullptr);
  main_loop_tick(r);
  tcpip_callback(r);
  ntp::core::SeqLockWriter<ntp::core::ModelSnapshot> model;
  ntp::SpscRing<int, 8> rx;
  esphome::gps_pps::PpsRing pps;
  handles(model, rx.producer(), pps.consumer());
  units(model.load(), 0);
  return 0;
}
