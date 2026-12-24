// The poll level of a source (SPEC 1.1): every row of the table of adjustments for a new sample is taken, and a
// miss is a sample more than 4 jitters off the line.
#include <cmath>

#include "../../components/ntp/source.h"
#include "mini_test.h"
#include "test_util.h"

using namespace esphome::ntp::core;
using test_util::make_reply;
using test_util::ReplyOptions;
using test_util::TestRng;

namespace {
constexpr int64_t S = 1000000;
constexpr int64_t UTC0 = 1795780800LL * S;

struct Bench {
  SourceContext ctx;
  Source src;
  ClockModel model;
  TestRng rng{11};
  int64_t epoch{0};
  bool epoch_set{false};
  uint8_t req[NTP_PACKET_SIZE]{};
  int64_t sent_at{0};
  int64_t build_time_s{UTC0 / S - 86400};
  int64_t one_way{1000}, in_server{50};

  explicit Bench(const SourceConfig &cfg = SourceConfig{}) {
    this->src.start(cfg, 0, &this->ctx);
    this->model.init(0, UtcUs{UTC0}, 0.0);
    this->model.step(0, 0.0);
  }
  void request(int64_t raw) {
    this->src.make_request(raw, this->req, this->rng);
    this->sent_at = raw;
  }
  RxStatus respond(const uint8_t *buf, size_t len, int64_t rx) {
    return this->src.on_response(buf, len, rx, this->model.snapshot(), this->epoch, this->epoch_set, this->build_time_s,
                                 this->rng);
  }
  void build(uint8_t *rep, double ahead_us, const ReplyOptions &o) {
    const int64_t t = (UTC0 + this->sent_at + this->one_way) * 1000 + int64_t(ahead_us * 1000.0);
    make_reply(this->req, t, t + this->in_server * 1000, rep, o);
  }
  RxStatus reply(double ahead_us = 0.0, const ReplyOptions &o = {}) {
    uint8_t rep[NTP_PACKET_SIZE];
    this->build(rep, ahead_us, o);
    return this->respond(rep, sizeof(rep), this->sent_at + 2 * this->one_way + this->in_server);
  }
  RxStatus exchange(int64_t raw, double ahead_us = 0.0, const ReplyOptions &o = {}) {
    this->request(raw);
    return this->reply(ahead_us, o);
  }
  // The offset that lands z jitters of the fit above the line at the poll at raw.
  double off_line(int64_t raw, double z) const {
    const int64_t mid = raw + (2 * this->one_way + this->in_server) / 2;
    const double y = this->src.regression().predict(mid) + z * this->src.regression().sd_us();
    return y + double(mid + this->epoch) - double(UTC0 + mid);
  }
};
// n polls 16 s apart with `sd` µs of noise; the time of the next.
int64_t settle(Bench &b, int n, double sd, uint64_t seed) {
  TestRng noise(seed);
  int64_t t = 0;
  for (int k = 0; k < n; k++, t += 16 * S)
    b.exchange(t, sd * noise.normal());
  return t;
}
// One step of the level by the table of SPEC 1.1, computed from the fit before and after the sample.
struct LevelRule {
  double bias{0.0};
  int missed{0}, trimmed_full{0}, trimmed_short{0}, biased{0}, grown{0}, short_fit{0};
  // Returns the adjustment for the sample just taken.
  double step(double y_pred, double jitter, double y, bool trimmed, int samples, int poll, int target) {
    const double z = (y - y_pred) / jitter;
    this->bias += (std::fmax(-4.0, std::fmin(4.0, z)) - this->bias) / 4.0;
    const double step = double(poll) / (4.0 * double(target));
    if (std::fabs(z) > 4.0) {
      this->missed++;
      return -std::fmin(1.0, 2.0 * step);
    }
    if (trimmed && samples >= target) {
      this->trimmed_full++;
      return 0.0;
    }
    if (trimmed) {
      this->trimmed_short++;
      return -std::fmin(1.0, 2.0 * step);
    }
    if (samples < target) {
      this->short_fit++;
      return 0.0;
    }
    if (std::fabs(this->bias) > 1.5) {
      this->biased++;
      return 0.0;
    }
    this->grown++;
    return step;
  }
};
}  // namespace

TEST_CASE("level: every sample moves the level by the table of SPEC 1.1 and every row of it is taken (SPEC 1.1)") {
  LevelRule all;
  for (uint64_t seed = 1; seed <= 6; seed++) {
    SourceConfig cfg;
    cfg.max_poll = 10;
    Bench b(cfg);
    TestRng noise(seed);
    LevelRule rule;
    double walk = 0.0, freq = 0.0;
    int64_t t = 0;
    for (int k = 0; k < 400; k++, t += 16 * S) {
      // 100 us of noise, a wandering frequency, a spike of the offset now and then.
      freq += (k / 100) % 2 == 1 ? 3.0 * noise.normal() : 0.0;
      walk += freq * 16.0;
      const double off = walk + 100.0 * noise.normal() + (k % 37 == 36 ? 1200.0 : 0.0);
      const Regression &r = b.src.regression();
      const bool fit = r.size() >= 3 && r.fitted();
      const double pred = fit ? r.predict(t + 1025) : 0.0, sd = r.sd_us(), before = b.src.poll_level();
      const uint32_t drops = r.runs_drops();
      const int poll = b.src.poll();
      if (b.exchange(t, off) != RxStatus::RX_STATUS_SAMPLE_NEW)
        continue;
      if (!fit) {
        // Fewer than 3 samples: SPEC 1.1 takes the distance of the sample as the jitter and the newest sample as the
        // line. The level there is not checked, and the oracle takes no bias from these samples: the bias before the
        // fit holds 3 is not a row of the table.
        continue;
      }
      const double a = rule.step(pred, sd, b.src.last_sample().y_us, r.runs_drops() != drops, b.src.samples(), poll, 8);
      CHECK_NEAR(b.src.poll_level(), std::fmax(4.0, std::fmin(11.0, before + a)), 1e-6);
    }
    all.missed += rule.missed;
    all.trimmed_full += rule.trimmed_full;
    all.trimmed_short += rule.trimmed_short;
    all.biased += rule.biased;
    all.grown += rule.grown;
    all.short_fit += rule.short_fit;
  }
  CHECK(all.missed > 10);
  CHECK(all.trimmed_full > 5);
  CHECK(all.trimmed_short > 5);
  CHECK(all.short_fit > 5);
  CHECK(all.biased > 5);
  CHECK(all.grown > 50);
}

TEST_CASE("level: a miss is a sample more than 4 jitters off the line, not 8, nor 4 distances (SPEC 1.1)") {
  for (const double z : {3.0, -3.0, 5.0, -5.0}) {
    Bench b;
    const int64_t t = settle(b, 12, 100.0, 21);  // 100 µs of scatter, a distance of 1 ms
    REQUIRE(b.src.samples() >= 8);
    const double before = b.src.poll_level();
    REQUIRE(b.exchange(t, b.off_line(t, z)) == RxStatus::RX_STATUS_SAMPLE_NEW);
    if (std::fabs(z) > 4.0) {
      CHECK_NEAR(b.src.poll_level(), before - 2.0 * std::floor(before) / 32.0, 1e-9);
    } else {
      CHECK(b.src.poll_level() >= before);
    }
  }
}

TEST_CASE("level: a miss costs at most one level (SPEC 1.1)") {
  SourceConfig cfg;
  cfg.poll_target = 1;
  cfg.max_poll = 10;
  Bench b(cfg);
  const int64_t t = settle(b, 12, 20.0, 5);
  const double before = b.src.poll_level();
  REQUIRE(before > 6.0);
  REQUIRE(b.exchange(t, 50000.0) == RxStatus::RX_STATUS_SAMPLE_NEW);
  CHECK_NEAR(b.src.poll_level(), before - 1.0, 1e-9);
}
