// A simulated GPS module + PPS wire + ESP32 crystal, for the gps_pps unit tests.
//
// True time t is µs since the start; UTC(t) = utc_base_s * 1e6 + t. The raw clock runs at (1 + freq) against it.
// Each second k the module raises PPS at t = k s (captured with gaussian jitter, sometimes a spike) and sends
// its NMEA time for second k either after the edge (AFTER_PULSE, the default) or before it. Scenario knobs
// change what each second does: drop the pulse, add a glitch edge, no fix, a wrong NMEA second, silence...
#pragma once

#include <cmath>
#include <cstdint>
#include <functional>

#include "pps_clock.h"
#include "../core/test_util.h"

namespace gps_sim {

using namespace esphome::gps_pps::core;

inline NmeaTime nmea_from_unix(int64_t s) {
  // civil_from_days (Howard Hinnant)
  int64_t z = s / 86400;
  int64_t sod = s % 86400;
  z += 719468;
  const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  const unsigned doe = unsigned(z - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const int64_t y = int64_t(yoe) + era * 400;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  const unsigned d = doy - (153 * mp + 2) / 5 + 1;
  const unsigned m = mp < 10 ? mp + 3 : mp - 9;
  NmeaTime t;
  t.time_valid = t.date_valid = t.fix = true;
  t.year = uint16_t(y + (m <= 2 ? 1 : 0));
  t.month = uint8_t(m);
  t.day = uint8_t(d);
  t.hour = uint8_t(sod / 3600);
  t.minute = uint8_t(sod / 60 % 60);
  t.second = uint8_t(sod % 60);
  t.satellites = 9;
  return t;
}

// What happens in second k (defaults: a clean second).
struct Second {
  bool pulse{true};
  bool glitch{false};  // an extra edge 300 ms after the real one
  bool nmea{true};
  bool fix{true};
  int64_t nmea_offset_s{0};  // the module says k + this
  bool duplicate{true};      // a second sentence (GGA after RMC) for the same second
  bool spike{false};         // this edge's capture is 200 µs late (flash cache disabled, say)
};

struct Sim {
  int64_t utc_base_s{1795780800};  // 2026-11-27 12:00:00 UTC
  double freq{20e-6};
  int64_t raw0{5000000};  // raw at t = 0 (the node booted 5 s before)
  double jitter_us{2.0};
  NmeaOrder order{NmeaOrder::NMEA_ORDER_AFTER_PULSE};
  test_util::TestRng rng{12345};
  std::function<void(int64_t k, Second &)> script;

  // Stats over the seconds where measure(k) is true.
  double max_abs_err{0.0};
  int measured{0};

  int64_t raw_at(double t_us) const { return raw0 + int64_t(std::floor(t_us * (1.0 + freq))); }
  int64_t true_utc_us(double t_us) const { return utc_base_s * 1000000 + int64_t(t_us); }
  // Model error against the truth at true time t (µs).
  double err_at(const PpsClock &c, double t_us) const {
    return c.model().utc_minus(this->raw_at(t_us), esphome::ntp::core::UtcUs{this->true_utc_us(t_us)});
  }

  // Run seconds [from, to). measure_from: start recording |error| (after each tick, while synced).
  void run(PpsClock &c, int64_t from, int64_t to, int64_t measure_from = INT64_MAX) {
    for (int64_t k = from; k < to; k++) {
      Second s;
      if (this->script)
        this->script(k, s);
      const double t = double(k) * 1e6;
      NmeaTime nt = nmea_from_unix(this->utc_base_s + k + s.nmea_offset_s);
      nt.fix = s.fix;
      const double lat_ms = 60.0 + double(this->rng.next_u32() % 300);
      if (s.nmea && this->order == NmeaOrder::NMEA_ORDER_BEFORE_PULSE) {
        c.on_nmea(this->raw_at(t - 1e3 * (1000.0 - lat_ms - 200.0)), nt);
      }
      if (s.pulse) {
        double cap = this->jitter_us * this->rng.normal() + (s.spike ? 200.0 : 0.0);
        c.on_pulse(this->raw_at(t + cap));
      }
      if (s.glitch)
        c.on_pulse(this->raw_at(t + 300e3));
      if (s.nmea && this->order == NmeaOrder::NMEA_ORDER_AFTER_PULSE) {
        c.on_nmea(this->raw_at(t + lat_ms * 1e3), nt);
        if (s.duplicate)
          c.on_nmea(this->raw_at(t + lat_ms * 1e3 + 20e3), nt);
      }
      const double t_tick = t + 900e3;
      c.tick(this->raw_at(t_tick));
      if (k >= measure_from && c.synced()) {
        double e = std::fabs(this->err_at(c, t_tick));
        if (e > this->max_abs_err)
          this->max_abs_err = e;
        this->measured++;
      }
    }
  }
};

inline PpsClockConfig default_config(NmeaOrder order = NmeaOrder::NMEA_ORDER_AFTER_PULSE) {
  PpsClockConfig cfg;
  cfg.labeler.order = order;
  cfg.labeler.min_unix_s = 1793188800;  // built 2026-10-28, a month before the sim's time
  return cfg;
}

// A clock booted at the sim's raw0 with the time off by `boot_error_s` (as from the build time).
inline void boot(PpsClock &c, const Sim &sim, const PpsClockConfig &cfg, double boot_error_s = -86400.0 * 3) {
  c.init(cfg, sim.raw0, esphome::ntp::core::UtcUs{sim.utc_base_s * 1000000 + int64_t(boot_error_s * 1e6)});
}

}  // namespace gps_sim
