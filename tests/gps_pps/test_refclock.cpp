// gps_pps as a reference clock of the ntp client: the real PpsClock (simulated GPS module and crystal) and the
// real ClientCore with simulated servers, selected together with the servers.
#include <cmath>
#include <memory>

#include "../core/mini_test.h"
#include "esphome/components/ntp/client_core.h"
#include "gps_sim.h"

using namespace esphome::gps_pps::core;
using gps_sim::Second;
using gps_sim::Sim;
namespace ntpc = esphome::ntp::core;

namespace {
constexpr uint32_t PPS = 0x50505300;  // "PPS"

struct Bench {
  static constexpr int SERVERS = 2;
  Sim sim;
  PpsClock pps;
  test_util::TestRng rng{9};
  ntpc::ClientConfig cfg;
  std::unique_ptr<ntpc::ClientCore> core;
  bool answers[SERVERS]{true, true};
  int64_t k{0};  // the next second to run

  explicit Bench(const ntpc::RefclockConfig &rc, int servers = SERVERS) {
    const PpsClockConfig pcfg = gps_sim::default_config();
    gps_sim::boot(this->pps, this->sim, pcfg);
    this->cfg.build_time_unix_s = pcfg.labeler.min_unix_s;
    this->core = std::make_unique<ntpc::ClientCore>(this->cfg, this->rng, this->sim.raw0);
    for (int i = 0; i < servers; i++)
      this->core->add_source(ntpc::SourceConfig{}, this->sim.raw0);
    this->core->add_refclock(&this->pps, rc, this->sim.raw0);
  }
  // True time (µs since the sim's start) at a raw stamp.
  double t_at(int64_t raw) const { return double(raw - this->sim.raw0) / (1.0 + this->sim.freq); }
  int64_t raw() const { return this->sim.raw_at(double(this->k) * 1e6 - 50e3); }
  void run(int64_t seconds) {
    for (const int64_t until = this->k + seconds; this->k < until;) {
      this->sim.run(this->pps, this->k, this->k + 1);  // the edge, its NMEA, the PpsClock's tick at +900 ms
      this->k++;
      const int64_t raw = this->raw();  // 950 ms after the edge
      this->core->tick(raw);
      int d;
      while ((d = this->core->next_due(raw)) >= 0) {
        uint8_t req[ntpc::NTP_PACKET_SIZE], rep[ntpc::NTP_PACKET_SIZE];
        this->core->make_request(d, raw, req);
        if (!this->answers[d])
          continue;
        const int64_t t = this->sim.true_utc_us(this->t_at(raw));  // the servers tell the true time, 1 ms away
        test_util::make_reply(req, (t + 1000) * 1000, (t + 1050) * 1000, rep);
        this->core->on_response(d, rep, sizeof(rep), raw + 2050);
      }
    }
  }
  ntpc::ClientStatus status() const { return this->core->status(this->raw()); }
  // The client's model against the truth, now.
  double error_us() const {
    const int64_t raw = this->raw();
    return this->core->published().load().utc_minus(raw,
                                                    esphome::ntp::core::UtcUs{this->sim.true_utc_us(this->t_at(raw))});
  }
};

ntpc::RefclockConfig refclock(bool trust = false) {
  ntpc::RefclockConfig rc;
  rc.reference_id = PPS;
  rc.trust = trust;
  return rc;
}
}  // namespace

TEST_CASE("gps_pps refclock: no server reachable: the client follows the PPS alone, synced at stratum 1") {
  Bench b(refclock());
  b.answers[0] = b.answers[1] = false;
  b.run(4);
  CHECK(b.core->state() != ntpc::SyncState::SYNC_STATE_SYNCED);  // the seconds are not labelled and confirmed yet
  b.run(116);
  CHECK(b.core->state() == ntpc::SyncState::SYNC_STATE_SYNCED);
  const ntpc::ClientStatus st = b.status();
  CHECK(st.selected_refclock == 0 && st.selected == -1);
  CHECK(st.stratum == 1 && st.reference_id == PPS);
  CHECK(st.root_delay_us == 0.0 && st.root_dispersion_us < 400.0);
  CHECK(std::fabs(b.error_us()) < 10.0);
  CHECK_NEAR(st.freq_ppm, -20.0, 0.5);  // the crystal runs 20 ppm fast
  // The module loses its fix: no samples any more, and after 8 polls without one it is not a candidate: the
  // client is in holdover.
  b.sim.script = [](int64_t, Second &s) { s.fix = false; };
  b.run(100);
  CHECK(b.core->state() == ntpc::SyncState::SYNC_STATE_SYNCED);
  b.run(60);
  CHECK(b.core->state() == ntpc::SyncState::SYNC_STATE_HOLDOVER);
  CHECK(std::fabs(b.error_us()) < 50.0);
}

TEST_CASE("gps_pps refclock: with servers the PPS is followed and the servers check it") {
  Bench b(refclock());
  b.run(300);
  CHECK(b.core->state() == ntpc::SyncState::SYNC_STATE_SYNCED);
  const ntpc::ClientStatus st = b.status();
  CHECK(st.selected_refclock == 0 && st.stratum == 1);
  CHECK(st.truechimers == 3);  // the servers agree with it
  CHECK(std::fabs(b.error_us()) < 10.0);
  // The PPS wire falls off: unreachable after 8 polls, but followed on (the clock runs on) while its newest
  // sample is newer than the servers' oldest; then the servers take over at their stratum,
  // without a step.
  const uint32_t generation = b.core->published().load().generation;
  b.sim.script = [](int64_t, Second &s) { s.pulse = false; };
  b.run(140);
  REQUIRE(b.core->refclock(0).reach() == 0);
  CHECK(b.status().selected_refclock == 0);
  for (int k = 0; k < 3600 && b.status().selected_refclock == 0; k++)
    b.run(1);
  CHECK(b.core->state() == ntpc::SyncState::SYNC_STATE_SYNCED);
  CHECK(b.status().selected >= 0 && b.status().stratum == 3);
  CHECK(b.core->published().load().generation == generation);
  CHECK(std::fabs(b.error_us()) < 1500.0);
}

TEST_CASE("gps_pps refclock: a module that names its seconds wrong is a falseticker against two servers") {
  // The PPS edge is right, the NMEA time a second ahead (a module that doesn't know the leap seconds yet).
  for (const bool trust : {false, true}) {
    Bench b(refclock(trust));
    b.sim.script = [](int64_t, Second &s) { s.nmea_offset_s = 1; };
    b.run(300);
    CHECK(b.core->state() == ntpc::SyncState::SYNC_STATE_SYNCED);
    if (trust) {  // `trust`: the servers can't outvote it, and the clock is the module's, a second off
      CHECK(b.status().selected_refclock == 0);
      CHECK(!b.core->source(0).truechimer && !b.core->source(1).truechimer);
      CHECK_NEAR(b.error_us(), 1e6, 10.0);
    } else {
      CHECK(b.status().selected >= 0 && b.status().stratum == 3);
      CHECK(!b.core->refclock(0).truechimer);
      CHECK(std::fabs(b.error_us()) < 1500.0);
    }
  }
}

TEST_CASE("gps_pps refclock: against one server that disagrees there is no majority") {
  Bench b(refclock(), 1);
  b.sim.script = [](int64_t, Second &s) { s.nmea_offset_s = 1; };
  b.run(300);
  CHECK(b.core->state() != ntpc::SyncState::SYNC_STATE_SYNCED);
  CHECK(b.status().truechimers == 0);
}

TEST_CASE("gps_pps refclock: edges captured late are filtered out by the trimmed mean") {
  // Every 5th edge is stamped 200 µs late (an interrupt held up while the flash cache is off).
  Bench b(refclock());
  b.answers[0] = b.answers[1] = false;
  b.sim.script = [](int64_t k, Second &s) { s.spike = k % 5 == 0; };
  b.run(120);
  REQUIRE(b.core->state() == ntpc::SyncState::SYNC_STATE_SYNCED);
  for (int i = 0; i < 300; i++) {
    b.run(1);
    CHECK(std::fabs(b.error_us()) < 10.0);
  }
  CHECK(b.status().poll == 4);  // an update every 16 s
  CHECK(b.core->refclock(0).samples() > 400);
}

// Two GPS modules on one node, each a reference clock of the client (two `time: - platform: gps_pps` entries
// with the same ntp_id): compared with each other and with the servers.
namespace {
constexpr uint32_t PPS0 = 0x50505330, PPS1 = 0x50505331;

struct TwoGps {
  Sim sim[2];  // one crystal (the same raw clock), two modules with separate noise
  PpsClock pps[2];
  test_util::TestRng rng{9};
  ntpc::ClientConfig cfg;
  std::unique_ptr<ntpc::ClientCore> core;
  bool server{false};  // one server telling the true time, 1 ms away
  int64_t k{0};

  TwoGps() {
    const PpsClockConfig pcfg = gps_sim::default_config();
    this->sim[1].rng = test_util::TestRng(777);
    this->cfg.build_time_unix_s = pcfg.labeler.min_unix_s;
    this->core = std::make_unique<ntpc::ClientCore>(this->cfg, this->rng, this->sim[0].raw0);
    this->core->add_source(ntpc::SourceConfig{}, this->sim[0].raw0);
    for (int i = 0; i < 2; i++) {
      gps_sim::boot(this->pps[i], this->sim[i], pcfg);
      ntpc::RefclockConfig rc;
      rc.reference_id = i == 0 ? PPS0 : PPS1;
      this->core->add_refclock(&this->pps[i], rc, this->sim[0].raw0);
    }
  }
  int64_t raw() const { return this->sim[0].raw_at(double(this->k) * 1e6 - 50e3); }
  void run(int64_t seconds) {
    for (const int64_t until = this->k + seconds; this->k < until;) {
      for (int i = 0; i < 2; i++)
        this->sim[i].run(this->pps[i], this->k, this->k + 1);
      this->k++;
      const int64_t raw = this->raw();
      this->core->tick(raw);
      int d;
      while ((d = this->core->next_due(raw)) >= 0) {
        uint8_t req[ntpc::NTP_PACKET_SIZE], rep[ntpc::NTP_PACKET_SIZE];
        this->core->make_request(d, raw, req);
        if (!this->server)
          continue;
        const int64_t t = this->sim[0].true_utc_us(double(raw - this->sim[0].raw0) / (1.0 + this->sim[0].freq));
        test_util::make_reply(req, (t + 1000) * 1000, (t + 1050) * 1000, rep);
        this->core->on_response(d, rep, sizeof(rep), raw + 2050);
      }
    }
  }
  double error_us() const {
    const int64_t raw = this->raw();
    const double t = double(raw - this->sim[0].raw0) / (1.0 + this->sim[0].freq);
    return this->core->published().load().utc_minus(raw, esphome::ntp::core::UtcUs{this->sim[0].true_utc_us(t)});
  }
};
}  // namespace

TEST_CASE("gps_pps refclocks: two modules that agree: one is followed, the other a candidate beside it") {
  TwoGps b;
  b.run(120);
  CHECK(b.core->state() == ntpc::SyncState::SYNC_STATE_SYNCED);
  const ntpc::ClientStatus st = b.core->status(b.raw());
  CHECK(st.truechimers == 2 && st.stratum == 1);
  REQUIRE(st.selected_refclock >= 0);
  CHECK(st.reference_id == (st.selected_refclock == 0 ? PPS0 : PPS1));
  CHECK(std::fabs(b.error_us()) < 10.0);
  // The module followed loses its fix: the other one is followed, still at stratum 1.
  const int first = st.selected_refclock;
  b.sim[first].script = [](int64_t, Second &s) { s.fix = false; };
  b.run(240);
  CHECK(b.core->state() == ntpc::SyncState::SYNC_STATE_SYNCED);
  CHECK(b.core->status(b.raw()).selected_refclock == 1 - first);
  CHECK(std::fabs(b.error_us()) < 10.0);
}

TEST_CASE("gps_pps refclocks: two modules a second apart: no majority; a server outvotes the wrong one") {
  TwoGps b;
  b.sim[1].script = [](int64_t, Second &s) { s.nmea_offset_s = 1; };
  b.run(300);
  CHECK(b.core->state() != ntpc::SyncState::SYNC_STATE_SYNCED);
  CHECK(b.core->published().load().valid == 0);
  CHECK(b.core->selection_report().outcome == ntpc::SelectionOutcome::SELECTION_OUTCOME_NO_MAJORITY);
  b.server = true;
  b.run(300);
  CHECK(b.core->state() == ntpc::SyncState::SYNC_STATE_SYNCED);
  CHECK(b.core->refclock(0).truechimer && !b.core->refclock(1).truechimer);
  CHECK(b.core->status(b.raw()).selected_refclock == 0);
  CHECK(std::fabs(b.error_us()) < 10.0);
}

TEST_CASE("gps_pps refclock: poll 0: every edge is an update, none too old when it is handed over") {
  ntpc::RefclockConfig rc = refclock();
  rc.poll = 0;
  Bench b(rc);
  b.answers[0] = b.answers[1] = false;
  b.run(120);
  CHECK(b.core->state() == ntpc::SyncState::SYNC_STATE_SYNCED);
  CHECK(b.core->refclock(0).dropped() == 0);  // an edge waits most of a second for its NMEA time
  CHECK(b.status().poll == 0);
  CHECK(std::fabs(b.error_us()) < 15.0);
}
