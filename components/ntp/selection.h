// Selection (SPEC 5): which sources agree, which one the clock follows (with hysteresis), and their combined
// estimate. Plain data in, plain data out; the per-source memory between selections (switch scores, exclusions,
// fresh flags, the source followed) is the Selector's.
#pragma once

#include <cstdint>

#include "core_config.h"
#include "estimator.h"
#include "ntp_packet.h"

namespace esphome::ntp::core {

// What a discipline update takes. gps_pps fills one by hand (pps_clock.cpp), so every field has a default.
struct Combined {
  bool ok{false};
  double offset_us{0.0};
  double freq{0.0};  // dimensionless
  bool freq_valid{false};
  double freq_sd_ppm{0.0};
  double skew_ppm{0.0};
  double distance_us{0.0};
  int selected{-1};
  int used{0};
  double offset_sd_us{0.0};  // gps_pps leaves it 0
};

enum class SelectState : uint8_t {
  SELECT_STATE_NOT_CANDIDATE,
  SELECT_STATE_WAITS_STATS,
  SELECT_STATE_FALSETICKER,
  SELECT_STATE_UNTRUSTED,
  SELECT_STATE_NONPREFERRED,
  SELECT_STATE_DISTANT,
  SELECT_STATE_CANDIDATE,
  SELECT_STATE_SELECTED
};
enum class SelectionOutcome : uint8_t {
  SELECTION_OUTCOME_NONE,
  SELECTION_OUTCOME_NO_CANDIDATES,
  SELECTION_OUTCOME_WAITS_STATS,
  SELECTION_OUTCOME_NO_MAJORITY,
  SELECTION_OUTCOME_NO_REQUIRED,
  SELECTION_OUTCOME_TOO_FEW_SOURCES,
  SELECTION_OUTCOME_WAITS_UPDATE,
  SELECTION_OUTCOME_SELECTED
};
enum SelectOption : uint8_t {
  SELECT_OPTION_NOSELECT = 1,
  SELECT_OPTION_PREFER = 2,
  SELECT_OPTION_TRUST = 4,
  SELECT_OPTION_REQUIRE = 8
};

// One source (selection index) as a selection sees it (SPEC 5.1).
struct SelectInput {
  bool active{false};
  bool ntp{true};        // an NTP source (else a reference clock)
  uint8_t options{0};    // SelectOption bits
  SourceEstimate est{};  // with SPEC 3.7 tests 1-3
  uint8_t reach{0};
  uint8_t known_reach{0};  // without the bit of a request awaiting its reply
  int reach_size{0};
  uint8_t leap{LEAP_NONE};  // its latest reply's (a reference clock: none)
};

struct SelectionResult {
  SelectionOutcome outcome{SelectionOutcome::SELECTION_OUTCOME_NONE};
  int candidates{0};  // the majority's "of"
  int agree{0};       // ... and its "agreeing"
  bool trusted{false};
  int survivors{0};
  int chosen{-1};      // the source to follow (SELECTED only)
  bool update{false};  // ... and it has a new sample: the clock may be updated from the combination
  Combined combined{};
  bool voted{false};  // the leap vote was taken (SPEC 5.7)
  uint8_t leap{LEAP_NONE};
  SourceStatus status[MAX_SELECTION]{};
  SelectState state[MAX_SELECTION]{};
  double score[MAX_SELECTION]{};  // exp of the switch score
  bool truechimer[MAX_SELECTION]{};
};

class Selector {
 public:
  // Source i started over (SPEC 7.1): its scores, exclusion and fresh flag go.
  void reset(int i);
  // A new sample of source i starts a selection (SPEC 5.6).
  void set_fresh(int i) { this->fresh_[i] = true; }
  void clear_fresh();
  int followed() const { return this->followed_; }
  // Nothing is followed from now (a failed selection; the followed source restarted).
  void unfollow() { this->followed_ = -1; }

  // One selection (SPEC 5.1-5.8) over in[0 .. MAX_SELECTION-1]; updated: the source whose new sample started it
  // (-1: none). omega_ppm: the wander allowance of the frequency admission.
  SelectionResult select(const SelectInput *in, int updated, int min_sources, double omega_ppm);

  // SPEC 3.7 test 4 on top of an estimate's tests 1-3, for every source (5.1): status, and whether it is a candidate.
  static int classify(const SelectInput *in, SourceStatus *status, bool *candidate);

 private:
  struct Agreement;
  bool startup_wait_(const SelectInput *in, const bool *candidate, int n) const;
  static Agreement agree_(const SelectInput *in, const bool *candidate);
  struct Requirement;
  static Requirement mark_survivors_(const SelectInput *in, const bool *candidate, const Agreement &a,
                                     SelectionResult *r, bool *voters);
  int choose_(const bool *eligible, const double *stratum_dist, const double *choice_dist, int updated,
              double *scores) const;
  // SPEC 5.6: the chosen source is followed from now. A new one starts with a clean slate; the one already followed
  // keeps the scores this selection gave.
  void follow_(int chosen, const double *scores) {
    if (chosen != this->followed_) {
      this->forget_scores_();
      this->followed_ = chosen;
    } else {
      for (int i = 0; i < MAX_SELECTION; i++)
        this->switch_score_[i] = scores[i];
    }
  }
  void forget_scores_() {
    for (int i = 0; i < MAX_SELECTION; i++) {
      this->switch_score_[i] = 0.0;
      this->excluded_[i] = false;
      this->passed_[i] = 0;
    }
  }
  void combine_(const SelectInput *in, const bool *eligible, int selected, double omega_ppm, SelectionResult *r);
  void admit_(const SelectInput *in, const bool *eligible, int selected, double omega_ppm, SelectionResult *r,
              bool *admitted);
  static uint8_t vote_(const SelectInput *in, const bool *voters);

  double switch_score_[MAX_SELECTION]{};  // S, ln of the distance ratios (SPEC 5.5)
  bool excluded_[MAX_SELECTION]{};
  int passed_[MAX_SELECTION]{};  // combinations passed in a row while excluded
  bool fresh_[MAX_SELECTION]{};
  int followed_{-1};
};

}  // namespace esphome::ntp::core
