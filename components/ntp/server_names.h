// Server names (SPEC 7, own design): which name to look up when and with which address family first, which address a
// server slot takes, and when a slot's server is replaced or its name refreshed. The glue keeps the slots, the
// transport and the logs, and does what this decides; plain C++, driven from the main loop.
#pragma once

#include <cstdint>

#include "estimator.h"
#include "ip_address.h"
#include "random_source.h"
#include "selection.h"
#include "transport.h"

namespace esphome::ntp::core {

class ServerNames {
 public:
  static constexpr int SLOTS = Transport::SLOTS;

  // now: the start (the names count as looked up then, for the refresh).
  void init(RandomSource *rng, int64_t now);
  // A configured server: a hostname, or an IP literal (looked up once, through the transport, which answers a literal
  // at once; never replaced or refreshed).
  void add_name(int slot, const char *name, int64_t now);
  // A server with an address and no name (DHCP).
  void add_address(int slot, const IpAddress &addr);
  // The slot is empty now: everything about it is forgotten.
  void remove(int slot);

  IpAddress address(int slot) const { return this->slots_[slot].addr; }
  int bad_count(int slot) const { return this->slots_[slot].bad; }
  bool busy() const { return this->busy_; }

  struct Lookup {
    int slot{-1};
    const char *name{nullptr};
    bool prefer_ipv6{false};
  };
  // The lookup to start now, if any (one at a time; only while the network is connected). prefer_ipv6: the glue's
  // preference (IPv6 first when the device has a global address).
  bool next_lookup(int64_t now, bool connected, bool prefer_ipv6, Lookup *out);

  struct Outcome {
    int slot{-1};
    bool changed{false};      // the slot takes `address`: a new source port, its source restarted (SPEC 7.1)
    IpAddress address{};      // the slot's address now (unset: none yet)
    IpAddress previous{};     // ... and before
    bool failed{false};       // a first lookup that gave the slot no address
    bool log_failure{false};  // ... the first since the name last resolved: worth a log line
    int skipped{0};           // addresses another slot has
    bool replacement{false};  // it was a replacement or refresh lookup
  };
  // The result of the lookup started last (DONE or FAILED).
  Outcome on_result(ResolveState state, const ResolvedAddresses &result);

  // A poll of the slot's source went out: its known reach register and size (SPEC 7.2, unreachable).
  void on_poll(int slot, uint8_t known_reach, int reach_size, int64_t now);
  // A selection that the slot's new sample started, and what it made of the source (SPEC 7.2, bad).
  void on_selection(int slot, SelectState state, SourceStatus status, int64_t now);
  // A reply was received (SPEC 7.3, the refresh check).
  void on_reply(int64_t now);

 private:
  enum class Kind : uint8_t { KIND_NONE, KIND_HOSTNAME, KIND_LITERAL, KIND_ADDRESS };
  enum class Pending : uint8_t { PENDING_NONE, PENDING_REPLACE, PENDING_REFRESH };
  struct Slot {
    Kind kind{Kind::KIND_NONE};
    const char *name{nullptr};
    IpAddress literal{};
    IpAddress addr{};
    Pending pending{Pending::PENDING_NONE};
    int failures{0};       // first lookups in a row that gave no address
    int64_t retry_at{0};   // ... and when to try again
    int64_t looked_up{0};  // the last lookup's start
    bool flip_family{false};
    int bad{0};  // bad selections in a row
  };

  static constexpr int64_t SECOND_US = 1000000;
  static constexpr int64_t FIRST_BACKOFF_US = 32 * SECOND_US;
  static constexpr int64_t MAX_BACKOFF_US = 3600 * SECOND_US;
  static constexpr int64_t REPLACEMENT_WINDOW_US = 3600 * SECOND_US;
  static constexpr int64_t REFRESH_US = 14LL * 86400 * SECOND_US;
  static constexpr int BAD_SELECTIONS = 4;

  bool resolvable_(int slot) const;  // a configured name whose source can be replaced
  bool due_(int slot, int64_t now) const;
  bool in_use_(int self, const IpAddress &a) const;
  // SPEC 7.2: queues a replacement lookup unless the rate limit's window holds it back. True when queued.
  bool replace_(int slot, int64_t now, bool flip_family);
  // The address a result gives the slot (unset: none), from `start` on, wrapping.
  IpAddress pick_(int slot, const ResolvedAddresses &r, int start, int *skipped) const;

  Slot slots_[SLOTS]{};
  RandomSource *rng_{nullptr};
  bool busy_{false};
  int current_{-1};
  Pending current_kind_{Pending::PENDING_NONE};
  int64_t current_started_{0};
  int64_t next_replacement_{0};
  int64_t last_refresh_{0};
};

}  // namespace esphome::ntp::core
