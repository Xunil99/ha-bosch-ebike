#pragma once

// The bond sync protocol logic (see esphome/SHARED_IDENTITY.md, "Automatic sync
// between bridges"): what to send when, which received entries to apply, how a
// local change is recognized and recorded.
//
// Like bond_sync_proto.h this file has no ESPHome and no NimBLE includes. Every
// outside effect (the bond store, the network, the clock, the preference, the
// log) goes through the small CoreHost interface below, so tests/esphome/ can
// run the real logic on a host with fakes behind that interface and let several
// bridges talk to each other. BondSync (bond_sync.cpp) is the implementation of
// CoreHost on the device. Duplicated in the sibling component (the two cannot
// share source files); keep both copies identical apart from the namespace.

#include "bond_sync_proto.h"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <memory>
#include <new>
#include <string>

namespace esphome {
namespace bosch_ebike_ldi_dual {
namespace bond_sync {

enum class ApplyResult : uint8_t {
  APPLIED,   // done
  DEFERRED,  // that bike is connected: try again later
  FAILED,    // a store operation failed: try again a few times
  INVALID,   // the entry cannot be used on this bridge: drop it
  STORE_FULL,  // the bond store has no room for a new bond: drop it, say so (limited)
  WRITE,     // (sync_check_write only) the checks passed and the store differs: write it
};

enum class Level : uint8_t { DEBUG, INFO, WARN, ERROR };

// What the bridge component provides for the bond store. All methods run on the
// ESPHome main loop task, never on the NimBLE host task.
class StoreHost {
 public:
  virtual ~StoreHost() = default;
  // True once the NimBLE host has synced; before that the store must not be
  // touched.
  virtual bool sync_ready() = 0;
  // Every bond in the store that has both records, with its slot (NO_SLOT if
  // it has none). False if the store cannot be read now.
  virtual bool sync_collect(std::vector<LocalBike> &out) = 0;
  // Everything that decides whether `e` can be written, without touching the
  // store: INVALID, DEFERRED (the bike is connected), STORE_FULL, APPLIED (the
  // store holds exactly these records already), WRITE (go ahead), FAILED.
  virtual ApplyResult sync_check_write(const Entry &e) = 0;
  // Writes one bike's records into the store (not its slot), after a WRITE.
  // APPLIED, or FAILED with the old records put back as far as possible.
  virtual ApplyResult sync_write(const Entry &e) = 0;
  // Deletes one bike's bond and its slot assignment. APPLIED if it is gone,
  // also when there was nothing to delete.
  virtual ApplyResult sync_remove(const uint8_t *addr) = 0;
  // Number of eBike slots this component has (1 = no slot handling needed).
  virtual int sync_slots() = 0;
  // Puts the bikes into the slots the table resolves to (two-bike component).
  virtual ApplyResult sync_assign_slots(const std::vector<SlotAssign> &assign) = 0;
  // After a batch of writes/deletes: refresh advertising (the whitelist).
  virtual void sync_done() = 0;
  // A link exists that is not encrypted yet, so a pairing may be under way.
  virtual bool sync_pairing_in_progress() = 0;
};

// What the protocol logic needs on top: network, clock, persistence, log.
class CoreHost : public StoreHost {
 public:
  // Wall clock in seconds since 1970, 0 if there is none or it is not valid.
  virtual uint32_t sync_unix_time() = 0;
  // A time source is configured (its time may not be valid yet).
  virtual bool sync_has_time_source() = 0;
  virtual void sync_random(uint8_t *out, size_t len) = 0;
  virtual size_t sync_peer_count() = 0;
  // IPv4 address (network order) of peer `i`, 0 while it is not resolved.
  virtual uint32_t sync_peer_ip(size_t i) = 0;
  // False if there is no socket or the send failed.
  virtual bool sync_send(uint32_t ip, const uint8_t *data, size_t len) = 0;
  // `flush`: write to flash now, not at the next ESPHome flash interval. False
  // if it could not be saved.
  virtual bool sync_save(const Table &t, bool flush) = 0;
  virtual void sync_log(Level level, const char *msg) = 0;
};

// Wrap-safe "has `at` passed", for a time that is set shortly before it is used:
// one more than 2^31 ms (24.9 days) ago counts as still to come. For "how long
// ago was it", with no limit on the age, compare `now - since` instead.
inline bool due(uint32_t now, uint32_t at) { return (int32_t) (now - at) >= 0; }

// "At most once per period per sender", for log lines and replies; a small
// table, the oldest sender is forgotten first.
class RateTable {
 public:
  bool allow(uint32_t ip, uint32_t now, uint32_t period_ms) {
    S *slot = nullptr;
    for (S &s : this->s_) {
      if (s.used && s.ip == ip) {
        slot = &s;
        break;
      }
    }
    if (slot != nullptr) {
      if (now - slot->at < period_ms) return false;
    } else {
      for (S &s : this->s_) {
        if (!s.used) {
          slot = &s;
          break;
        }
      }
      if (slot == nullptr) {
        slot = &this->s_[0];
        for (S &s : this->s_) {
          if (now - s.at > now - slot->at) slot = &s;
        }
      }
    }
    slot->used = true;
    slot->ip = ip;
    slot->at = now;
    return true;
  }

 private:
  struct S {
    uint32_t ip{0};
    uint32_t at{0};
    bool used{false};
  };
  S s_[4];
};

// "At most once per period" for one log line that would otherwise repeat on
// every resend.
struct Limit {
  bool used{false};
  uint32_t at{0};
  bool allow(uint32_t now, uint32_t period_ms) {
    if (this->used && now - this->at < period_ms) return false;
    this->used = true;
    this->at = now;
    return true;
  }
};

// "At most four per period" over all senders. Goes on top of a RateTable where
// anybody can send with invented addresses, which push each other out of that
// small table.
struct LogCap {
  Limit l[4];
  bool allow(uint32_t now, uint32_t period_ms) {
    for (Limit &x : this->l)
      if (x.allow(now, period_ms)) return true;
    return false;
  }
};

class Core {
 public:
  // Wait before the first look at the store after mark_dirty(): a pairing
  // writes its records over a second or so after the encryption event.
  static constexpr uint32_t DIRTY_DELAY_MS = 3000;
  // A changed store must be seen twice this far apart before it is committed.
  static constexpr uint32_t CONFIRM_MS = 1500;
  // A bridge that has not joined yet keeps a local change to itself for up to
  // this many resend intervals of network time, to hear the others first (see
  // join_waiting_()).
  static constexpr uint32_t JOIN_INTERVALS = 3;
  // After a re-pairing request or a connection that dropped while pairing, a
  // bond that is missing or a bond that shows up is not touched for this long:
  // the pairing may still complete and bring its own bond. Longer than the
  // Security Manager's own 30 s pairing timeout, which also covers a
  // confirmation on the bike's display. While a link that is not encrypted yet
  // exists, the hold goes on.
  static constexpr uint32_t PAIRING_HOLD_MS = 35 * 1000;
  static constexpr uint32_t LINK_HOLD_CAP_MS = 120 * 1000;
  static constexpr uint32_t REPLY_MIN_MS = 5 * 1000;
  // At least this long between two answers to one bridge (see on_datagram): a
  // handshake of a few round trips finishes within a second, and a replaying
  // attacker can cause only a handful of datagrams per second and bridge.
  static constexpr uint32_t ANSWER_MIN_MS = 250;
  static constexpr size_t MAX_PEERS = 8;
  static constexpr uint32_t JOIN_STEP_CAP_MS = 10 * 1000;
  static constexpr uint32_t LOG_LIMIT_MS = 60 * 1000;
  static constexpr uint32_t APPLY_DEFER_RETRY_MS = 500;
  static constexpr uint32_t APPLY_FAIL_RETRY_MS = 10 * 1000;
  static constexpr uint8_t APPLY_MAX_FAILURES = 3;
  static constexpr uint32_t BACKOFF_START_MS = 60 * 1000;
  static constexpr uint32_t BACKOFF_MAX_MS = 60 * 60 * 1000;
  static constexpr uint8_t UNPROVEN_PER_SECOND = 10;
  static constexpr uint32_t NO_PEER_RETRY_MS = 2000;
  // A received generation this close to the top of the u32 range is refused:
  // no change could be made above it any more.
  static constexpr uint32_t GEN_LIMIT = UINT32_MAX - (1u << 20);
  static constexpr uint32_t TIME_AHEAD_S = 24 * 3600;
  static constexpr uint32_t TIME_WARN_MS = 10 * 60 * 1000;

  Core(CoreHost *host, uint8_t kind) : host_(host), kind_(kind) {}

  void set_identity(const uint8_t *mac) { std::memcpy(this->own_mac_, mac, 6); }
  void set_key(const uint8_t *key) { std::memcpy(this->key_, key, KEY_LEN); }
  void set_interval_ms(uint32_t ms) { this->interval_ms_ = ms; }
  // The persisted table, if there was one. A bridge without (first boot with
  // sync, an erased flash, a preference layout from another firmware) has not
  // joined yet.
  void load(const Table &t, bool loaded) {
    this->table_ = t;
    this->loaded_ = loaded;
  }
  // The static `bonds:` import ran at this boot, with this bond (its peer and
  // own record in the export layout): a store record equal to it is the seed
  // (generation 0, zero origin), not a local change. Before ensure_baseline().
  void add_seed(const uint8_t *peer, const uint8_t *our) {
    SeedRec s;
    std::memcpy(s.addr, peer, ADDR_LEN);
    s.hash = record_hash(peer, our);
    this->seeds_.push_back(s);
  }
  // The bond store may have changed. Safe from the NimBLE host task: it only
  // sets a flag; loop() does the work.
  void mark_dirty() { this->dirty_.store(true); }
  // A pairing is under way or just failed (re-pairing request, a connection
  // that dropped before encryption): hold back recording a deletion for a
  // moment. Safe from the NimBLE host task.
  void note_pairing_activity(uint32_t now) {
    // One word, 0 = no hold: the deadline wraps like millis() does, and a
    // separate "is set" flag could not be told apart from an old deadline.
    uint32_t d = now + PAIRING_HOLD_MS;
    this->hold_deadline_.store(d == 0 ? 1 : d);
  }

  // The user deleted a bond here (clear_bonding): the only way a bike gets a
  // tombstone. Main loop only, after the bond is gone from the store. A bond
  // that vanished any other way (missing at boot, a failed re-pairing, the
  // stack evicting the oldest bond, a delete while `sync:` was not in the
  // firmware) is not a deletion; the other bridges send it back.
  void note_deleted(uint32_t now, const uint8_t *addr);
  // Every bond was cleared.
  void note_deleted_all(uint32_t now);

  const Table &table() const { return this->table_; }
  uint32_t clock() const { return this->table_.clock; }
  bool baseline_done() const { return this->baseline_done_; }
  size_t pending_count() const { return this->pending_.size(); }
  size_t peer_count() const {
    size_t n = 0;
    for (const auto &q : this->peers_) n += q ? 1 : 0;
    return n;
  }
  bool local_check_pending() const {
    return this->dirty_.load() || this->check_scheduled_ || this->candidate_valid_ || !this->deleted_.empty();
  }

  // Records the store as the starting point on the first boot (not a change).
  // Called by the component before it reads datagrams.
  void ensure_baseline(uint32_t now);
  // One authenticated-or-not datagram from `src_ip` (network order).
  void on_datagram(uint32_t now, uint32_t src_ip, const char *src_text, const uint8_t *data, size_t len);
  // `online`: the socket exists, so sending is possible. `link`: the network
  // connection is up (it can drop and come back with the socket staying).
  void loop(uint32_t now, bool online, bool link);

 protected:
  enum class Check : uint8_t { UNCHANGED, PENDING, COMMITTED, NOT_READY };
  struct Buffers {
    uint8_t plain[MAX_PAYLOAD];
    uint8_t tx[MAX_DATAGRAM];
  };
  // A session of another bridge that has not proved itself yet (see
  // on_datagram()): our challenge to it and what to answer.
  struct Cand {
    bool used{false};
    uint64_t session{0};
    uint64_t my_token{0};  // our challenge to it
    uint32_t seen{0};
  };
  // What we know about one other bridge (RAM only), for the replay protection
  // in on_datagram(). `session` and what goes with it are the PROVEN session;
  // a datagram of another session only touches `cand`.
  struct Peer {
    bool known{false};  // `session` is proven
    uint8_t mac[6]{};
    uint32_t ip{0};     // where an accepted datagram came from, network order
    uint32_t seen{0};   // peer_tick_ at the last datagram, for the oldest-first eviction
    uint64_t session{0};
    bool counter_set{false};
    uint32_t counter{0};
    uint64_t my_token{0};     // our challenge to it
    uint64_t their_token{0};  // its challenge to us
    bool owe{false};          // it is owed an answer, sent as soon as the limit allows
    Limit answered;
    Cand cand[3];
  };

  void log_(Level level, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
  bool buffers_();
  void request_check_(uint32_t now, uint32_t delay_ms);
  Check check_local_change_(uint32_t now, std::vector<LocalBike> &cur);
  bool join_waiting_();
  bool hold_active_(uint32_t now, uint32_t &remaining);
  bool gen_ok_(uint32_t gen) const { return gen <= GEN_LIMIT; }
  bool peer_behind_(uint32_t hdr_clock, const std::vector<Entry> &remote, const std::vector<LocalBike> &cur) const;
  bool takes_(const Meta *l, const Entry &e, const std::vector<LocalBike> &cur, bool may_restore) const;
  bool is_deleted_here_(const uint8_t *addr) const;
  bool merge_(uint32_t now, uint32_t src_ip, const char *src, const Header &hdr, size_t plen);
  void commit_deleted_(uint32_t now);
  void send_owed_(uint32_t now);
  void process_pending_(uint32_t now);
  void assign_slots_(uint32_t now);
  uint64_t random64_();
  Peer *peer_(const uint8_t *mac);
  Cand &cand_(Peer &p, uint64_t session);
  const Peer *peer_by_ip_(uint32_t ip) const;
  bool prepare_(uint32_t now, const std::vector<LocalBike> &cur);
  bool send_to_(uint32_t ip, uint64_t token, uint64_t echo);
  bool arm_applying_(const Meta &meta);
  void settle_applying_(uint32_t now);
  bool backed_off_(uint32_t now, const Meta &m) const;
  void back_off_(uint32_t now, const uint8_t *addr, const Meta &m);
  bool unproven_ok_(uint32_t now, uint32_t ip);
  void answer_unproven_(uint32_t now, uint32_t src_ip, uint64_t my_token, uint64_t their_token);
  bool collect_(uint32_t now, std::vector<LocalBike> &cur);
  bool is_seed_(const LocalBike &b) const;
  void answer_(uint32_t now, uint32_t ip, uint64_t token, uint64_t echo);
  void mark_deleted_(const uint8_t *addr);

  unsigned send_all_(uint32_t now, const std::vector<LocalBike> &cur);
  void send_state_(uint32_t now, bool local_change);
  bool save_(bool flush) { return this->host_->sync_save(this->table_, flush); }

  CoreHost *host_;
  uint8_t kind_;
  uint8_t own_mac_[6]{};
  uint8_t key_[KEY_LEN]{};
  uint32_t interval_ms_{60000};
  std::unique_ptr<Buffers> buf_;

  Table table_;
  bool loaded_{false};
  std::vector<SeedRec> seeds_;
  bool baseline_done_{false};
  bool join_logged_{false};
  // Network time spent without having joined; the wait for a peer ends when it
  // reaches JOIN_INTERVALS resend intervals. Counted, not a deadline: without a
  // network a local change just waits, and millis() wrapping cannot matter.
  uint32_t join_link_ms_{0};
  uint32_t last_loop_at_{0};
  bool join_over_{false};  // latched for this boot
  std::vector<std::array<uint8_t, ADDR_LEN>> conflict_warned_;
  // Bonds the user deleted that wait for their tombstone (the bridge is still
  // joining), so a received bond for them is not taken back meanwhile.
  std::vector<std::array<uint8_t, ADDR_LEN>> deleted_;

  // A changed store must be seen twice, CONFIRM_MS apart, before it counts, so
  // a half-written bond (our record there, peer record not yet) in the middle
  // of a pairing is not recorded or sent.
  std::atomic<bool> dirty_{false};
  std::atomic<uint32_t> hold_deadline_{0};
  bool link_hold_set_{false};
  uint32_t link_hold_since_{0};
  bool check_scheduled_{false};
  uint32_t check_at_{0};
  bool candidate_valid_{false};
  uint32_t candidate_fp_{0};
  uint32_t candidate_since_{0};

  uint32_t next_send_at_{0};
  bool next_send_set_{false};
  bool was_online_{false};

  // Received entries that beat ours and wait to be applied (deferred while their
  // bike is connected, or while a local change has to be recorded first).
  std::vector<Entry> pending_;
  std::string pending_src_;
  uint32_t pending_retry_at_{0};
  uint32_t settle_at_{0};
  uint8_t pending_failures_{0};
  // A write that keeps failing (a full or broken flash) is not tried again at
  // every datagram: after giving up, the same version of that bike waits twice
  // as long each round, up to an hour. A newer version, or a success, ends it.
  struct Backoff {
    bool used{false};
    Meta meta{};
    uint32_t since{0};
    uint32_t wait_ms{0};
  };
  Backoff backoff_[MAX_RECORDS];
  // Answers to datagrams that have not proved themselves: at most this many a
  // second in all, except to addresses of bridges we know (see unproven_ok_()).
  uint32_t unproven_at_{0};
  uint8_t unproven_n_{0};
  bool unproven_used_{false};
  bool pending_defer_logged_{false};
  bool slots_dirty_{false};
  uint32_t slots_retry_at_{0};

  // Replay protection: our session, a counter over everything we send, and
  // what we know about the others.
  uint64_t session_{0};
  uint32_t tx_counter_{0};
  uint32_t peer_tick_{0};
  std::unique_ptr<Peer> peers_[MAX_PEERS];  // allocated when a bridge is first heard
  size_t tx_len_{0};  // the payload prepare_() put into buf_->plain

  RateTable auth_log_, kind_log_, clock_log_, ahead_log_, payload_log_, reply_limit_, stale_limit_, stale_token_limit_;
  Limit oversize_log_, time_warn_, full_log_, invalid_log_;
  LogCap auth_cap_, junk_cap_, kind_cap_, answer_cap_;
};

// ---- Implementation ---------------------------------------------------------

inline void Core::log_(Level level, const char *fmt, ...) {
  char msg[192];
  va_list ap;
  va_start(ap, fmt);
  std::vsnprintf(msg, sizeof msg, fmt, ap);
  va_end(ap);
  this->host_->sync_log(level, msg);
}

inline bool Core::buffers_() {
  if (!this->buf_) this->buf_.reset(new (std::nothrow) Buffers());
  return (bool) this->buf_;
}

inline void Core::request_check_(uint32_t now, uint32_t delay_ms) {
  uint32_t at = now + delay_ms;
  // Never push an earlier check back.
  if (!this->check_scheduled_ || !due(at, this->check_at_)) {
    this->check_scheduled_ = true;
    this->check_at_ = at;
  }
}

// Fingerprint of what the store holds (addresses and record hashes), to see
// that a changed store is still the same change a moment later.
inline uint32_t store_fingerprint(std::vector<LocalBike> cur) {
  std::sort(cur.begin(), cur.end(),
            [](const LocalBike &a, const LocalBike &b) { return std::memcmp(a.addr, b.addr, ADDR_LEN) < 0; });
  uint32_t h = 2166136261u;
  for (const LocalBike &b : cur) {
    uint32_t r = record_hash(b.peer, b.our);
    h = fnv1(b.addr, ADDR_LEN, h);
    h = fnv1(reinterpret_cast<const uint8_t *>(&r), sizeof r, h);
  }
  return h;
}

// A bridge that has not joined yet and pairs a bike before it has heard from
// the others would give it a generation that may be older than what the others
// hold, and the pairing would then lose everywhere. So its first local change
// waits for the first datagram of an authenticated peer that has finished
// joining itself (which moves the clock above everything that peer knows), or
// for JOIN_INTERVALS resend intervals of network time without one, and is
// recorded then. Two bridges that are both new only wait for each other's
// timeout: with erased flash on several bridges at once, only `time_id` makes
// the order right. "Joined" is saved with the table, so a reboot neither makes
// a bridge that never got on the network look settled, nor a settled one new.
inline bool Core::join_waiting_() {
  if (this->join_over_ || this->table_.joined || this->join_link_ms_ >= JOIN_INTERVALS * this->interval_ms_) {
    this->join_over_ = true;
    return false;
  }
  return true;
}

inline bool Core::hold_active_(uint32_t now, uint32_t &remaining) {
  // A link that is not encrypted yet may still turn into a bond.
  if (this->host_->sync_pairing_in_progress()) {
    // Capped: a link that never encrypts must not block incoming entries for
    // as long as it lasts. 2 min is well above the 30 s SM timeout.
    if (!this->link_hold_set_) {
      this->link_hold_set_ = true;
      this->link_hold_since_ = now;
    }
    if (now - this->link_hold_since_ < LINK_HOLD_CAP_MS) {
      remaining = 1000;
      return true;
    }
  } else {
    this->link_hold_set_ = false;
  }
  const uint32_t d = this->hold_deadline_.load();
  if (d == 0) return false;
  if (due(now, d)) {
    // Over. Cleared, or the deadline would come round again when millis() wraps.
    uint32_t expect = d;
    this->hold_deadline_.compare_exchange_strong(expect, 0);
    return false;
  }
  remaining = d - now;
  return true;
}

// Does the sender hold less than we do? Then it gets our state right away, so
// a bridge that just joined or came back learns it within a moment instead of
// at the next resend. "Less" = a lower clock, an entry of ours it lacks (not a
// tombstone: a bridge that never knew a bike has no use for its tombstone; a
// bond that is missing here is not in our entries and does not count, so a
// bridge that has lost one is answered by those that still have it), or an
// older version of one.
inline bool Core::peer_behind_(uint32_t hdr_clock, const std::vector<Entry> &remote,
                               const std::vector<LocalBike> &cur) const {
  if (hdr_clock < this->table_.clock) return true;
  for (const Meta &m : this->table_.e) {
    // A bond that is missing here is not in what we send, so the sender cannot
    // be behind on it.
    if (!m.tomb && find_bike(cur, m.addr) == nullptr) continue;
    const Entry *r = nullptr;
    for (const Entry &e : remote)
      if (std::memcmp(e.meta.addr, m.addr, ADDR_LEN) == 0) r = &e;
    if (r == nullptr) {
      if (!m.tomb) return true;
      continue;
    }
    if (compare_version(m, r->meta) > 0) return true;
  }
  return false;
}

// Does a received entry replace what we hold? A greater version does. A bond
// we lost does too when the version is the same or newer than ours: our entry
// is live, its bond is not in the store, and the sender has it (differs() says
// why a bond can be missing). Not while a pairing may be under way (the bond
// that shows up could be the new one). A bike the user just deleted here and
// whose tombstone waits for the join is not a case for this: process_pending_()
// does not apply anything while such a deletion is waiting (local_check_pending()).
inline bool Core::takes_(const Meta *l, const Entry &e, const std::vector<LocalBike> &cur, bool may_restore) const {
  if (remote_wins(l, e.meta)) return true;
  if (!may_restore || l == nullptr || l->tomb || e.meta.tomb || find_bike(cur, e.meta.addr) != nullptr) return false;
  // Equal or newer than ours by (generation, origin); the record hash is left
  // out, a bond we do not have cannot disagree with ours.
  return l->gen != e.meta.gen ? l->gen < e.meta.gen : std::memcmp(l->origin, e.meta.origin, 6) <= 0;
}

inline bool Core::is_deleted_here_(const uint8_t *addr) const {
  for (const auto &a : this->deleted_)
    if (std::memcmp(a.data(), addr, ADDR_LEN) == 0) return true;
  return false;
}

inline bool Core::is_seed_(const LocalBike &b) const {
  for (const SeedRec &s : this->seeds_)
    if (s.hash == record_hash(b.peer, b.our) && std::memcmp(s.addr, b.addr, ADDR_LEN) == 0) return true;
  return false;
}

// What the store holds, as far as it counts as a candidate for a local change:
//  - the bike of a write that was cut off is left out until settle_applying_()
//    has dealt with it (the next check then sees a bond paired since), and
//  - a bond that equals the `bonds:` seed while the group has deleted that bike
//    is one the static import brought back (a firmware without `sync:` in
//    between): it is removed again, the tombstone stays. If that has to wait
//    (the bike is connected), the bond is left out and the removal is tried
//    again; meanwhile it is not a pairing.
inline bool Core::collect_(uint32_t now, std::vector<LocalBike> &cur) {
  if (!this->host_->sync_collect(cur)) return false;
  bool removed = false;
  for (size_t i = 0; i < cur.size();) {
    const LocalBike &b = cur[i];
    const Meta *m = this->table_.find(b.addr);
    const bool limbo = this->table_.applying && std::memcmp(b.addr, this->table_.apply_addr, ADDR_LEN) == 0;
    const bool stale = m != nullptr && m->tomb && this->is_seed_(b);
    if (stale) {
      if (this->host_->sync_remove(b.addr) == ApplyResult::APPLIED)
        removed = true;
      else
        this->request_check_(now, 1000);
    }
    if (limbo || stale)
      cur.erase(cur.begin() + i);
    else
      i++;
  }
  if (removed) this->host_->sync_done();
  return true;
}

inline void Core::ensure_baseline(uint32_t now) {
  if (this->baseline_done_ || !this->host_->sync_ready()) return;
  if (this->loaded_ && this->table_.applying) {
    this->settle_at_ = now + APPLY_DEFER_RETRY_MS;
    this->settle_applying_(now);
  }
  std::vector<LocalBike> cur;
  if (!this->collect_(now, cur)) return;
  if (!this->loaded_) {
    unsigned others = 0;
    for (const LocalBike &b : cur) others += this->is_seed_(b) ? 0 : 1;
    // First boot with sync on a bridge that already has bonds, or the saved
    // state was lost (flash erased, or it is of another layout than this
    // firmware's). Either way those bonds are all we know about.
    if (others > 0)
      this->log_(Level::WARN,
                 "Bond sync: no saved sync state, but the store holds %u bond(s) that are not from `bonds:`; taking them "
                 "as the starting point (generation 0, they lose against anything the other bridges hold)",
                 others);
  }
  // The store as it is becomes generation 0, which every real change beats.
  // It is not a change and does not move the clock, so several fresh bridges
  // flashed with the same seed do not fight over it.
  const bool changed = baseline(this->table_, cur, this->seeds_, !this->loaded_, this->own_mac_);
  if (changed || !this->loaded_) {
    this->save_(true);
    this->log_(Level::INFO, "Bond sync: starting with %u bike(s), clock %u", (unsigned) cur.size(),
               (unsigned) this->table_.clock);
  }
  this->loaded_ = true;
  // A saved table that the store does not match: the normal check decides whether
  // that is a change (a pairing made before the reboot).
  if (differs(this->table_, cur)) this->request_check_(now, 0);
  this->baseline_done_ = true;
  this->last_loop_at_ = now;
  this->next_send_set_ = true;
  this->next_send_at_ = now;
  // A slot move that was still waiting at the last shutdown must not get lost.
  this->assign_slots_(now);
}

inline Core::Check Core::check_local_change_(uint32_t now, std::vector<LocalBike> &cur) {
  if (!this->collect_(now, cur)) {
    this->request_check_(now, 1000);
    return Check::NOT_READY;
  }
  // A bond that comes back after its deletion was recorded (a late write of the
  // stack, or a delete that did not reach the store) is not a pairing: delete
  // it again instead of turning the tombstone into a live record.
  uint32_t remaining = 0;
  const bool holding = this->hold_active_(now, remaining);
  // (not while a pairing may be under way: the bond that shows up could be its)
  auto left = leftovers(this->table_, cur);
  if (holding && !left.empty()) {
    this->request_check_(now, remaining < 1000 ? 1000 : remaining);
    left.clear();
  }
  if (!left.empty()) {
    bool removed = false;
    for (const auto &a : left) {
      if (this->host_->sync_remove(a.data()) == ApplyResult::APPLIED) removed = true;
    }
    if (removed) {
      this->host_->sync_done();
      if (!this->collect_(now, cur)) {
        this->request_check_(now, 1000);
        return Check::NOT_READY;
      }
    }
  }
  if (!differs(this->table_, cur)) {
    this->candidate_valid_ = false;
    return Check::UNCHANGED;
  }
  const uint32_t fp = store_fingerprint(cur);
  if (!this->candidate_valid_ || this->candidate_fp_ != fp) {
    this->candidate_valid_ = true;
    this->candidate_fp_ = fp;
    this->candidate_since_ = now;
    this->request_check_(now, CONFIRM_MS);
    return Check::PENDING;
  }
  if (now - this->candidate_since_ < CONFIRM_MS) {
    this->request_check_(now, CONFIRM_MS);
    return Check::PENDING;
  }
  if (this->join_waiting_()) {
    if (!this->join_logged_) {
      this->join_logged_ = true;
      this->log_(Level::INFO, "Bond sync: waiting to hear from a peer before recording a local change");
    }
    this->request_check_(now, 1000);
    return Check::PENDING;
  }
  // A real local change: the bikes that changed get a new version, remembered
  // before anything is sent.
  commit_local(this->table_, cur, this->own_mac_, this->host_->sync_unix_time());
  this->table_.joined = true;
  this->candidate_valid_ = false;
  this->save_(true);
  this->assign_slots_(now);
  return Check::COMMITTED;
}

// ---- Deletions ----------------------------------------------------------------

inline void Core::mark_deleted_(const uint8_t *addr) {
  if (this->is_deleted_here_(addr)) return;
  std::array<uint8_t, ADDR_LEN> a;
  std::memcpy(a.data(), addr, ADDR_LEN);
  this->deleted_.push_back(a);
}

inline void Core::note_deleted(uint32_t now, const uint8_t *addr) {
  this->mark_deleted_(addr);
  this->commit_deleted_(now);
}

// All of them in one commit. The addresses are copied first: committing
// changes (and trims) the table that is being walked.
inline void Core::note_deleted_all(uint32_t now) {
  std::vector<std::array<uint8_t, ADDR_LEN>> live;
  for (const Meta &m : this->table_.e) {
    if (m.tomb) continue;
    std::array<uint8_t, ADDR_LEN> a;
    std::memcpy(a.data(), m.addr, ADDR_LEN);
    live.push_back(a);
  }
  for (const auto &a : live) this->mark_deleted_(a.data());
  this->commit_deleted_(now);
}

// Turns the deleted bikes into tombstones once the bridge has joined (or the
// wait is over). A settled bridge does it inside note_deleted(), saved with a
// flush and sent at once, so a reboot right after the button cannot lose it.
inline void Core::commit_deleted_(uint32_t now) {
  if (this->deleted_.empty() || !this->baseline_done_ || this->join_waiting_()) return;
  std::vector<LocalBike> cur;
  if (!this->host_->sync_collect(cur)) return;  // the loop tries again
  bool changed = false;
  for (const auto &a : this->deleted_) {
    // A bond that is still in the store was not deleted (the delete failed).
    if (find_bike(cur, a.data()) != nullptr) {
      this->log_(Level::WARN, "Bond sync: a bond that was to be deleted is still in the store, not recorded as deleted");
      continue;
    }
    changed |= commit_deleted(this->table_, a.data(), this->own_mac_, this->host_->sync_unix_time());
  }
  this->deleted_.clear();
  if (!changed) return;
  this->table_.joined = true;
  trim_table(this->table_, cur);
  this->save_(true);
  this->assign_slots_(now);
  this->next_send_set_ = true;
  this->next_send_at_ = now;
}

// ---- Receive ----------------------------------------------------------------

inline uint64_t Core::random64_() {
  uint8_t b[8];
  uint64_t v = 0;
  for (int i = 0; i < 4 && v == 0; i++) {  // never 0: 0 means "none yet" on the wire
    this->host_->sync_random(b, sizeof b);
    v = detail::get_le64(b);
  }
  return v == 0 ? 1 : v;
}

inline Core::Peer *Core::peer_(const uint8_t *mac) {
  Peer *p = nullptr;
  for (auto &q : this->peers_)
    if (q && std::memcmp(q->mac, mac, 6) == 0) p = q.get();
  if (p == nullptr) {
    // A free place, else the one heard from longest ago. Reached only for a
    // datagram that decrypted, so an unauthenticated sender costs no memory.
    // An allocation that fails costs the datagram, nothing else.
    std::unique_ptr<Peer> *slot = nullptr;
    for (auto &q : this->peers_)
      if (!q) {
        slot = &q;
        break;
      }
    if (slot == nullptr) {
      slot = &this->peers_[0];
      for (auto &q : this->peers_)
        if (this->peer_tick_ - q->seen > this->peer_tick_ - (*slot)->seen) slot = &q;
    }
    std::unique_ptr<Peer> n(new (std::nothrow) Peer());
    if (!n) return nullptr;
    std::memcpy(n->mac, mac, 6);
    *slot = std::move(n);
    p = slot->get();
  }
  p->seen = ++this->peer_tick_;
  return p;
}

// The candidate for this session of a sender: the one that is already there,
// else a free one, else the one used longest ago. A new candidate gets a fresh
// random challenge.
inline Core::Cand &Core::cand_(Peer &p, uint64_t session) {
  Cand *c = nullptr;
  for (Cand &q : p.cand)
    if (q.used && q.session == session) c = &q;
  if (c == nullptr) {
    for (Cand &q : p.cand)
      if (!q.used) {
        c = &q;
        break;
      }
    if (c == nullptr) {
      c = &p.cand[0];
      for (Cand &q : p.cand)
        if (this->peer_tick_ - q.seen > this->peer_tick_ - c->seen) c = &q;
    }
    *c = Cand{};
    c->used = true;
    c->session = session;
    c->my_token = this->random64_();
  }
  c->seen = this->peer_tick_;
  return *c;
}

// Whoever an accepted datagram came from at this address (peers are configured
// by name, the datagram's source address is what we know of them).
inline const Core::Peer *Core::peer_by_ip_(uint32_t ip) const {
  for (const auto &q : this->peers_)
    if (q && q->known && q->ip == ip) return q.get();
  return nullptr;
}

// A datagram is authentic for ever once it has been recorded: the key proves
// who made it, not when. So a datagram only counts if it also proves it is
// current, with a challenge per pair of bridges (header: session, counter,
// token, echo):
//  1. A session of the sender that we have not proved yet (it rebooted, or we
//     have never heard it): we make a challenge for it, keep it in a candidate
//     slot, and use nothing else from the datagram, not the entries, the clock
//     or the flags. Our answer carries the challenge (token) and its challenge
//     (echo).
//  2. The same session with the echo being our challenge for it: it saw our
//     challenge, so the datagram is current, and the session is proven from
//     now on. Used if its counter is above the last one of that session, else
//     dropped without a word (a replay, or reordered).
//  3. The proven session with another echo: an old datagram of it. Dropped.
// Until a new session has proved itself, the proven one stays as it is, and a
// datagram that does not prove itself touches nothing but a candidate slot and
// its own answer limit: a recording replayed over and over cannot take the
// place of a session that works, nor use up its answers. The sender's challenge
// is remembered from accepted datagrams only and goes into our next datagrams
// as the echo. We answer at once when the sender needs our challenge (1) or its
// challenge is new to us; nobody answers when both are known, so the exchange
// ends by itself in a few round trips. A replayed datagram can at most start
// such an exchange; it never carries a challenge the sender will accept, so it
// can never carry state in.
inline void Core::on_datagram(uint32_t now, uint32_t src_ip, const char *src, const uint8_t *data, size_t len) {
  if (!this->baseline_done_ || !this->buffers_()) return;
  Header hdr;
  size_t plen = 0;
  OpenResult r = open(this->key_, data, len, hdr, this->buf_->plain, sizeof this->buf_->plain, plen);
  if (r == OpenResult::BAD_TAG) {
    // Wrong key on one bridge, or somebody probing the port. Rate limited per
    // sender and over all senders, so that a flood cannot fill the log.
    if (this->auth_log_.allow(src_ip, now, LOG_LIMIT_MS) && this->auth_cap_.allow(now, LOG_LIMIT_MS))
      this->log_(Level::WARN, "Datagram from %s failed authentication (different key on that bridge?)", src);
    return;
  }
  if (r == OpenResult::BAD_VERSION) {
    // A bridge on another firmware version, typically during a rollout. Needs no
    // key to send, so it shares the limits above.
    if (this->auth_log_.allow(src_ip, now, LOG_LIMIT_MS) && this->auth_cap_.allow(now, LOG_LIMIT_MS))
      this->log_(Level::INFO, "Datagram from %s uses another sync protocol version; update that bridge", src);
    return;
  }
  if (r != OpenResult::OK) {
    // Junk on the port. A cap of its own, so that it cannot hide the two lines above.
    if (this->junk_cap_.allow(now, LOG_LIMIT_MS))
      this->log_(Level::DEBUG, "Dropped datagram from %s (reason %u)", src, (unsigned) r);
    return;
  }
  if (std::memcmp(hdr.mac, this->own_mac_, 6) == 0) return;  // our own, e.g. we are in our peer list
  if (hdr.kind != this->kind_) {
    if (this->kind_log_.allow(src_ip, now, LOG_LIMIT_MS) && this->kind_cap_.allow(now, LOG_LIMIT_MS))
      this->log_(Level::WARN, "Datagram from %s comes from a %s bridge; single and dual bridges do not sync with each other",
                 src, hdr.kind == KIND_SINGLE ? "single-bike" : "dual-bike");
    return;
  }

  Peer *pp = this->peer_(hdr.mac);
  if (pp == nullptr) return;
  Peer &p = *pp;
  if (!p.known || p.session != hdr.session) {
    Cand &c = this->cand_(p, hdr.session);
    if (hdr.echo == 0 || hdr.echo != c.my_token) {
      // Not proven: it gets our challenge, nothing is used.
      this->answer_unproven_(now, src_ip, c.my_token, hdr.token);
      return;
    }
    p.known = true;
    p.session = hdr.session;
    p.counter_set = false;
    p.my_token = c.my_token;
    p.their_token = 0;
    c = Cand{};
  } else if (hdr.echo != p.my_token) {
    // Its echo is not our challenge: an old datagram of this session, or the
    // sender lost our challenge (a datagram of the handshake was lost, or we
    // answered to another address than the one it uses now). Nothing of it is
    // used, but it is given our challenge and its own back, so that its next
    // datagram proves itself; neither our idea of its address, its challenge nor
    // its counter changes.
    this->answer_unproven_(now, src_ip, p.my_token, hdr.token);
    return;
  }
  if (p.counter_set && hdr.counter <= p.counter) return;
  p.counter = hdr.counter;
  p.counter_set = true;
  p.ip = src_ip;
  bool answer = false;
  if (hdr.token != 0) {
    answer = hdr.token != p.their_token;
    p.their_token = hdr.token;
  }

  const bool behind = this->merge_(now, src_ip, src, hdr, plen);
  p.owe |= answer || (behind && this->reply_limit_.allow(src_ip, now, REPLY_MIN_MS));
  this->send_owed_(now);
}

// Answers every bridge that is owed one, at most one datagram per ANSWER_MIN_MS
// each (a session that has not proved itself has its own limit); what the limit
// holds back goes out from loop().
inline void Core::send_owed_(uint32_t now) {
  for (auto &q : this->peers_) {
    if (!q) continue;
    if (q->owe && q->answered.allow(now, ANSWER_MIN_MS)) {
      q->owe = false;
      this->answer_(now, q->ip, q->my_token, q->their_token);
    }
  }
}

// The answer to a datagram that proved nothing, to the address it came from
// (never to an address kept from before: a replay could have set that). The
// limit is per address; a datagram that carries a token has its own limit, so
// that two bridges that both changed address cannot starve each other. Whoever
// is not answered sends again.
inline void Core::answer_unproven_(uint32_t now, uint32_t src_ip, uint64_t my_token, uint64_t their_token) {
  RateTable &limit = their_token != 0 ? this->stale_token_limit_ : this->stale_limit_;
  // The cap first: invented addresses it refuses must not push a known one out of the small table.
  if (this->unproven_ok_(now, src_ip) && limit.allow(src_ip, now, ANSWER_MIN_MS))
    this->answer_(now, src_ip, my_token, their_token);
}

// One datagram with our state to `ip`.
inline void Core::answer_(uint32_t now, uint32_t ip, uint64_t token, uint64_t echo) {
  std::vector<LocalBike> cur;
  // The log line is capped, not the answer: a replayed recording gets here too.
  if (this->host_->sync_collect(cur) && this->prepare_(now, cur) && this->send_to_(ip, token, echo) &&
      this->answer_cap_.allow(now, LOG_LIMIT_MS))
    this->log_(Level::DEBUG, "Bond sync: answered a datagram, clock %u", (unsigned) this->table_.clock);
}

// The entries of a datagram that proved itself current. True if the sender
// holds less than we do.
inline bool Core::merge_(uint32_t now, uint32_t src_ip, const char *src, const Header &hdr, size_t plen) {
  std::vector<Entry> entries;
  if (!parse_payload(this->buf_->plain, plen, entries)) {
    if (this->payload_log_.allow(src_ip, now, LOG_LIMIT_MS))
      this->log_(Level::WARN, "Datagram from %s has an invalid bond list", src);
    return false;
  }
  // Every key holder is trusted, and the clock is a maximum: whatever clock a
  // peer has, ours follows it, so nobody is cut off by a clock that is wrong.
  // Only a generation at the very top of the range is refused (no change could
  // be made above it). A wall clock far in the future spreads the same way and
  // only weakens the wall-clock ordering until the real time catches up; that is
  // worth a line in the log.
  bool ok = this->gen_ok_(hdr.clock);
  for (const Entry &e : entries) ok = ok && this->gen_ok_(e.meta.gen);
  if (!ok) {
    if (this->clock_log_.allow(src_ip, now, LOG_LIMIT_MS))
      this->log_(Level::WARN, "Datagram from %s ignored: its generation is at the end of the number range", src);
    return false;
  }
  const uint32_t unix_now = this->host_->sync_unix_time();
  if (unix_now != 0) {
    uint32_t top = hdr.clock;
    for (const Entry &e : entries) top = std::max(top, e.meta.gen);
    if (top > (uint64_t) unix_now + TIME_AHEAD_S && this->ahead_log_.allow(src_ip, now, LOG_LIMIT_MS))
      this->log_(Level::WARN,
                 "Datagram from %s carries a generation more than a day ahead of our clock (a wrong clock on a bridge "
                 "that has time_id? it spreads to all bridges and only weakens the wall-clock ordering)",
                 src);
  }

  // An authenticated peer that has settled itself is there: a local change that
  // was waiting for this can be recorded now (its generation will be above
  // everything this peer knows). A peer that is still joining knows no more
  // than we do and does not count.
  if (!this->table_.joined && !(hdr.flags & FLAG_FRESH)) {
    this->table_.joined = true;
    this->join_over_ = true;
    this->save_(true);
    if (this->candidate_valid_) this->request_check_(now, 0);
  }
  std::vector<LocalBike> cur;
  const bool have_cur = this->host_->sync_collect(cur);
  const bool behind = this->peer_behind_(hdr.clock, entries, cur);

  // Whatever the sender has seen, our next change is above it.
  bool moved = this->table_.observe_gen(hdr.clock);
  for (const Entry &e : entries) moved |= this->table_.observe_gen(e.meta.gen);
  if (moved) this->save_(false);

  // Keep the entries that beat what we hold (or what is already waiting).
  uint32_t rem = 0;
  const bool may_restore = have_cur && !this->hold_active_(now, rem);
  bool any = false;
  for (const Entry &e : entries) {
    if (!this->takes_(this->table_.find(e.meta.addr), e, cur, may_restore)) continue;
    if (this->backed_off_(now, e.meta)) continue;
    bool replaced = false;
    for (Entry &p : this->pending_) {
      if (std::memcmp(p.meta.addr, e.meta.addr, ADDR_LEN) != 0) continue;
      if (compare_version(p.meta, e.meta) < 0) p = e;
      replaced = true;
    }
    if (!replaced) this->pending_.push_back(e);
    any = true;
  }
  if (any) {
    this->pending_src_ = src;
    this->pending_retry_at_ = now;
    this->pending_failures_ = 0;
    this->pending_defer_logged_ = false;
  }
  return behind;
}

// ---- Merging received entries -----------------------------------------------

// Puts the bikes into the slots the table resolves to. Run after every change of
// the table, local or received, and once after boot, so that every bridge with
// the same table ends up with the same slots.
inline void Core::assign_slots_(uint32_t now) {
  if (this->host_->sync_slots() < 2) return;
  ApplyResult r = this->host_->sync_assign_slots(resolve_slots(this->table_, this->host_->sync_slots()));
  this->slots_dirty_ = r == ApplyResult::DEFERRED || r == ApplyResult::FAILED;
  this->slots_retry_at_ = now + APPLY_DEFER_RETRY_MS;
}

inline void Core::process_pending_(uint32_t now) {
  if (this->slots_dirty_ && due(now, this->slots_retry_at_)) this->assign_slots_(now);
  if (this->pending_.empty() || !due(now, this->pending_retry_at_)) return;

  // A local change that has not been recorded yet counts first: applying
  // received entries now would silently discard it (or, mid-pairing, act on a
  // store that is half written). Its check is already scheduled; the entries
  // wait for it, and are compared with the recorded version afterwards.
  if (this->local_check_pending() || this->table_.applying) return;

  std::vector<LocalBike> cur;
  if (!this->host_->sync_collect(cur)) {
    this->pending_retry_at_ = now + APPLY_DEFER_RETRY_MS;
    return;
  }
  uint32_t rem = 0;
  const bool may_restore = !this->hold_active_(now, rem);
  size_t stored = cur.size();  // bonds really in the store, kept up to date below

  unsigned merged = 0;
  bool deferred = false, failed = false, store_changed = false, table_changed = false;
  std::vector<std::array<uint8_t, ADDR_LEN>> applied;
  std::vector<Entry> failed_entries;
  for (size_t i = 0; i < this->pending_.size();) {
    Entry &e = this->pending_[i];
    Meta *l = this->table_.find(e.meta.addr);
    // The comparison is made again: the table may have moved on while the entry waited.
    if (!this->takes_(l, e, cur, may_restore)) {
      this->pending_.erase(this->pending_.begin() + i);
      continue;
    }
    ApplyResult r = ApplyResult::APPLIED;
    bool wrote = false;
    const LocalBike *have = find_bike(cur, e.meta.addr);
    if (!e.meta.tomb && e.meta.gen == 0 && have != nullptr && record_hash(have->peer, have->our) != e.meta.vhash) {
      // Generation 0 is "what the bridge happened to hold" (a seed, or bonds from
      // before sync), not a pairing anybody made: nothing says which of two
      // different records is the working one, and overwriting the local one could
      // replace a bond that works with one that does not. Both bridges keep
      // theirs until the bike is paired again on one of them, which gets a real
      // generation and wins everywhere.
      bool known = false;
      for (const auto &a : this->conflict_warned_)
        if (std::memcmp(a.data(), e.meta.addr, ADDR_LEN) == 0) known = true;
      if (!known) {
        std::array<uint8_t, ADDR_LEN> a;
        std::memcpy(a.data(), e.meta.addr, ADDR_LEN);
        this->conflict_warned_.push_back(a);
        this->log_(Level::WARN,
                   "Bond sync: the bond for bike %02x:%02x:%02x:%02x:%02x:%02x differs between bridges; re-pair the "
                   "bike once to resolve",
                   e.meta.addr[6], e.meta.addr[5], e.meta.addr[4], e.meta.addr[3], e.meta.addr[2], e.meta.addr[1]);
      }
      this->pending_.erase(this->pending_.begin() + i);
      continue;
    }
    if (e.meta.tomb) {
      // Always asked, also when the table has no live entry for the bike: a
      // bond can sit in the store without one (a leftover, or one that was
      // never recorded), and the remove call also drops a slot assignment.
      r = this->host_->sync_remove(e.meta.addr);
      wrote = r == ApplyResult::APPLIED && have != nullptr;
    } else if (have != nullptr && record_hash(have->peer, have->our) == e.meta.vhash) {
      // The store already holds exactly these records (every bridge that was
      // upgraded from the same shared bonds): only the version moves.
    } else if (have == nullptr && stored >= MAX_RECORDS) {
      r = ApplyResult::STORE_FULL;
    } else {
      r = this->host_->sync_check_write(e);
      if (r == ApplyResult::WRITE) {
        // The marker is saved before the first write: a power cut in the middle
        // of it must not leave a record that looks like a local pairing.
        this->settle_at_ = now;  // (0 is "long ago" only for the first 24 days of uptime)
        r = this->arm_applying_(e.meta) ? this->host_->sync_write(e) : ApplyResult::FAILED;
        wrote = r == ApplyResult::APPLIED;
        if (wrote) this->table_.applying = false;  // saved with the table below
      }
    }
    if (r == ApplyResult::STORE_FULL) {
      // Counted in the store, not in the table: bonds that are missing take no
      // room. Later datagrams try again.
      if (this->full_log_.allow(now, LOG_LIMIT_MS))
        this->log_(Level::WARN, "Bond sync: more bikes than the bond store holds, ignoring a received bond");
      this->pending_.erase(this->pending_.begin() + i);
      continue;
    }
    if (r == ApplyResult::DEFERRED) {
      deferred = true;
      i++;
      continue;
    }
    if (r == ApplyResult::FAILED) {
      failed = true;
      failed_entries.push_back(e);
      i++;
      // A failed write may have left the marker set: it is settled before any
      // other bond is written (arming for the next bike would overwrite it).
      if (this->table_.applying) {
        this->settle_at_ = now;
        break;
      }
      continue;
    }
    if (r == ApplyResult::INVALID) {
      if (this->invalid_log_.allow(now, LOG_LIMIT_MS))
        this->log_(Level::ERROR, "Bond sync: a received entry cannot be used on this bridge, ignored");
      this->pending_.erase(this->pending_.begin() + i);
      continue;
    }
    // Applied: the received version is ours now.
    for (Backoff &b : this->backoff_)
      if (b.used && std::memcmp(b.meta.addr, e.meta.addr, ADDR_LEN) == 0) b = Backoff{};
    if (e.meta.tomb) {
      // The hash of the record that was removed goes into the tombstone: a copy
      // of exactly that record that turns up without a slot is a leftover.
      Meta tm = e.meta;
      tm.hash = have != nullptr ? record_hash(have->peer, have->our) : (l != nullptr ? l->hash : 0);
      if (l != nullptr) {
        *l = tm;
        table_changed = true;
      } else if (!this->table_.tombstone_would_be_trimmed(tm)) {
        this->table_.e.push_back(tm);
        table_changed = true;
      }  // else: a tombstone of a bike we never had, older than the ones we keep: nothing to remember
      if (wrote) stored--;
    } else {
      if (l != nullptr) {
        *l = e.meta;
      } else {
        this->table_.e.push_back(e.meta);
      }
      table_changed = true;
      std::array<uint8_t, ADDR_LEN> a;
      std::memcpy(a.data(), e.meta.addr, ADDR_LEN);
      applied.push_back(a);
      if (wrote && have == nullptr) stored++;
    }
    if (wrote) {
      store_changed = true;
      merged++;
    }
    this->pending_.erase(this->pending_.begin() + i);
  }

  if (table_changed || store_changed) {
    // What the store holds now is what this bridge compares against from here
    // on, so the next check sees "no change" and nothing is re-sent as newer.
    std::vector<LocalBike> after;
    if (!this->host_->sync_collect(after)) after = cur;
    for (const auto &a : applied) {
      Meta *m = this->table_.find(a.data());
      const LocalBike *b = find_bike(after, a.data());
      if (m == nullptr || b == nullptr) continue;
      const uint32_t h = record_hash(b->peer, b->our);
      if (h != m->vhash) this->log_(Level::WARN, "Bond sync: the stored bond differs from the received one after writing");
      m->hash = h;
    }
    trim_table(this->table_, after);
    this->assign_slots_(now);
    this->host_->sync_done();
    this->candidate_valid_ = false;
    this->save_(true);
  }
  if (merged > 0)
    this->log_(Level::INFO, "Bond sync: merged %u bike(s) from %s, clock %u", merged, this->pending_src_.c_str(),
               (unsigned) this->table_.clock);

  if (deferred) {
    if (!this->pending_defer_logged_) {
      this->log_(Level::INFO, "Bond sync: waiting for a connected bike before applying its bond");
      this->pending_defer_logged_ = true;
    }
    this->pending_retry_at_ = now + APPLY_DEFER_RETRY_MS;
  } else if (failed) {
    if (++this->pending_failures_ >= APPLY_MAX_FAILURES) {
      this->log_(Level::ERROR, "Bond sync: giving up after %u failed attempts (tried again later, with longer waits)",
                 (unsigned) this->pending_failures_);
      for (const Entry &f : failed_entries) this->back_off_(now, f.meta.addr, f.meta);
      this->pending_.clear();
    } else {
      this->pending_retry_at_ = now + APPLY_FAIL_RETRY_MS;
    }
  }
}

// The marker (Table::applying) is set, and flushed to flash, directly before a
// received bond is written: after every check that can say no, so that waiting
// entries cost no flash writes. False if it could not be saved: then nothing is
// written, a cut-off write could not be recognized.
inline bool Core::arm_applying_(const Meta &meta) {
  this->table_.applying = true;
  std::memcpy(this->table_.apply_addr, meta.addr, ADDR_LEN);
  this->table_.apply_meta = meta;
  if (this->save_(true)) return true;
  this->table_.applying = false;
  return false;
}

// The same version of a bike that failed to be written waits for its turn.
inline bool Core::backed_off_(uint32_t now, const Meta &m) const {
  for (const Backoff &b : this->backoff_)
    if (b.used && std::memcmp(b.meta.addr, m.addr, ADDR_LEN) == 0)
      return compare_version(m, b.meta) <= 0 && now - b.since < b.wait_ms;
  return false;
}

inline void Core::back_off_(uint32_t now, const uint8_t *addr, const Meta &m) {
  Backoff *slot = nullptr;
  for (Backoff &b : this->backoff_)
    if (b.used && std::memcmp(b.meta.addr, addr, ADDR_LEN) == 0) slot = &b;
  if (slot == nullptr)
    for (Backoff &b : this->backoff_)
      if (!b.used) {
        slot = &b;
        break;
      }
  if (slot == nullptr) slot = &this->backoff_[0];
  // A newer version starts again; the same one waits twice as long.
  const bool same = slot->used && compare_version(m, slot->meta) <= 0;
  uint32_t wait = same ? slot->wait_ms * 2 : BACKOFF_START_MS;
  if (wait > BACKOFF_MAX_MS) wait = BACKOFF_MAX_MS;
  slot->used = true;
  slot->meta = m;
  slot->wait_ms = wait;
  slot->since = now;
}

// Answers to datagrams that have proved nothing (a handshake step, a replay):
// the per-address limits keep one address from asking much, this keeps many
// addresses together within UNPROVEN_PER_SECOND answers a second. A bridge we
// know (in our peer list, or one that has proved a session from that address)
// is not held to it: the real bridge's handshake must not wait for a flood of
// replays from invented addresses.
inline bool Core::unproven_ok_(uint32_t now, uint32_t ip) {
  if (this->peer_by_ip_(ip) != nullptr) return true;
  const size_t n = this->host_->sync_peer_count();
  for (size_t i = 0; i < n; i++)
    if (this->host_->sync_peer_ip(i) == ip) return true;
  if (!this->unproven_used_ || now - this->unproven_at_ >= 1000) {
    this->unproven_used_ = true;
    this->unproven_at_ = now;
    this->unproven_n_ = 0;
  }
  if (this->unproven_n_ >= UNPROVEN_PER_SECOND) return false;
  this->unproven_n_++;
  return true;
}

// A write of a received bond was cut off, or failed and could not be put back:
// the store may hold a mixed record (the own record of the new bond next to the
// peer record of the old one) or the received one before it was recorded.
// Neither was made by a pairing here and neither is sent.
//  - The store matches the table (or the bike has no bond): nothing is left, the
//    marker is cleared.
//  - First look at a record that does not match: its hash is saved at once as the
//    leftover (a hash worked out again at each boot would take a pairing made
//    since for it).
//  - The record is still the leftover: it is removed, the bike counts as missing
//    and the others send it again. While the bike is connected that has to wait;
//    meanwhile nothing else is written (process_pending_()).
//  - The record is another one: the bike was paired again, which is a pairing
//    like any other: the marker is cleared and the normal check records it.
inline void Core::settle_applying_(uint32_t now) {
  std::vector<LocalBike> cur;
  if (!this->host_->sync_collect(cur)) return;
  Table &t = this->table_;
  const LocalBike *b = find_bike(cur, t.apply_addr);
  Meta *m = t.find(t.apply_addr);
  bool clear = b == nullptr;
  if (b != nullptr) {
    const uint32_t h = record_hash(b->peer, b->our);
    if (m != nullptr && !m->tomb && m->hash == h) {
      clear = true;
    } else if (!t.left_set && !t.apply_meta.tomb && t.apply_meta.vhash == h &&
               (m == nullptr || compare_version(t.apply_meta, *m) > 0)) {
      // The cut came after both records were written: the store holds exactly
      // the received bond. Finish the update (the sender may be off).
      Meta nm = t.apply_meta;
      nm.hash = h;
      if (m != nullptr)
        *m = nm;
      else
        t.e.push_back(nm);
      trim_table(t, cur);
      this->assign_slots_(now);
      this->host_->sync_done();
      this->log_(Level::INFO, "Bond sync: a write of a received bond was interrupted after it was complete; finished");
      clear = true;
    } else if (!t.left_set) {
      t.left_set = true;
      t.left_hash = h;
      if (!this->save_(true)) t.left_set = false;
      return;
    } else if (h != t.left_hash) {
      clear = true;
    } else if (this->host_->sync_remove(t.apply_addr) == ApplyResult::APPLIED) {
      this->host_->sync_done();
      this->candidate_valid_ = false;
      this->log_(Level::WARN, "Bond sync: a write of a received bond was interrupted; that bond is removed again and "
                              "counts as missing until the other bridges send it");
      clear = true;
    }
  }
  if (!clear) return;
  t.applying = false;
  t.left_set = false;
  this->save_(true);
}

// ---- Send -------------------------------------------------------------------

// Puts the entries for the current table and store into buf_->plain; false if
// that cannot be sent.
inline bool Core::prepare_(uint32_t now, const std::vector<LocalBike> &cur) {
  if (!this->buffers_()) return false;
  this->tx_len_ = serialize_payload(build_entries(this->table_, cur), this->buf_->plain, sizeof this->buf_->plain);
  if (this->tx_len_ == 0) {
    // At most once a minute: this repeats on every resend tick.
    if (this->oversize_log_.allow(now, LOG_LIMIT_MS))
      this->log_(Level::WARN, "Not sending: more than %u bonds or %u deleted bikes do not fit one datagram",
                 (unsigned) MAX_RECORDS, (unsigned) MAX_TOMBSTONES);
    return false;
  }
  return true;
}

// Seals the prepared payload for one destination: token and echo are those of
// the pair of bridges (zero while we have not heard from it).
inline bool Core::send_to_(uint32_t ip, uint64_t token, uint64_t echo) {
  if (this->session_ == 0 || this->tx_counter_ == UINT32_MAX) {
    this->session_ = this->random64_();
    this->tx_counter_ = 0;
  }
  Header h;
  h.kind = this->kind_;
  h.flags = !this->table_.joined && !this->join_over_ ? FLAG_FRESH : 0;
  std::memcpy(h.mac, this->own_mac_, 6);
  h.clock = this->table_.clock;
  h.session = this->session_;
  h.counter = ++this->tx_counter_;
  h.token = token;
  h.echo = echo;
  uint8_t nonce[NONCE_LEN];
  this->host_->sync_random(nonce, sizeof nonce);
  const size_t n = seal(this->key_, h, nonce, this->buf_->plain, this->tx_len_, this->buf_->tx, sizeof this->buf_->tx);
  return n > 0 && this->host_->sync_send(ip, this->buf_->tx, n);
}

inline unsigned Core::send_all_(uint32_t now, const std::vector<LocalBike> &cur) {
  if (!this->prepare_(now, cur)) return 0;
  unsigned sent = 0;
  for (size_t i = 0; i < this->host_->sync_peer_count(); i++) {
    const uint32_t ip = this->host_->sync_peer_ip(i);
    if (ip == 0) continue;
    const Peer *p = this->peer_by_ip_(ip);
    if (this->send_to_(ip, p != nullptr ? p->my_token : 0, p != nullptr ? p->their_token : 0)) sent++;
  }
  return sent;
}

inline void Core::send_state_(uint32_t now, bool local_change) {
  std::vector<LocalBike> cur;
  if (!this->host_->sync_collect(cur)) return;
  const unsigned sent = this->send_all_(now, cur);
  if (local_change)
    this->log_(Level::INFO, "Bond sync: local change, clock %u, sent to %u peer(s)", (unsigned) this->table_.clock, sent);
  // Nobody reachable yet (still resolving): look again soon instead of
  // waiting a whole interval.
  this->next_send_at_ = now + (sent == 0 && this->host_->sync_peer_count() > 0 ? NO_PEER_RETRY_MS : this->interval_ms_);
  this->next_send_set_ = true;
}

// ---- Main loop --------------------------------------------------------------

inline void Core::loop(uint32_t now, bool online, bool link) {
  if (!this->baseline_done_) return;

  // The wait for a first peer only runs while the network is up. A step is
  // capped, so a stalled loop cannot end the wait.
  const uint32_t step = now - this->last_loop_at_;
  this->last_loop_at_ = now;
  if (link && !this->join_over_ && !this->table_.joined) this->join_link_ms_ += std::min(step, JOIN_STEP_CAP_MS);
  // Latch the end of the wait as soon as it is over (it is also what the
  // "fresh" flag in our datagrams is made from), not at the next local change.
  this->join_waiting_();

  // The network just came up (or came back): say hello at once. Peers that hold
  // newer state answer within seconds (see peer_behind_()) instead of at their
  // next resend, and ours reaches them the same way.
  if (link && !this->was_online_) {
    this->next_send_set_ = true;
    this->next_send_at_ = now;
  }
  this->was_online_ = link;

  // With time_id the generations follow the wall clock; until the time is known
  // they are counters, which is worth a line now and then.
  if (this->host_->sync_has_time_source() && this->host_->sync_unix_time() == 0 &&
      this->time_warn_.allow(now, TIME_WARN_MS)) {
    this->log_(Level::WARN, "Bond sync: time_id is set but the time is not valid yet; changes get counter generations");
  }
  {  // the hold is over: clear it, so that it cannot come round again with millis()
    uint32_t rem = 0;
    this->hold_active_(now, rem);
  }

  if (this->table_.applying && due(now, this->settle_at_)) {
    this->settle_applying_(now);
    this->settle_at_ = now + APPLY_DEFER_RETRY_MS;
  }
  this->commit_deleted_(now);
  if (online) this->send_owed_(now);
  if (this->dirty_.exchange(false)) this->request_check_(now, DIRTY_DELAY_MS);
  if (this->check_scheduled_ && due(now, this->check_at_)) {
    this->check_scheduled_ = false;
    std::vector<LocalBike> cur;
    if (this->check_local_change_(now, cur) == Check::COMMITTED) {
      if (online) {
        this->send_state_(now, true);
      } else {
        // No network yet: the periodic tick sends as soon as there is a socket.
        this->log_(Level::INFO, "Bond sync: local change, clock %u (not sent, network is down)",
                   (unsigned) this->table_.clock);
        this->next_send_at_ = now;
        this->next_send_set_ = true;
      }
    }
  }

  this->process_pending_(now);

  if (online && this->next_send_set_ && due(now, this->next_send_at_)) {
    // The periodic tick also catches changes nobody flagged (the stack
    // evicting a bond on its own, for instance). A change that is waiting to be
    // confirmed, or to be recorded after a join, is not part of what goes out
    // (build_entries leaves such a bike out), but the rest still does: that also
    // is how a bridge that is holding its first change tells the others it is
    // there, so they answer with their state. Deferred entries do not hold the
    // tick back either.
    std::vector<LocalBike> cur;
    Check c = this->check_local_change_(now, cur);
    if (c == Check::COMMITTED) {
      this->send_state_(now, true);
    } else if (c == Check::NOT_READY) {
      this->next_send_at_ = now + CONFIRM_MS;
    } else {
      this->send_state_(now, false);
    }
  }
}

}  // namespace bond_sync
}  // namespace bosch_ebike_ldi_dual
}  // namespace esphome
