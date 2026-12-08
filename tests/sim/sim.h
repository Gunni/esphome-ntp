// Deterministic simulator for the NTP client core: virtual time, a drifting local oscillator, simulated servers
// and network paths. Hours of virtual time run in well under a second. Nothing here touches a real clock or the
// network.
#pragma once

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "../../components/ntp/client_core.h"

namespace sim {

using namespace esphome::ntp::core;

// xorshift128+ seeded with splitmix64: portable and reproducible (std distributions differ between libraries).
class Rng final : public RandomSource {
 public:
  explicit Rng(uint64_t seed);
  uint64_t next64();
  uint32_t next_u32() override { return uint32_t(this->next64() >> 32); }
  double uniform() { return double(this->next64() >> 11) * (1.0 / 9007199254740992.0); }
  double uniform(double a, double b) { return a + (b - a) * this->uniform(); }
  double normal();
  double exponential(double mean) { return -mean * std::log(1.0 - this->uniform()); }
  bool chance(double p) { return this->uniform() < p; }

 private:
  uint64_t s0_, s1_;
};

// The local crystal: raw advances at (1 + f) against true time, f = base + temperature swing + random walk.
struct OscillatorConfig {
  double freq_ppm{20.0};
  double temp_amp_ppm{0.5};  // sine, e.g. the room/device warming up and cooling down
  double temp_period_s{4 * 3600.0};
  double walk_ppm_per_sqrt_s{0.0005};  // random walk of the frequency
  int64_t raw_at_start_us{5000000};    // esp_timer when the client starts (5 s after boot)
};

class Oscillator {
 public:
  Oscillator(const OscillatorConfig &cfg, Rng &rng) : cfg_(cfg), rng_(rng), raw_seg_(double(cfg.raw_at_start_us)) {
    this->f_seg_ = this->freq_at_(0.0);
  }
  // Raw µs at true µs t (t never goes backwards between calls).
  double raw_at(int64_t t);
  double freq_ppm() const { return this->f_seg_ * 1e6; }

 private:
  double freq_at_(double t_s);
  OscillatorConfig cfg_;
  Rng &rng_;
  int64_t t_seg_{0};
  double raw_seg_;
  double f_seg_{0.0};
  double walk_{0.0};
};

// One direction of a network path, in µs.
struct PathConfig {
  double base_us{100.0};
  double jitter_sd_us{15.0};        // normal jitter (Ethernet)
  double lognormal_median_us{0.0};  // > 0: add a lognormal queueing delay (Wi-Fi)
  double lognormal_sigma{0.8};
  double spike_prob{0.0};
  double spike_min_us{10000.0};
  double spike_max_us{100000.0};
  double forward_extra_us{0.0};  // asymmetry: added to client -> server only
  double cap_us{100000.0};
  double loss{0.0};
  double stamp_noise_mean_us{10.0};  // exponential: stamping late on the client (tcpip task, ISR latency)
};

PathConfig ethernet_path();
PathConfig wifi_path();

struct ServerConfig {
  std::string name{"server"};
  double bias_us{0.0};  // the server's error against true UTC
  double noise_sd_us{2.0};
  uint8_t stratum{2};
  double proc_us{30.0};  // t3 - t2
  PathConfig path{ethernet_path()};
  double down_from_s{-1.0};  // stops answering (and stays down until down_until_s, < 0: for good)
  double down_until_s{-1.0};
  double kod_rate_at_s{-1.0};  // answers one request with KoD RATE at this time
  double kod_deny_at_s{-1.0};  // ... with KoD DENY
  bool prefer{false};
};

// The client's link holding everything back for a while (a Wi-Fi link that stalls for seconds): a request
// sent during a stall leaves when it ends (its transmit stamp is taken when it was handed over), and a reply
// that arrives during one is delivered, and stamped, when it ends. So the delay is real and all on one side.
struct LinkStalls {
  double mean_gap_s{0.0};  // > 0: stalls come this far apart on average (exponential)
  double min_s{0.5};       // each lasts a uniform min_s..max_s
  double max_s{4.0};
  double until_s{-1.0};  // >= 0: none starts after this
};

struct Scenario {
  std::string name;
  std::string description;
  OscillatorConfig osc{};
  std::vector<ServerConfig> servers;
  LinkStalls stalls{};
  double duration_s{6 * 3600.0};
  double initial_guess_error_s{-3 * 86400.0};  // build time vs the true time at start
  double settle_s{900.0};                      // steady-state statistics start here
  double disturb_at_s{-1.0};                   // steady-state statistics end here (e.g. holdover start)
  ClientConfig client{};
  SourceConfig source{};
  uint64_t seed{1};
};

struct TickRecord {
  double t_s;
  double err_us;    // model - true UTC
  double bound_us;  // the model's error bound
  SyncState state;
  uint32_t generation;
  int updates;
  int selected;
  double jitter_us;
  int8_t poll;
};

struct Result {
  std::vector<TickRecord> ticks;
  int steps{0};
  int steps_after_limit{0};
  bool monotonic{true};
  uint32_t requests{0};
  uint32_t replies{0};
  uint32_t spikes{0};
  std::vector<int> ever_selected_after_settle;  // per server: count of ticks it was selected after settle
  std::vector<uint32_t> sent_per_server;
  std::vector<int8_t> final_poll;
  std::vector<int8_t> poll_at_rate;      // per server: its poll when its KoD RATE came (-1: no RATE seen)
  std::vector<double> gap_after_rate_s;  // per server: raw seconds from the RATE's arrival to the next poll (-1: none)
  std::vector<int> polls_after_deny;     // per server: requests sent after its DENY arrived (-1: no DENY seen)
  // When the first server had given its third sample: from then on it is selectable (Source::MIN_SAMPLES), and
  // a selection may take it, unless another server is one poll short of that. -1: never.
  double selectable_s{-1.0};
};

Result run(const Scenario &sc, bool verbose);

}  // namespace sim
