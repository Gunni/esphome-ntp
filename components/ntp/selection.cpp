#include "selection.h"

#include <cmath>

namespace esphome::ntp::core {

namespace {
constexpr int N = MAX_SELECTION;
constexpr int EXCLUSION_COMBINATIONS = 32;
constexpr double STRATUM_WEIGHT_US = 1000.0;
constexpr double NTP_MARGIN_US = 100.0;
constexpr double SWITCH_FACTOR = 10.0;
constexpr double COMBINE_RATIO = 3.0;

double lower(const SelectInput &s) { return s.est.centre_us - s.est.distance_us; }
double upper(const SelectInput &s) { return s.est.centre_us + s.est.distance_us; }
bool contains(const SelectInput &s, double p) { return lower(s) <= p && p <= upper(s); }
bool has_option(const SelectInput &s, uint8_t option) { return (s.options & option) != 0; }

// The candidates whose interval contains one point.
struct Overlap {
  int count{0};
  int trusted{0};
  bool prefer{false};
  double distance_sum{0.0};
};

Overlap overlap_at(const SelectInput *in, const bool *candidate, double point) {
  Overlap o;
  for (int i = 0; i < N; i++) {
    if (!candidate[i] || !contains(in[i], point))
      continue;
    o.count++;
    o.trusted += has_option(in[i], SELECT_OPTION_TRUST) ? 1 : 0;
    o.prefer |= has_option(in[i], SELECT_OPTION_PREFER);
    o.distance_sum += in[i].est.distance_us;
  }
  return o;
}

// The most trusted intervals; then the most intervals; then a preferred one; then the smallest distance sum.
bool better(const Overlap &a, const Overlap &b) {
  if (a.trusted != b.trusted)
    return a.trusted > b.trusted;
  if (a.count != b.count)
    return a.count > b.count;
  if (a.prefer != b.prefer)
    return a.prefer;
  return a.distance_sum < b.distance_sum;
}

void fail(SelectionResult *r, const bool *candidate, SelectState state, SelectionOutcome outcome) {
  for (int i = 0; i < N; i++)
    r->state[i] = candidate[i] ? state : SelectState::SELECT_STATE_NOT_CANDIDATE;
  r->outcome = outcome;
}

// SPEC 5.4: the survivors the choice is among (the preferred ones, when there are any), and the distances it
// compares.
void eligibility(const SelectInput *in, const bool *survivor, SelectionResult *r, bool *eligible, double *stratum_dist,
                 double *choice_dist) {
  bool any_prefer = false;
  for (int i = 0; i < N; i++)
    any_prefer |= survivor[i] && has_option(in[i], SELECT_OPTION_PREFER);
  int s_min = 255;
  for (int i = 0; i < N; i++) {
    eligible[i] = survivor[i] && (!any_prefer || has_option(in[i], SELECT_OPTION_PREFER));
    if (survivor[i] && !eligible[i])
      r->state[i] = SelectState::SELECT_STATE_NONPREFERRED;
    if (eligible[i] && in[i].est.stratum < s_min)
      s_min = in[i].est.stratum;
  }
  for (int i = 0; i < N; i++) {
    if (!eligible[i])
      continue;
    // One stratum further away must be more than a millisecond closer to win; a reference clock wins ties.
    stratum_dist[i] = in[i].est.distance_us + double(in[i].est.stratum - s_min) * STRATUM_WEIGHT_US;
    choice_dist[i] = stratum_dist[i] + (in[i].ntp ? NTP_MARGIN_US : 0.0);
  }
}

// SPEC 5.5 with no source followed: the eligible source with the smallest distance.
int closest(const bool *eligible, const double *choice_dist) {
  int best = -1;
  for (int i = 0; i < N; i++) {
    if (eligible[i] && (best < 0 || choice_dist[i] < choice_dist[best]))
      best = i;
  }
  return best;
}

// SPEC 5.8: the admitted sources as one estimate, each weighted by the inverse of its distance. Written into *out,
// which comes as constructed: what has no value (no frequency) keeps its default.
void mix(const SelectInput *in, const bool *admitted, int selected, Combined *out) {
  const SourceEstimate &followed = in[selected].est;
  Combined &c = *out;
  double weight_sum = 0.0, weighted_offset = 0.0;
  for (int j = 0; j < N; j++) {
    if (!admitted[j])
      continue;
    const double w = 1.0 / in[j].est.distance_us;
    weight_sum += w;
    weighted_offset += w * in[j].est.offset_us;
    c.used++;
  }
  c.offset_us = weighted_offset / weight_sum;
  // The spread of a weighted mixture: each source's variance, carried to the selected source's newest sample,
  // plus its distance from the combined offset.
  double weighted_variance = 0.0, freq_weight_sum = 0.0, weighted_freq = 0.0, skew_weight_sum = 0.0;
  for (int j = 0; j < N; j++) {
    if (!admitted[j])
      continue;
    const SourceEstimate &e = in[j].est;
    const double w = 1.0 / e.distance_us;
    const double carried =
        e.offset_sd_us + std::fabs(double(followed.newest_raw - e.newest_raw)) * 1e-6 * e.freq_sd_ppm;
    const double d = e.offset_us - c.offset_us;
    weighted_variance += w * (carried * carried + d * d);
    if (e.freq_valid) {
      const double sd = e.freq_sd_ppm > 1e-6 ? e.freq_sd_ppm : 1e-6;
      const double skew = e.skew_ppm > 1e-6 ? e.skew_ppm : 1e-6;
      freq_weight_sum += 1.0 / (sd * sd);
      weighted_freq += e.freq_ppm / (sd * sd);
      skew_weight_sum += 1.0 / (skew * skew);
    }
  }
  c.offset_sd_us = std::sqrt(weighted_variance / weight_sum);
  c.freq_valid = freq_weight_sum > 0.0;
  if (c.freq_valid) {
    c.freq = weighted_freq / freq_weight_sum * 1e-6;
    c.freq_sd_ppm = 1.0 / std::sqrt(freq_weight_sum);
    c.skew_ppm = 1.0 / std::sqrt(skew_weight_sum);
  }
  c.distance_us = followed.distance_us;  // it bounds the combined error
  c.selected = selected;
  c.ok = true;
}

// An untrusted source can't move the result out of [lo, hi], what the trusted ones agree on.
void confine_to_trusted(const SelectInput *in, double lo, double hi, bool *survivor, bool *untrusted) {
  for (int i = 0; i < N; i++) {
    if (survivor[i] && !has_option(in[i], SELECT_OPTION_TRUST) && !(lower(in[i]) >= lo && upper(in[i]) <= hi)) {
      survivor[i] = false;
      untrusted[i] = true;
    }
  }
}
}  // namespace

// SPEC 5.3: whether some reference clock has `require`, and whether one that has it survived.
struct Selector::Requirement {
  bool by_some{false};
  bool met{false};
};

// SPEC 5.3's result.
struct Selector::Agreement {
  bool majority{false};
  bool decided_by_trusted{false};
  int candidates{0};
  int agreeing{0};
  bool survivor[N]{};
  bool untrusted[N]{};
};

void Selector::reset(int i) {
  this->switch_score_[i] = 0.0;
  this->excluded_[i] = false;
  this->passed_[i] = 0;
  this->fresh_[i] = false;
  if (this->followed_ == i)
    this->followed_ = -1;
}

void Selector::clear_fresh() {
  for (bool &f : this->fresh_)
    f = false;
}

int Selector::classify(const SelectInput *in, SourceStatus *status, bool *candidate) {
  for (int i = 0; i < N; i++) {
    status[i] = in[i].est.status;
    candidate[i] = in[i].active && !has_option(in[i], SELECT_OPTION_NOSELECT) && in[i].est.usable;
  }
  // SPEC 3.7 test 4: no valid reply in the last 8 polls (RFC 5905's reach), not followed on its old samples.
  int n = 0;
  for (int i = 0; i < N; i++) {
    if (candidate[i] && in[i].reach == 0) {
      candidate[i] = false;
      status[i] = SourceStatus::SOURCE_STATUS_UNREACHABLE;
    }
    n += candidate[i] ? 1 : 0;
  }
  return n;
}

SelectionResult Selector::select(const SelectInput *in, int updated, int min_sources, double omega_ppm) {
  SelectionResult r;
  bool candidate[N];
  const int n = classify(in, r.status, candidate);
  for (int i = 0; i < N; i++)
    r.score[i] = 1.0;
  if (n == 0) {
    r.outcome = SelectionOutcome::SELECTION_OUTCOME_NO_CANDIDATES;
    return r;
  }
  if (this->followed_ < 0 && this->startup_wait_(in, candidate, n)) {
    fail(&r, candidate, SelectState::SELECT_STATE_WAITS_STATS, SelectionOutcome::SELECTION_OUTCOME_WAITS_STATS);
    return r;
  }

  const Agreement a = agree_(in, candidate);
  r.candidates = a.candidates;
  r.agree = a.agreeing;
  r.trusted = a.decided_by_trusted;
  if (!a.majority) {
    // Two sources that disagree are not followed, whichever is preferred: there is no telling which is wrong.
    fail(&r, candidate, SelectState::SELECT_STATE_FALSETICKER, SelectionOutcome::SELECTION_OUTCOME_NO_MAJORITY);
    return r;
  }
  bool voters[N];
  const Requirement requirement = mark_survivors_(in, candidate, a, &r, voters);
  if (requirement.by_some && !requirement.met) {
    r.outcome = SelectionOutcome::SELECTION_OUTCOME_NO_REQUIRED;
    return r;
  }
  if (r.survivors < (min_sources > 1 ? min_sources : 1)) {
    r.outcome = SelectionOutcome::SELECTION_OUTCOME_TOO_FEW_SOURCES;
    return r;
  }
  r.voted = true;
  r.leap = vote_(in, voters);

  bool eligible[N];
  double stratum_dist[N]{}, choice_dist[N]{};
  eligibility(in, a.survivor, &r, eligible, stratum_dist, choice_dist);

  double scores[N];
  const int chosen = this->choose_(eligible, stratum_dist, choice_dist, updated, scores);
  if (chosen != this->followed_ && !this->fresh_[chosen]) {
    // The clock is only ever set by the source it says it follows: wait for its sample. The scores stay as before.
    this->followed_ = -1;
    r.outcome = SelectionOutcome::SELECTION_OUTCOME_WAITS_UPDATE;
    return r;
  }
  this->follow_(chosen, scores);
  for (int i = 0; i < N; i++)
    r.score[i] = eligible[i] ? std::exp(this->switch_score_[i]) : 1.0;
  r.chosen = chosen;
  r.update = this->fresh_[chosen];
  this->combine_(in, eligible, chosen, omega_ppm, &r);
  r.outcome = SelectionOutcome::SELECTION_OUTCOME_SELECTED;
  return r;
}

// SPEC 5.3: what the agreement made of each candidate, and who votes on the leap second (5.7).
inline Selector::Requirement Selector::mark_survivors_(const SelectInput *in, const bool *candidate, const Agreement &a,
                                                       SelectionResult *r, bool *voters) {
  Requirement requirement;
  for (int i = 0; i < N; i++) {
    if (candidate[i])
      r->state[i] = a.survivor[i]    ? SelectState::SELECT_STATE_CANDIDATE
                    : a.untrusted[i] ? SelectState::SELECT_STATE_UNTRUSTED
                                     : SelectState::SELECT_STATE_FALSETICKER;
    r->truechimer[i] = a.survivor[i];
    r->survivors += a.survivor[i] ? 1 : 0;
    // "Some source requires": over every reference clock with require, candidate or not.
    requirement.by_some |= in[i].active && !in[i].ntp && has_option(in[i], SELECT_OPTION_REQUIRE);
    requirement.met |= a.survivor[i] && has_option(in[i], SELECT_OPTION_REQUIRE);
    voters[i] = a.survivor[i] && (!a.decided_by_trusted || has_option(in[i], SELECT_OPTION_TRUST));
  }
  return requirement;
}

// SPEC 5.2: servers polled side by side are judged together, so that a falseticker that answers first can't set the
// clock; one that stopped answering holds nothing back for more than two polls, and the wait ends for good once any
// candidate has 8 polls of history.
bool Selector::startup_wait_(const SelectInput *in, const bool *candidate, int n) const {
  if (n < 1)
    return false;
  for (int i = 0; i < N; i++) {
    if (candidate[i] && in[i].reach_size >= 8)
      return false;
  }
  for (int i = 0; i < N; i++) {
    if (in[i].active && !has_option(in[i], SELECT_OPTION_NOSELECT) && !in[i].est.has_stats &&
        (in[i].known_reach & 0x3) != 0)
      return true;
  }
  return false;
}

// SPEC 5.3: the point most candidates' intervals contain, and who survives there.
Selector::Agreement Selector::agree_(const SelectInput *in, const bool *candidate) {
  // The maximum overlap is reached at some candidate's lower end: try each (exact, and cheap for 12).
  Overlap best;
  best.trusted = -1;
  double point = 0.0;
  int n = 0, n_trusted = 0;
  for (int k = 0; k < N; k++) {
    if (!candidate[k])
      continue;
    n++;
    n_trusted += has_option(in[k], SELECT_OPTION_TRUST) ? 1 : 0;
    const double p = lower(in[k]);
    const Overlap here = overlap_at(in, candidate, p);
    if (better(here, best)) {
      best = here;
      point = p;
    }
  }
  Agreement a;
  a.decided_by_trusted = best.trusted > 0;
  a.candidates = a.decided_by_trusted ? n_trusted : n;
  a.agreeing = a.decided_by_trusted ? best.trusted : best.count;
  a.majority = 2 * a.agreeing > a.candidates;
  if (!a.majority)
    return a;
  double lo = -INFINITY, hi = INFINITY;  // where the trusted survivors' intervals all overlap
  for (int i = 0; i < N; i++) {
    a.survivor[i] = candidate[i] && contains(in[i], point);
    if (a.survivor[i] && has_option(in[i], SELECT_OPTION_TRUST)) {
      lo = lower(in[i]) > lo ? lower(in[i]) : lo;
      hi = upper(in[i]) < hi ? upper(in[i]) : hi;
    }
  }
  if (a.decided_by_trusted)
    confine_to_trusted(in, lo, hi, a.survivor, a.untrusted);
  return a;
}

// SPEC 5.5: a one-sided CUSUM on the log distance ratio (Page 1954): a source must be closer repeatedly, not once,
// to take over, and a much closer one still takes over quickly.
int Selector::choose_(const bool *eligible, const double *stratum_dist, const double *choice_dist, int updated,
                      double *scores) const {
  const int cur = this->followed_ >= 0 && eligible[this->followed_] ? this->followed_ : -1;
  for (int i = 0; i < N; i++)
    scores[i] = eligible[i] ? this->switch_score_[i] : 0.0;
  if (cur < 0)
    return closest(eligible, choice_dist);
  scores[cur] = 0.0;
  int best = -1;
  for (int j = 0; j < N; j++) {
    if (!eligible[j] || j == cur)
      continue;
    if ((updated == j || updated == cur) && choice_dist[j] > 0.0) {
      const double s = scores[j] + std::log(stratum_dist[cur] / choice_dist[j]);
      scores[j] = s > 0.0 ? s : 0.0;
    }
    if (best < 0 || scores[j] > scores[best])
      best = j;
  }
  return best >= 0 && scores[best] > std::log(SWITCH_FACTOR) ? best : cur;
}

// SPEC 5.8 (RFC 5905 11.2.3, with our admission rule).
void Selector::combine_(const SelectInput *in, const bool *eligible, int selected, double omega_ppm,
                        SelectionResult *r) {
  bool admitted[N]{};
  this->admit_(in, eligible, selected, omega_ppm, r, admitted);
  mix(in, admitted, selected, &r->combined);
}

// SPEC 5.8's admission: the selected source, and the eligible ones close enough to it in distance and frequency. One
// that was left out must pass again and again before it is let back in.
inline void Selector::admit_(const SelectInput *in, const bool *eligible, int selected, double omega_ppm,
                             SelectionResult *r, bool *admitted) {
  const SourceEstimate &followed = in[selected].est;
  const double margin = in[selected].ntp ? NTP_MARGIN_US : 0.0;
  for (int j = 0; j < N; j++) {
    if (!eligible[j]) {
      this->excluded_[j] = true;  // needs the full count again once it is eligible
      this->passed_[j] = 0;
      continue;
    }
    if (j == selected) {
      admitted[j] = true;
      r->state[j] = SelectState::SELECT_STATE_SELECTED;
      continue;
    }
    const SourceEstimate &e = in[j].est;
    const bool pass =
        e.distance_us <= COMBINE_RATIO * (followed.distance_us + margin) &&
        std::fabs(e.freq_ppm - followed.freq_ppm) <= COMBINE_RATIO * (e.skew_ppm + followed.skew_ppm + omega_ppm);
    if (!pass) {
      this->excluded_[j] = true;
      this->passed_[j] = 0;
    } else if (this->excluded_[j]) {
      // Start-up isn't held back: one pass is enough while the source has fewer than 8 polls of history.
      const int need = in[j].reach_size < 8 ? 1 : EXCLUSION_COMBINATIONS;
      if (++this->passed_[j] >= need)
        this->excluded_[j] = false;
    }
    admitted[j] = pass && !this->excluded_[j];
    r->state[j] = admitted[j] ? SelectState::SELECT_STATE_CANDIDATE : SelectState::SELECT_STATE_DISTANT;
  }
}

// SPEC 5.7: more than half of the voters.
uint8_t Selector::vote_(const SelectInput *in, const bool *voters) {
  int total = 0, insert = 0, del = 0;
  for (int i = 0; i < N; i++) {
    if (!voters[i])
      continue;
    total++;
    insert += in[i].leap == LEAP_INSERT ? 1 : 0;
    del += in[i].leap == LEAP_DELETE ? 1 : 0;
  }
  if (2 * insert > total)
    return LEAP_INSERT;
  if (2 * del > total)
    return LEAP_DELETE;
  return LEAP_NONE;
}

}  // namespace esphome::ntp::core
