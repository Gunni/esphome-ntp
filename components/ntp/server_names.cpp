#include "server_names.h"

#include "reset.h"

namespace esphome::ntp::core {

void ServerNames::init(RandomSource *rng, int64_t now) {
  reset_in_place(this);
  this->rng_ = rng;
  this->last_refresh_ = now;
}

void ServerNames::add_name(int slot, const char *name, int64_t now) {
  Slot &s = this->slots_[slot];
  s = Slot{};
  s.name = name;
  s.kind = IpAddress::parse(name, &s.literal) ? Kind::KIND_LITERAL : Kind::KIND_HOSTNAME;
  s.looked_up = now;
}

void ServerNames::add_address(int slot, const IpAddress &addr) {
  Slot &s = this->slots_[slot];
  s = Slot{};
  s.kind = Kind::KIND_ADDRESS;
  s.addr = addr;
}

void ServerNames::remove(int slot) {
  this->slots_[slot] = Slot{};
  if (this->busy_ && this->current_ == slot)
    this->current_ = -1;  // its result, when it comes, is for nobody
}

bool ServerNames::resolvable_(int slot) const {
  const Slot &s = this->slots_[slot];
  return s.kind == Kind::KIND_HOSTNAME && s.addr.valid();
}

bool ServerNames::due_(int slot, int64_t now) const {
  const Slot &s = this->slots_[slot];
  if (s.kind != Kind::KIND_HOSTNAME && s.kind != Kind::KIND_LITERAL)
    return false;
  if (!s.addr.valid())
    return now >= s.retry_at;
  return s.pending != Pending::PENDING_NONE;
}

bool ServerNames::next_lookup(int64_t now, bool connected, bool prefer_ipv6, Lookup *out) {
  if (this->busy_ || !connected)
    return false;
  for (int i = 0; i < SLOTS; i++) {
    if (!this->due_(i, now))
      continue;
    Slot &s = this->slots_[i];
    this->busy_ = true;
    this->current_ = i;
    this->current_kind_ = s.addr.valid() ? s.pending : Pending::PENDING_NONE;
    this->current_started_ = now;
    s.looked_up = now;
    out->slot = i;
    out->name = s.name;
    out->prefer_ipv6 = prefer_ipv6 != s.flip_family;
    return true;
  }
  return false;
}

bool ServerNames::in_use_(int self, const IpAddress &a) const {
  for (int j = 0; j < SLOTS; j++) {
    const Slot &o = this->slots_[j];
    if (j == self || o.kind == Kind::KIND_NONE)
      continue;
    if (o.addr == a || (o.kind == Kind::KIND_LITERAL && o.literal == a))
      return true;
  }
  return false;
}

IpAddress ServerNames::pick_(int slot, const ResolvedAddresses &r, int start, int *skipped) const {
  const IpAddress current = this->slots_[slot].addr;
  for (int k = 0; k < r.count; k++) {
    const IpAddress &a = r.addr[(start + k) % r.count];
    if (a == current)
      continue;
    if (this->in_use_(slot, a)) {
      (*skipped)++;
      continue;
    }
    return a;
  }
  return IpAddress{};
}

ServerNames::Outcome ServerNames::on_result(ResolveState state, const ResolvedAddresses &result) {
  Outcome o;
  const int slot = this->current_;
  this->busy_ = false;
  this->current_ = -1;
  if (slot < 0)
    return o;  // the slot went away meanwhile
  Slot &s = this->slots_[slot];
  o.slot = slot;
  o.previous = s.addr;
  const bool done = state == ResolveState::RESOLVE_STATE_DONE && result.count > 0;

  if (this->current_kind_ == Pending::PENDING_NONE) {
    // A first lookup: the first address of the answer that nobody else has.
    const IpAddress a = done ? this->pick_(slot, result, 0, &o.skipped) : IpAddress{};
    if (a.valid()) {
      s.addr = a;
      s.failures = 0;
      o.changed = true;
    } else {
      // Retried with a back-off per name, from this lookup's start: one name's failures don't delay another's.
      s.failures++;
      int64_t backoff = FIRST_BACKOFF_US;
      for (int k = 1; k < s.failures && backoff < MAX_BACKOFF_US; k++)
        backoff *= 2;
      s.retry_at = this->current_started_ + (backoff < MAX_BACKOFF_US ? backoff : MAX_BACKOFF_US);
      o.failed = true;
      o.log_failure = s.failures == 1;
    }
    o.address = s.addr;
    return o;
  }

  // A replacement or refresh is tried once, whatever comes of it. It starts at a random position in the answer
  // (so that a pair of bad servers isn't retried forever); a refresh keeps an address the answer still has.
  const bool refresh = s.pending == Pending::PENDING_REFRESH;
  s.pending = Pending::PENDING_NONE;
  o.replacement = true;
  if (done && !(refresh && result.contains(s.addr))) {
    const int start = int(this->rng_->next_u32() % uint32_t(result.count));
    const IpAddress a = this->pick_(slot, result, start, &o.skipped);
    if (a.valid()) {
      s.addr = a;
      o.changed = true;
    }
  }
  o.address = s.addr;
  return o;
}

bool ServerNames::replace_(int slot, int64_t now, bool flip_family) {
  Slot &s = this->slots_[slot];
  if (!this->resolvable_(slot) || s.pending != Pending::PENDING_NONE)
    return false;
  // At most one replacement per randomised window, across all slots; one inside it is dropped (and raised again by
  // the next bad poll or selection).
  if (now < this->next_replacement_)
    return false;
  this->next_replacement_ = now + int64_t(this->rng_->next_unit() * double(REPLACEMENT_WINDOW_US));
  s.pending = Pending::PENDING_REPLACE;
  // lwIP returns one family per lookup: a server reachable only over the other family must get a turn.
  if (flip_family)
    s.flip_family = !s.flip_family;
  return true;
}

void ServerNames::on_poll(int slot, uint8_t known_reach, int reach_size, int64_t now) {
  if (known_reach == 0 && reach_size >= 8)
    this->replace_(slot, now, true);
}

void ServerNames::on_selection(int slot, SelectState state, SourceStatus status, int64_t now) {
  Slot &s = this->slots_[slot];
  const bool bad =
      state == SelectState::SELECT_STATE_FALSETICKER ||
      (state == SelectState::SELECT_STATE_NOT_CANDIDATE &&
       (status == SourceStatus::SOURCE_STATUS_BAD_DISTANCE || status == SourceStatus::SOURCE_STATUS_JITTERY));
  if (!bad) {
    s.bad = 0;
    return;
  }
  if (++s.bad >= BAD_SELECTIONS && this->replace_(slot, now, false))
    s.bad = 0;
}

void ServerNames::on_reply(int64_t now) {
  if (now - this->last_refresh_ < REFRESH_US)
    return;
  this->last_refresh_ = now;
  // The name resolved longest ago, so that a long-lived device follows a pool's rotation.
  int oldest = -1;
  for (int i = 0; i < SLOTS; i++) {
    const Slot &s = this->slots_[i];
    if (!this->resolvable_(i) || s.pending != Pending::PENDING_NONE || (this->busy_ && this->current_ == i))
      continue;
    if (oldest < 0 || s.looked_up < this->slots_[oldest].looked_up)
      oldest = i;
  }
  if (oldest >= 0)
    this->slots_[oldest].pending = Pending::PENDING_REFRESH;
}

}  // namespace esphome::ntp::core
