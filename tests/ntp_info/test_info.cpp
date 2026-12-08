// ntp_info: what it reports (tracking and per-server figures) against a client core driven by hand-built servers,
// whose time, frequency, offsets and answers the test knows.
#include <cmath>
#include <cstring>
#include <vector>

#include "../../components/ntp_info/info_core.h"
#include "../core/mini_test.h"
#include "../core/test_util.h"

using namespace esphome::ntp::core;
using namespace esphome::ntp_info::core;
using test_util::make_reply;
using test_util::ReplyOptions;
using test_util::TestRng;

namespace {
constexpr int64_t S = 1000000;
constexpr int64_t NEW_YEAR_2027 = 1798761600LL * S;  // 2027-01-01 00:00:00 UTC, in µs
constexpr uint32_t REFID = 0xC0A80101;  // 192.168.1.1: the selected server's address, as the glue passes it

// Servers whose clock runs `freq` faster than the client's raw clock; each one answers (or not) with a separate
// offset and header. Every accepted update is recorded as the test sees it from outside the core.
struct Bench {
  TestRng rng{7};
  ClientConfig cfg;
  ClientCore *core{nullptr};
  int64_t utc_at_raw0{NEW_YEAR_2027 - 30 * 86400 * S};
  double freq{0.0};
  int64_t offset_us[MAX_SOURCES]{};
  bool answers[MAX_SOURCES]{true, true, true, true};
  ReplyOptions reply[MAX_SOURCES]{};

  struct Update {
    int64_t raw;
    double offset_us;    // the combined offset the update corrected (the core's sign: servers minus clock)
    double freq_before;  // the model's frequency before and after it
    double freq_after;
    bool stepped;  // a step of the model (SPEC 6.8: not in the RMS offset)
  };
  std::vector<Update> updates;

  int64_t server_utc(int i, int64_t raw) const {
    return this->utc_at_raw0 + raw + int64_t(std::llround(double(raw) * this->freq)) + this->offset_us[i];
  }
  void exchange(int i, int64_t raw) {
    uint8_t req[NTP_PACKET_SIZE], rep[NTP_PACKET_SIZE];
    this->core->make_request(i, raw, req);
    if (!this->answers[i])
      return;
    make_reply(req, this->server_utc(i, raw + 1000) * 1000, this->server_utc(i, raw + 1050) * 1000, rep,
               this->reply[i]);
    const int before = this->core->discipline().updates();
    const double freq_before = this->core->model().freq;
    const uint32_t generation = this->core->model().generation;
    const int64_t rx = raw + 2050;
    this->core->on_response(i, rep, sizeof(rep), rx);
    if (this->core->discipline().updates() != before)
      this->updates.push_back({rx, this->core->status(rx).offset_us, freq_before, this->core->model().freq,
                               this->core->model().generation != generation});
  }
  void run(int64_t from, int64_t to) {
    for (int64_t raw = from; raw < to; raw += 10000) {
      if (raw % S == 0)
        this->core->tick(raw);
      int d;
      while ((d = this->core->next_due(raw)) >= 0)
        this->exchange(d, raw);
    }
  }
  // The RMS offset over the recorded updates as SPEC 6.8 (11.8) has it: slewed ones only, a plain mean of the squares
  // for the first 10, then an exponentially weighted one with gain 0.1.
  double rms_offset_us() const {
    double mean_sq = 0.0;
    int n = 0;
    for (const Update &u : this->updates) {
      if (u.stepped)
        continue;
      const double sq = u.offset_us * u.offset_us;
      n++;
      mean_sq += n <= 10 ? (sq - mean_sq) / n : 0.1 * (sq - mean_sq);
    }
    return std::sqrt(mean_sq);
  }
};
}  // namespace

TEST_CASE("ntp_info: nothing to report before the first reply") {
  Bench b;
  ClientCore core(b.cfg, b.rng, 0);
  core.add_source(SourceConfig{}, 0);
  const Tracking t = tracking(core, 5 * S, REFID);
  CHECK(!t.synchronised && !t.has_ref_time);
  CHECK(t.reference_id == 0);
  CHECK(t.stratum == 16);
  CHECK(t.leap == LeapStatus::LEAP_STATUS_NOT_SYNCHRONISED);
  CHECK(t.frequency_ppm == 0.0);
  CHECK(std::isnan(t.system_time_us) && std::isnan(t.last_offset_us) && std::isnan(t.rms_offset_us));
  CHECK(std::isnan(t.residual_freq_ppm) && std::isnan(t.skew_ppm) && std::isnan(t.update_interval_s));
  CHECK(std::isnan(t.root_delay_us) && std::isnan(t.root_dispersion_us));
  CHECK(std::isnan(t.estimated_error_us) && std::isnan(t.jitter_us) && std::isnan(t.delay_us));
  CHECK(std::isnan(t.poll_interval_s));

  const SourceInfo s = source_info(core, 0, 5 * S);
  CHECK(s.state == SourceState::SOURCE_STATE_UNREACHABLE && !s.reachable && s.reach == 0);
  CHECK_NEAR(s.poll_interval_s, 16.0, 0.0);
  CHECK_NEAR(s.poll, 4.0, 0.0);
  CHECK(std::isnan(s.stratum) && std::isnan(s.last_rx_s) && std::isnan(s.offset_us) && std::isnan(s.error_us));
  CHECK(std::isnan(s.measured_offset_us));
  CHECK(source_info(core, 1, 5 * S).state == SourceState::SOURCE_STATE_NONE);  // no server there
  CHECK(source_info(core, -1, 5 * S).state == SourceState::SOURCE_STATE_NONE);
  CHECK(source_info(core, MAX_SOURCES, 5 * S).state == SourceState::SOURCE_STATE_NONE);
}

TEST_CASE("ntp_info: tracking follows the client's updates") {
  Bench b;
  b.freq = 10e-6;  // the servers run 10 ppm faster than this oscillator
  b.cfg.build_time_unix_s = b.utc_at_raw0 / S - 86400;
  ClientCore core(b.cfg, b.rng, 0);
  b.core = &core;
  core.add_source(SourceConfig{}, 0);
  b.run(0, 600 * S);
  REQUIRE(core.state() == SyncState::SYNC_STATE_SYNCED);
  REQUIRE(b.updates.size() >= 4);
  const Bench::Update &last = b.updates.back();
  const Bench::Update &prev = b.updates[b.updates.size() - 2];

  const Tracking t = tracking(core, 600 * S, REFID);
  CHECK(t.synchronised);
  CHECK(t.reference_id == REFID);
  CHECK(t.stratum == 3);  // the servers are stratum 2
  CHECK(t.leap == LeapStatus::LEAP_STATUS_NORMAL);
  // Ref time: when the last update happened, in UTC (the servers' time then; the client is within µs of it).
  CHECK(t.has_ref_time);
  CHECK_NEAR(double(t.ref_time_utc.us - b.server_utc(0, last.raw)), 0.0, 200.0);
  CHECK_NEAR(t.last_offset_us, -last.offset_us, 0.0);  // the reported sign: clock minus servers
  CHECK_NEAR(t.rms_offset_us, b.rms_offset_us(), 1e-9);
  CHECK(t.rms_offset_us > 0.0 && t.rms_offset_us < 1000.0);  // the first step is not in it any more
  CHECK_NEAR(t.update_interval_s, double(last.raw - prev.raw) * 1e-6, 1e-9);
  // The reported sign: this oscillator is 10 ppm slow of the servers, "10.000 ppm slow" (-10).
  CHECK_NEAR(t.frequency_ppm, -10.0, 0.5);
  CHECK_NEAR(t.frequency_ppm, -core.model().freq * 1e6, 0.0);
  // Residual frequency: what the servers measured minus the frequency taken, with the same sign as the
  // frequency.
  CHECK_NEAR(t.residual_freq_ppm, -core.discipline().residual_freq() * 1e6, 1e-9);
  CHECK_NEAR(t.skew_ppm, core.discipline().freq_skew_ppm(), 0.0);
  CHECK(t.skew_ppm > 0.0 && t.skew_ppm < 100.0);
  // Root delay: the server's (100 µs) plus the round trip to it (2000 µs). Root dispersion: the server's
  // (100 µs) plus this hop's, with no minimum per hop.
  CHECK_NEAR(t.root_delay_us, 2100.0, 20.0);
  CHECK(t.root_dispersion_us > 100.0 && t.root_dispersion_us < 10000.0);
  // The client's view (what `platform: ntp` reported before ntp_info took it over): error bound, the
  // selected server's jitter, round trip (2000 µs here) and poll interval.
  const ClientStatus st = core.status(600 * S);
  CHECK_NEAR(t.estimated_error_us, st.error_us, 0.0);
  CHECK(t.estimated_error_us > 0.0 && t.estimated_error_us < 10000.0);
  CHECK_NEAR(t.jitter_us, st.jitter_us, 0.0);
  CHECK_NEAR(t.delay_us, 2000.0, 20.0);
  CHECK_NEAR(t.poll_interval_s, std::ldexp(1.0, st.poll), 0.0);
  // System time: at the update the whole offset is still to be slewed out; once the slew is over (the
  // correction rate: the offset against its standard deviation sets how long), none of it.
  CHECK_NEAR(tracking(core, last.raw, REFID).system_time_us, -last.offset_us, 1e-6);
  CHECK(core.model().slew_end > last.raw);
  CHECK_NEAR(tracking(core, core.model().slew_end, REFID).system_time_us, 0.0, 0.0);

  // One update only: no interval yet.
  Bench one;
  one.cfg.build_time_unix_s = one.utc_at_raw0 / S - 86400;
  ClientCore core1(one.cfg, one.rng, 0);
  one.core = &core1;
  core1.add_source(SourceConfig{}, 0);
  for (int64_t raw = 0; one.updates.empty() && raw < 60 * S; raw += 10000)
    one.run(raw, raw + 10000);
  REQUIRE(one.updates.size() == 1);
  // The clock started a day behind the servers (at the build time): behind is negative.
  CHECK(tracking(core1, one.updates[0].raw, REFID).last_offset_us < -86000.0 * S);
  // The server's last sample: measured a day behind when it came (the measured offset); adjusted for
  // the step the clock made since, nothing is left of it.
  const SourceInfo s1 = source_info(core1, 0, one.updates[0].raw);
  CHECK_NEAR(s1.measured_offset_us, -core1.source(0).last_measured_offset_us(), 0.0);
  CHECK(s1.measured_offset_us < -86000.0 * S);
  CHECK_NEAR(s1.offset_us, 0.0, 200.0);
  const Tracking t1 = tracking(core1, one.updates[0].raw, REFID);
  CHECK(t1.has_ref_time && std::isnan(t1.update_interval_s));
  CHECK_NEAR(t1.last_offset_us, -one.updates[0].offset_us, 0.0);
  CHECK_NEAR(t1.rms_offset_us, 0.0, 0.0);  // the one update was a step: not tracking error (SPEC 6.8, 11.8)
}

TEST_CASE("ntp_info: leap status and losing the servers") {
  Bench b;
  b.reply[0].leap = LEAP_INSERT;
  b.cfg.build_time_unix_s = b.utc_at_raw0 / S - 86400;
  b.cfg.holdover_us = 1500 * S;
  ClientCore core(b.cfg, b.rng, 0);
  b.core = &core;
  core.add_source(SourceConfig{}, 0);
  b.run(0, 200 * S);
  CHECK(tracking(core, 200 * S, REFID).leap == LeapStatus::LEAP_STATUS_INSERT_SECOND);
  b.reply[0].leap = LEAP_DELETE;
  b.run(200 * S, 300 * S);
  CHECK(tracking(core, 300 * S, REFID).leap == LeapStatus::LEAP_STATUS_DELETE_SECOND);
  b.reply[0].leap = LEAP_NONE;
  b.run(300 * S, 400 * S);
  CHECK(tracking(core, 400 * S, REFID).leap == LeapStatus::LEAP_STATUS_NORMAL);

  // The server goes silent: holdover is still synchronised; after it runs out, nothing is.
  const double last_offset = b.updates.back().offset_us;
  b.answers[0] = false;
  int64_t now = 400 * S;
  for (; core.state() == SyncState::SYNC_STATE_SYNCED && now < 2000 * S; now += S)
    b.run(now, now + S);
  REQUIRE(core.state() == SyncState::SYNC_STATE_HOLDOVER);
  CHECK(tracking(core, now, REFID).synchronised);
  CHECK(tracking(core, now, REFID).stratum == 3);
  CHECK(source_info(core, 0, now).state == SourceState::SOURCE_STATE_UNREACHABLE);  // eight polls without an answer
  for (; core.state() == SyncState::SYNC_STATE_HOLDOVER && now < 4000 * S; now += S)
    b.run(now, now + S);
  REQUIRE(core.state() == SyncState::SYNC_STATE_UNSYNCED);
  CHECK(source_info(core, 0, now).state == SourceState::SOURCE_STATE_UNREACHABLE);
  const Tracking t = tracking(core, now, REFID);
  CHECK(!t.synchronised && t.reference_id == 0 && t.stratum == 16);
  CHECK(t.leap == LeapStatus::LEAP_STATUS_NOT_SYNCHRONISED);
  CHECK(std::isnan(t.root_delay_us) && std::isnan(t.root_dispersion_us));
  CHECK(t.has_ref_time);  // what the last update left stays
  CHECK_NEAR(t.last_offset_us, -last_offset, 0.0);
}

TEST_CASE("ntp_info: sources: selected, candidate, falseticker, unreachable") {
  Bench b;
  b.offset_us[2] = 500000;  // half a second ahead of the other two
  b.answers[3] = false;
  b.reply[1].stratum = 3;
  b.cfg.build_time_unix_s = b.utc_at_raw0 / S - 86400;
  ClientCore core(b.cfg, b.rng, 0);
  b.core = &core;
  for (int i = 0; i < 4; i++)
    core.add_source(SourceConfig{}, 0);
  b.run(0, 300 * S);
  REQUIRE(core.state() == SyncState::SYNC_STATE_SYNCED);
  const int64_t now = 300 * S;
  const int sel = core.status(now).selected;
  REQUIRE(sel == 0 || sel == 1);
  const SourceInfo selected = source_info(core, sel, now);
  const SourceInfo other = source_info(core, 1 - sel, now);
  const SourceInfo off = source_info(core, 2, now);
  const SourceInfo dead = source_info(core, 3, now);

  CHECK(selected.state == SourceState::SOURCE_STATE_SELECTED);
  CHECK(other.state == SourceState::SOURCE_STATE_CANDIDATE);
  CHECK(off.state == SourceState::SOURCE_STATE_FALSETICKER);
  CHECK(dead.state == SourceState::SOURCE_STATE_UNREACHABLE);

  CHECK(selected.reachable && selected.reach == 0xFF);  // every poll answered
  CHECK(off.reachable && off.reach == 0xFF);
  CHECK(!dead.reachable && dead.reach == 0);
  CHECK(std::isnan(dead.offset_us) && std::isnan(dead.error_us) && std::isnan(dead.last_rx_s));
  CHECK(std::isnan(dead.stratum));

  CHECK_NEAR(source_info(core, 0, now).stratum, 2.0, 0.0);
  CHECK_NEAR(source_info(core, 1, now).stratum, 3.0, 0.0);
  for (int i = 0; i < 4; i++) {
    CHECK_NEAR(source_info(core, i, now).poll, double(core.source(i).poll()), 0.0);
    CHECK_NEAR(source_info(core, i, now).poll_interval_s, std::ldexp(1.0, core.source(i).poll()), 0.0);
  }
  // The offsets against this clock, which follows servers 0 and 1: the reported sign, positive when this clock is
  // ahead of the server. Server 2 is ahead of this clock, so its offset is negative.
  CHECK_NEAR(selected.offset_us, 0.0, 200.0);
  CHECK_NEAR(other.offset_us, 0.0, 200.0);
  CHECK_NEAR(off.offset_us, -500000.0, 200.0);
  CHECK_NEAR(off.measured_offset_us, -500000.0, 200.0);
  // The margin of error is the sample's root distance: half the root delay (100 µs) and the round trip
  // (2000 µs), plus the server's root dispersion (100 µs) and the sample's (a few µs).
  CHECK_NEAR(selected.error_us, 50.0 + 1000.0 + 100.0, 40.0);
  CHECK(std::fabs(off.offset_us) > off.error_us + selected.error_us);  // why it is a falseticker
  // Last rx: how long ago the server's last valid reply came (its last poll: at most 64 s ago here).
  CHECK_NEAR(selected.last_rx_s, double(now - core.source(sel).last_sample().raw) * 1e-6, 1e-9);
  CHECK(selected.last_rx_s > 0.0 && selected.last_rx_s < 65.0);
}

TEST_CASE("ntp_info: sources: a timing loop and a kiss-o'-death DENY") {
  Bench b;
  const uint32_t ours = 0x0A000005;  // this device is 10.0.0.5
  b.reply[1].stratum = 3;
  b.reply[1].reference_id = ours;  // server 1 is synchronised to us
  b.cfg.build_time_unix_s = b.utc_at_raw0 / S - 86400;
  ClientCore core(b.cfg, b.rng, 0);
  b.core = &core;
  core.set_local_refids(&ours, 1);
  core.set_serving(true);  // an ntp_server follows this clock: otherwise nobody can be synchronized to us
  for (int i = 0; i < 3; i++)
    core.add_source(SourceConfig{}, 0);
  b.run(0, 100 * S);
  const int sel = core.status(100 * S).selected;
  REQUIRE(sel == 0 || sel == 2);
  CHECK(source_info(core, sel, 100 * S).state == SourceState::SOURCE_STATE_SELECTED);
  CHECK(source_info(core, 2 - sel, 100 * S).state == SourceState::SOURCE_STATE_CANDIDATE);
  CHECK(source_info(core, 1, 100 * S).state == SourceState::SOURCE_STATE_LOOP);
  CHECK(source_info(core, 1, 100 * S).reachable);

  b.reply[2].stratum = 0;
  b.reply[2].reference_id = make_refid('D', 'E', 'N', 'Y');
  b.run(100 * S, 6000 * S);
  // A KoD DENY is no sample and sets no reach bit; the server is polled on, and once its last good
  // replies are 8 polls old, and older than the other server's oldest sample, it shows as `?`.
  const SourceInfo denied = source_info(core, 2, 6000 * S);
  CHECK(denied.reach == 0);
  CHECK(denied.state == SourceState::SOURCE_STATE_UNREACHABLE);
}

TEST_CASE("ntp_info: the reference ID and the reference time as text") {
  char buf[64];
  format_reference_id(0xC0A80101, "ntp.example.com", buf, sizeof(buf));
  CHECK(std::strcmp(buf, "C0A80101 (ntp.example.com)") == 0);
  format_reference_id(0x0A000005, nullptr, buf, sizeof(buf));
  CHECK(std::strcmp(buf, "0A000005 ()") == 0);
  format_reference_id(0, "ntp.example.com", buf, sizeof(buf));  // no reference: no name either
  CHECK(std::strcmp(buf, "00000000 ()") == 0);
  char tiny[12];
  format_reference_id(0xC0A80101, "a-very-long-server-name.example.com", tiny, sizeof(tiny));
  CHECK(std::strcmp(tiny, "C0A80101 (a") == 0);  // cut, never overrun

  char iso[ISO_TIME_MAX];
  format_utc_iso(UtcUs{NEW_YEAR_2027}, iso, sizeof(iso));
  CHECK(std::strcmp(iso, "2027-01-01T00:00:00Z") == 0);
  format_utc_iso(UtcUs{NEW_YEAR_2027 - 1}, iso, sizeof(iso));  // floors within the second
  CHECK(std::strcmp(iso, "2026-12-31T23:59:59Z") == 0);
  format_utc_iso(UtcUs{19782LL * 86400 * S + (13 * 3600 + 5 * 60 + 9) * S + 999999}, iso, sizeof(iso));
  CHECK(std::strcmp(iso, "2024-02-29T13:05:09Z") == 0);
  format_utc_iso(UtcUs{0}, iso, sizeof(iso));
  CHECK(std::strcmp(iso, "1970-01-01T00:00:00Z") == 0);
  format_utc_iso(UtcUs{-1}, iso, sizeof(iso));
  CHECK(std::strcmp(iso, "1969-12-31T23:59:59Z") == 0);

  CHECK(std::strcmp(leap_status_str(LeapStatus::LEAP_STATUS_INSERT_SECOND), "Insert second") == 0);
  CHECK(std::strcmp(leap_status_str(LeapStatus::LEAP_STATUS_NOT_SYNCHRONISED), "Not synchronised") == 0);
  CHECK(std::strcmp(source_state_str(SourceState::SOURCE_STATE_SELECTED), "selected") == 0);
  CHECK(std::strcmp(source_state_str(SourceState::SOURCE_STATE_FALSETICKER), "falseticker") == 0);
}

namespace {
// A reference clock that tells the bench's time, with a sample every second.
struct InfoRefclock final : Refclock {
  const Bench *bench{nullptr};
  int64_t second{-1};
  int take_samples(int64_t raw_now, RefclockSample *out, int max) override {
    if (max < 1 || raw_now / S == this->second)
      return 0;
    this->second = raw_now / S;
    const int64_t raw = raw_now - S / 10;
    out[0] = RefclockSample{raw, UtcUs{this->bench->server_utc(0, raw)}, 3.0, 0};
    return 1;
  }
};
}  // namespace

TEST_CASE("ntp_info: a reference clock followed: stratum 1, its refid, no delay") {
  Bench b;
  ClientCore core(b.cfg, b.rng, 0);
  b.core = &core;
  REQUIRE(core.add_source(SourceConfig{}, 0) == 0);
  InfoRefclock pps;
  pps.bench = &b;
  RefclockConfig rc;
  rc.reference_id = 0x50505300;  // "PPS"
  REQUIRE(core.add_refclock(&pps, rc, 0) == 0);
  b.run(0, 300 * S);
  const int64_t raw = 300 * S;
  const Tracking t = tracking(core, raw, rc.reference_id);  // the glue passes NTPClient::reference_id()
  CHECK(t.synchronised);
  CHECK(t.stratum == 1);
  CHECK(t.reference_id == rc.reference_id);
  CHECK(t.root_delay_us == 0.0);
  CHECK(t.root_dispersion_us > 0.0 && t.root_dispersion_us < 400.0);
  CHECK(t.jitter_us > 0.0 && t.jitter_us < 5.0);
  CHECK_NEAR(t.poll_interval_s, 16.0, 1e-9);  // the reference clock's `poll` default, 4
  // The server beside it is a candidate, not the selected source.
  CHECK(source_info(core, 0, raw).state == SourceState::SOURCE_STATE_CANDIDATE);
  char name[5], text[40];
  esphome::ntp::core::refid_text(rc.reference_id, name);
  CHECK(std::strcmp(name, "PPS") == 0);
  format_refclock(rc.reference_id, text, sizeof(text));
  CHECK(std::strcmp(text, "PPS (reference clock)") == 0);
}
