// Host test of the bond sync (esphome/components/*/bond_sync_proto.h and
// bond_sync_core.h): the wire format, and the real protocol logic with several
// bridges talking to each other over a simulated LAN. The bond store, the
// network, the clock and the log are fakes behind bond_sync::CoreHost; the
// merge, the change detection and the scheduling are the code that runs on the
// device. Run: tests/esphome/run_bond_sync_test.sh
//
// Usage: bond_sync_test [fixture_from_python.bin out_cpp_packet.bin]
#include "bosch_ebike_ldi_dual/bond_sync_core.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <new>
#include <set>
#include <string>

using namespace esphome::bosch_ebike_ldi_dual::bond_sync;

// A switch for "the heap is full" for the one allocation the sync makes for a new bridge (new (std::nothrow)).
static bool g_alloc_fail = false;
void *operator new(std::size_t n) { void *p = std::malloc(n ? n : 1); if (!p) throw std::bad_alloc(); return p; }
void *operator new(std::size_t n, const std::nothrow_t &) noexcept { return g_alloc_fail ? nullptr : std::malloc(n ? n : 1); }
void operator delete(void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }
void operator delete(void *p, const std::nothrow_t &) noexcept { std::free(p); }

static int fails = 0, checks = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; std::printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

static const uint8_t MAC_A[6] = {0x24,0x6f,0x28,0,0,0x01}, MAC_B[6] = {0x24,0x6f,0x28,0,0,0x02}, MAC_C[6] = {0x24,0x6f,0x28,0,0,0x03};
static const uint8_t ZERO[6] = {0,0,0,0,0,0};
static const uint8_t KEY[32] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32};

// ---- Fixtures ----------------------------------------------------------------

// A bike's bond: records with the identity address {0, a1 x6}; `fill` makes the keys.
static LocalBike mkbike(uint8_t slot, uint8_t a1, uint8_t fill) {
  LocalBike b; b.slot = slot;
  std::memset(b.peer, fill, BLOB_LEN); std::memset(b.our, fill ^ 0x5a, BLOB_LEN);
  b.peer[0] = 0; std::memset(b.peer + 1, a1, 6); std::memcpy(b.our, b.peer, ADDR_LEN);
  std::memcpy(b.addr, b.peer, ADDR_LEN);
  return b;
}
static const uint8_t *addr_of(uint8_t a1) { static LocalBike b[256]; b[a1] = mkbike(0, a1, 0); return b[a1].addr; }
static Entry rec_entry(uint32_t gen, const uint8_t *origin, const LocalBike &b) {
  Entry e; std::memset(&e, 0, sizeof e);
  e.meta.gen = gen; std::memcpy(e.meta.origin, origin, 6); std::memcpy(e.meta.addr, b.addr, ADDR_LEN);
  e.meta.slot = b.slot; std::memcpy(e.peer, b.peer, BLOB_LEN); std::memcpy(e.our, b.our, BLOB_LEN);
  e.meta.hash = e.meta.vhash = record_hash(b.peer, b.our);
  return e;
}
static Header H(uint8_t kind, uint8_t flags, const uint8_t *mac, uint32_t clock, uint64_t session = 1, uint32_t counter = 1,
                uint64_t token = 0, uint64_t echo = 0) {
  Header h; h.kind = kind; h.flags = flags; std::memcpy(h.mac, mac, 6); h.clock = clock;
  h.session = session; h.counter = counter; h.token = token; h.echo = echo; return h;
}
static Entry tomb_entry(uint32_t gen, const uint8_t *origin, const uint8_t *addr) {
  Entry e; std::memset(&e, 0, sizeof e);
  e.meta.gen = gen; std::memcpy(e.meta.origin, origin, 6); std::memcpy(e.meta.addr, addr, ADDR_LEN);
  e.meta.tomb = 1; e.meta.slot = NO_SLOT;
  return e;
}

// ---- The simulated LAN -------------------------------------------------------

struct Bridge;
struct World {
  uint32_t now = 5000;            // ms; does not start at 0 so that wrap-safe compares are exercised
  void jump(uint32_t ms) { now += ms; }   // time passes with nobody looking (millis() wraps after 49.7 days)
  uint32_t unix_base = 1800000000;  // wall clock at now == 0, for bridges with a time source
  std::vector<Bridge *> bridges;
  struct Pkt { uint32_t dst, src; std::vector<uint8_t> data; };
  std::deque<Pkt> q;
  std::vector<Pkt> sent_log;   // every datagram ever sent (for replay tests)
  std::function<bool(const Pkt &)> lose;   // true = this datagram is lost on the way
  std::function<void(int)> inject;         // called before every delivery round (0, 1, ...): an attacker's datagram goes in
  void step(uint32_t ms);
};

// The bond store of a fake bridge. An index past the end gives an empty bond, so that a test that expects a bond which
// is not there fails its CHECK instead of reading nothing.
struct StoreVec : std::vector<LocalBike> {
  using std::vector<LocalBike>::vector;
  using std::vector<LocalBike>::operator=;
  LocalBike &operator[](size_t i) { static LocalBike none; if (i < size()) return std::vector<LocalBike>::operator[](i); none = LocalBike{}; return none; }
};

struct Bridge : CoreHost {
  World &w; uint32_t ip; uint8_t mac[6]; int slots; int cap = 3;
  uint8_t kind = KIND_DUAL;
  StoreVec store; std::set<std::string> connected;   // connected bikes, by address bytes
  Table saved; bool saved_valid = false; int flushes = 0, saves = 0, done_calls = 0, removes = 0, writes = 0, sends = 0;
  // Power cuts: after `cut_save` more saves the next one is lost and the bridge is dead (nothing is saved, written or
  // sent) until reboot(); `cut_write` makes the next sync_write stop after 0 (nothing), 1 (own record only) or 2 (both
  // records, but the table is not saved) writes. -1 = off.
  bool powered = true; int cut_save = -1, cut_write = -1; bool save_fails = false; int fail_write = 0;   // fail_write: 1 = every write fails after the own record (a mixed record stays), 2 = fails with nothing changed
  std::map<int, std::string> held;   // slots the component still has assigned to a bike it is about to wipe
  bool online = true, has_time = false, time_valid = true, pairing_link = false; int64_t time_off = 0; std::vector<uint32_t> peer_ips;
  std::vector<std::pair<Level, std::string>> logs;
  Core core;
  Bridge(World &world, uint32_t ip_, const uint8_t *m, int n = 2) : w(world), ip(ip_), slots(n), core(this, KIND_DUAL) {
    std::memcpy(mac, m, 6); world.bridges.push_back(this);
    core.set_identity(mac); core.set_key(KEY);
  }
  void configure() { core.set_identity(mac); core.set_key(KEY); }
  static std::string k(const uint8_t *a) { return std::string((const char *) a, ADDR_LEN); }
  LocalBike *in_store(const uint8_t *addr) { for (auto &b : store) if (!std::memcmp(b.addr, addr, ADDR_LEN)) return &b; return nullptr; }
  // The static `bonds:` import, a pairing, a deletion: change the store and say so like the component does.
  void set_bond(const LocalBike &b) { LocalBike *o = in_store(b.addr); if (o) *o = b; else store.push_back(b); core.mark_dirty(); }
  // A bond that vanishes without the user asking for it (lost store, an eviction, a failed re-pairing).
  void drop_bond(const uint8_t *addr) { LocalBike *o = in_store(addr); if (o) store.erase(store.begin() + (o - store.data())); core.mark_dirty(); }
  // The user clears the bond (clear_bonding): store first, then the sync is told.
  void delete_bond(const uint8_t *addr) { drop_bond(addr); core.note_deleted(w.now, addr); }
  // clear_bonding(slot) of the two-bike component: the slot assignment is wiped before the deletion is recorded, as
  // note_deleted() resolves the slots again and another bike may take this slot; `wipe_first=false` is the old order.
  void delete_slot(const uint8_t *addr, bool wipe_first = true) {
    LocalBike *o = in_store(addr); const int slot = o ? o->slot : NO_SLOT;
    drop_bond(addr); if (slot != NO_SLOT) held[slot] = k(addr);
    if (wipe_first) held.erase(slot);
    core.note_deleted(w.now, addr);
    if (!wipe_first && held.erase(slot)) for (auto &b : store) if (b.slot == slot) b.slot = NO_SLOT;   // the wipe takes the new owner with it
  }
  void delete_all() { store.clear(); core.mark_dirty(); core.note_deleted_all(w.now); }
  // Boot: the table from the preference (if any), then the loop starts.
  void boot(bool loaded_from_pref) { const bool l = loaded_from_pref && saved_valid; core.load(l ? saved : Table{}, l); for (auto &b : seeds) core.add_seed(b.peer, b.our); }
  // The static `bonds:` import left these bonds in the store.
  std::vector<LocalBike> seeds;
  void seed_from_store() { seeds = store; for (auto &b : seeds) core.add_seed(b.peer, b.our); }
  // A power cycle: a new Core that loads what the old one saved (or nothing, with `lose_table`), the bond store
  // kept or lost, connections gone. The simulated LAN keeps running.
  void reboot(bool keep_store = true, bool lose_table = false) {
    core.~Core(); new (&core) Core(this, KIND_DUAL); configure();
    if (!keep_store) store.clear();
    powered = true; cut_save = cut_write = -1;
    connected.clear(); pairing_link = false; boot(!lose_table);
  }
  size_t count_logs(const char *needle, int level = -1) const {
    size_t n = 0; for (auto &l : logs) if (l.second.find(needle) != std::string::npos && (level < 0 || (int) l.first == level)) n++; return n; }
  // CoreHost
  bool sync_ready() override { return true; }
  bool sync_collect(std::vector<LocalBike> &out) override { out = store; return true; }
  ApplyResult sync_check_write(const Entry &e) override {
    if (!powered) return ApplyResult::FAILED;
    if (connected.count(k(e.meta.addr))) return ApplyResult::DEFERRED;
    LocalBike *o = in_store(e.meta.addr);
    if (o && !std::memcmp(o->peer, e.peer, BLOB_LEN) && !std::memcmp(o->our, e.our, BLOB_LEN)) return ApplyResult::APPLIED;
    if (!o && (int) store.size() >= cap) return ApplyResult::STORE_FULL;   // no eviction, like the real store
    return ApplyResult::WRITE;
  }
  ApplyResult sync_write(const Entry &e) override {
    if (!powered) return ApplyResult::FAILED;
    LocalBike *o = in_store(e.meta.addr);
    if (fail_write == 1) { if (o) std::memcpy(o->our, e.our, BLOB_LEN); return ApplyResult::FAILED; }
    if (fail_write == 2) return ApplyResult::FAILED;
    if (cut_write == 0) { powered = false; return ApplyResult::APPLIED; }
    if (cut_write == 1) { if (o) std::memcpy(o->our, e.our, BLOB_LEN); powered = false; return ApplyResult::APPLIED; }   // own record first
    LocalBike nb; std::memcpy(nb.addr, e.meta.addr, ADDR_LEN); nb.slot = o ? o->slot : NO_SLOT;
    std::memcpy(nb.peer, e.peer, BLOB_LEN); std::memcpy(nb.our, e.our, BLOB_LEN);
    if (o) *o = nb; else store.push_back(nb);
    writes++; if (cut_write == 2) powered = false; return ApplyResult::APPLIED;
  }
  ApplyResult sync_remove(const uint8_t *addr) override {
    LocalBike *o = in_store(addr);
    if (!o) return ApplyResult::APPLIED;
    if (connected.count(k(addr))) return ApplyResult::DEFERRED;
    store.erase(store.begin() + (o - store.data())); removes++; return ApplyResult::APPLIED;
  }
  int sync_slots() override { return slots; }
  ApplyResult sync_assign_slots(const std::vector<SlotAssign> &a) override {
    for (auto &s : a) { LocalBike *o = in_store(s.addr); if (!o || o->slot == s.slot) continue;
      if (connected.count(k(s.addr))) return ApplyResult::DEFERRED;
      o->slot = s.slot; }
    return ApplyResult::APPLIED;
  }
  void sync_done() override { done_calls++; }
  bool sync_pairing_in_progress() override { return pairing_link; }
  uint32_t sync_unix_time() override { return has_time && time_valid ? (uint32_t) ((int64_t) w.unix_base + w.now / 1000 + time_off) : 0; }
  bool sync_has_time_source() override { return has_time; }
  void sync_random(uint8_t *out, size_t n) override { static uint32_t ctr = 1; for (size_t i = 0; i < n; i++) out[i] = (uint8_t) (ctr++ * 131 + i); }
  size_t sync_peer_count() override { return peer_ips.size(); }
  uint32_t sync_peer_ip(size_t i) override { return peer_ips[i]; }
  bool sync_send(uint32_t dst, const uint8_t *d, size_t n) override {
    if (!online || !powered) return false;
    w.q.push_back({dst, ip, std::vector<uint8_t>(d, d + n)}); w.sent_log.push_back(w.q.back()); sends++; return true; }
  bool sync_save(const Table &t, bool flush) override {
    if (!powered || save_fails) return false;
    if (cut_save == 0) { powered = false; return false; }   // the power goes while this is being written: it is not saved
    if (cut_save > 0) cut_save--;
    saved = t; saved_valid = true; saves++; if (flush) flushes++; return true; }
  void sync_log(Level l, const char *m) override { logs.push_back({l, m}); }
  // What BondSync::loop() does.
  void tick() {
    if (!powered) return;
    core.ensure_baseline(w.now);
    if (!core.baseline_done()) return;
    core.loop(w.now, online, online);
  }
};

void World::step(uint32_t ms) {
  for (uint32_t t = 0; t < ms; t += 100) {
    now += 100;
    for (int rounds = 0; rounds < 8 && (!q.empty() || (inject && rounds == 0)); rounds++) {   // replies are delivered in the same tick
      if (inject) inject(rounds);
      std::deque<Pkt> cur; cur.swap(q);
      for (auto &p : cur)
        if (!lose || !lose(p))
        for (Bridge *b : bridges)
          if (b->ip == p.dst && b->online && b->powered) b->core.on_datagram(now, p.src, "peer", p.data.data(), p.data.size());
    }
    for (Bridge *b : bridges) b->tick();
  }
}

// A cluster: full mesh of peers, all booted.
struct Cluster {
  World w; std::vector<std::unique_ptr<Bridge>> b;
  Cluster(std::initializer_list<const uint8_t *> macs, bool time = false) {
    uint32_t ip = 1;
    for (const uint8_t *m : macs) { b.emplace_back(new Bridge(w, ip++, m)); b.back()->has_time = time; }
    for (auto &x : b) for (auto &y : b) if (x != y) x->peer_ips.push_back(y->ip);
    for (auto &x : b) { x->saved.joined = true; x->saved_valid = true; x->boot(true); }   // settled bridges: saved state, joined
  }
  Bridge &operator[](size_t i) { return *b[i]; }
};

static bool same_world(Bridge &x, Bridge &y) {
  if (x.store.size() != y.store.size()) return false;
  for (auto &b : x.store) { LocalBike *o = y.in_store(b.addr); if (!o || std::memcmp(o->peer, b.peer, BLOB_LEN) || std::memcmp(o->our, b.our, BLOB_LEN) || o->slot != b.slot) return false; }
  const Table &a = x.core.table(), &c = y.core.table();
  for (auto &m : a.e) { const Meta *o = c.find(m.addr); if (!o) { if (!m.tomb) return false; continue; }
    if (o->gen != m.gen || std::memcmp(o->origin, m.origin, 6) || o->tomb != m.tomb) return false; }
  return true;
}
// A sender the test drives by hand: it plays a bridge's side of the handshake with one Bridge, so that single
// datagrams with chosen entries arrive as those of a current sender.
struct Forger {
  World &w; Bridge &to; uint8_t mac[6]; uint32_t ip; uint8_t kind; uint64_t session = 0x1234; uint32_t counter = 0;
  uint64_t token = 0x77, echo = 0; size_t seen = 0;
  Forger(World &w_, Bridge &t, const uint8_t *m, uint32_t ip_, uint8_t k = KIND_DUAL) : w(w_), to(t), ip(ip_), kind(k) { std::memcpy(mac, m, 6); }
  size_t send(const std::vector<Entry> &es, uint32_t clock, uint8_t flags = 0) {
    uint8_t pay[MAX_PAYLOAD], nn[NONCE_LEN] = {(uint8_t) (counter + 1)}, pk[MAX_DATAGRAM];
    size_t pn = serialize_payload(es, pay, sizeof pay);
    size_t l = seal(KEY, H(kind, flags, mac, clock, session, ++counter, token, echo), nn, pay, pn, pk, sizeof pk);
    to.core.on_datagram(w.now, ip, "forger", pk, l); return l;
  }
  // The token the bridge made for us is in its last datagram to our address.
  void learn() {
    for (size_t i = w.sent_log.size(); i-- > seen;) {
      if (w.sent_log[i].dst != ip) continue;
      Header h; uint8_t out[MAX_DATAGRAM]; size_t on = 0; auto &d = w.sent_log[i].data;
      if (open(KEY, d.data(), d.size(), h, out, sizeof out, on) == OpenResult::OK) { echo = h.token; break; }
    }
    seen = w.sent_log.size();
  }
  void handshake(uint32_t clock = 0) { send({}, clock); w.step(300); learn(); send({}, clock); w.step(300); }
};


// ---- Randomized simulation -----------------------------------------------------
// 2-4 bridges on the simulated LAN, with two-way or one-way peer lists, are
// disturbed at random (loss, duplicates, reordering, old replays, address changes,
// reboots, power cuts at saves and at store writes, connected bikes, a store of 3
// for 4 bikes) while bikes are paired, re-paired and cleared. Then everything is
// calmed down and the invariants are checked:
//   - bridges that can hear each other (via the peer lists, in either direction) hold the same bikes, keys and versions
//     (not when more bikes are live in some table than the store of 3 holds: a bond that does not fit is dropped
//     with its version, so the bridges that have room and those that have not differ by design; then only the
//     cleared-stays-cleared, mixed-record, slot and flash checks are made);
//   - no datagram ever carries a mixed record (an own record of one pairing next to the peer record of another), and no store holds one at the end;
//   - the last explicit action per bike wins: a cleared bike is gone everywhere and stays gone, a paired bike is on every bridge that has room;
//   - no two bikes share a slot;
//   - idle bridges write (almost) nothing to flash.
// By design the "last action wins" check is NOT made for a bike when
//   (a) an action on it was made while the group was not in step on it (one of the bridges off, or its version different
//       from the others', or a disturbance within the last 15 s): concurrent actions have no order;
//   (b) the bridge that made the action lost power within a minute after it, or with a version of the bike in RAM that
//       the flash does not hold, before it was recorded and saved
//       (a pairing or deletion that was never recorded is lost: the bond store is all that holds it). Such a bridge may
//       also keep a version of that bike that is newer than the others' without the bond (it cannot send what it
//       does not hold), so the agreement check skips that bike as well (and the slots, which depend on all bikes);
//   (c) the bike was evicted from a full store by a pairing of another bike (the stack's own eviction is not a deletion;
//       the bridge keeps the bike as "missing" with a version that may be newer than the others', and cannot send a bond
//       it does not hold; the agreement check skips that bike like in (b)).
// The mixed-record, slot, flash and "cleared stays cleared" checks hold for every seed; the agreement check only
// where the exceptions above and below do not apply. The exceptions are reset by a later action that was made while
// the group was in step on the bike. Also by design:
//   (d) a bridge whose table is lost with the store kept starts its bonds again at generation 0, which never overwrite
//       what the group holds: the bikes it held are exempt like in (b).
struct SimRng {
  uint64_t s; explicit SimRng(uint64_t seed) : s(seed * 0x9e3779b97f4a7c15ull + 12345) {}
  uint32_t next() { s += 0x9e3779b97f4a7c15ull; uint64_t z = s; z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull; z = (z ^ (z >> 27)) * 0x94d049bb133111ebull; return (uint32_t) ((z ^ (z >> 31)) >> 16); }
  int below(int n) { return (int) (next() % (uint32_t) n); }
  bool chance(int percent) { return below(100) < percent; }
};

static bool mixed_bike(const LocalBike &b) { return (uint8_t) (b.peer[20] ^ b.our[20]) != 0x5a; }

static std::string run_sim(uint64_t seed, bool verbose, int *flush_max = nullptr) {
  SimRng rng(seed);
  static const uint8_t MAC_D[6] = {0x24, 0x6f, 0x28, 0, 0, 0x04};
  const uint8_t *macs[4] = {MAC_A, MAC_B, MAC_C, MAC_D};
  const int n = 2 + rng.below(3);
  const bool one_way = rng.chance(40);
  World w; std::vector<std::unique_ptr<Bridge>> br;
  switch (rng.below(4)) {   // the uptime at the start: young, past 2^31 ms (24.9 days), or about to wrap (49.7 days) within the run
    case 1: w.now = 0x80000000u + rng.below(1000000000); break;
    case 2: w.now = 0u - rng.below(3000000); break;
    default: break;
  }
  for (int i = 0; i < n; i++) { br.emplace_back(new Bridge(w, 1 + i, macs[i])); br.back()->has_time = false; }
  auto set_lists = [&]() {
    for (int i = 0; i < n; i++) {
      br[i]->peer_ips.clear();
      for (int j = 0; j < n; j++) {
        if (i == j) continue;
        const bool ring = (i + 1) % n == j;   // one-way: each bridge lists its successor only (connected, but nobody lists everybody)
        if (!one_way || ring) br[i]->peer_ips.push_back(br[j]->ip);
      }
    }
  };
  set_lists();
  for (auto &x : br) { x->saved.joined = true; x->saved_valid = true; x->boot(true); }
  std::string err;
  auto fail = [&](const std::string &m) { if (err.empty()) err = m; };
  const uint8_t bikes[4] = {0x10, 0x20, 0x30, 0x40};
  struct Truth { bool lost = false; bool ordered = true; int action = 0; uint8_t fill = 0; bool known = false; } truth[4];   // action: 1 paired, 2 cleared
  uint8_t fill = 0;
  uint32_t last_disturb = 0; uint32_t next_ip = 100;
  size_t scanned = 0;
  auto scan_log = [&]() {   // no datagram carries a mixed record
    for (; scanned < w.sent_log.size(); scanned++) {
      Header h; uint8_t out[MAX_DATAGRAM]; size_t on = 0; std::vector<Entry> es;
      auto &d = w.sent_log[scanned].data;
      if (open(KEY, d.data(), d.size(), h, out, sizeof out, on) != OpenResult::OK || !parse_payload(out, on, es)) continue;
      for (auto &e : es) if (!e.meta.tomb && (uint8_t) (e.peer[20] ^ e.our[20]) != 0x5a) fail("a datagram carries a mixed record");
    }
  };
  auto adv = [&](uint32_t ms) {
    for (uint32_t t = 0; t < ms && err.empty(); t += 1000) {
      w.step(1000); scan_log();
      for (auto &x : br) if (x->powered && !x->core.table().applying) for (auto &b : x->store) if (mixed_bike(b)) fail("a store holds a mixed record outside a write");
    }
  };
  auto bike_idx = [&](const uint8_t *a) { for (int i = 0; i < 4; i++) if (!std::memcmp(a, addr_of(bikes[i]), ADDR_LEN)) return i; return -1; };
  struct Act { int bridge; uint32_t at; int bike; };
  std::vector<Act> acts;
  // Is the group in step on this bike, so that an action on it has an order?
  auto clean = [&](int bi) {
    if ((uint32_t) (w.now - last_disturb) < 15000) return false;
    for (auto &a : acts) if (a.bike == bi && (uint32_t) (w.now - a.at) < 15000) return false;   // another action on it that is not settled yet
    const Meta *first = nullptr; bool have = false;
    for (auto &x : br) {
      if (!x->powered || !x->online || !x->core.table().joined || x->core.local_check_pending()) return false;   // (a bridge that has not joined, or has a change waiting to be recorded, orders nothing)
      const Meta *m = x->core.table().find(addr_of(bikes[bi]));
      if (!have) { first = m; have = true; continue; }
      if ((m == nullptr) != (first == nullptr)) return false;
      if (m && (m->gen != first->gen || m->tomb != first->tomb || std::memcmp(m->origin, first->origin, 6))) return false;
    }
    return true;
  };
  auto act_pair = [&](int i, int bi) {
    Bridge &x = *br[i]; if (!x.powered) return;
    if (verbose) std::printf("  t=%u bridge %d pairs bike %d (clean=%d)\n", w.now / 1000, i, bi, (int) clean(bi));
    const bool ok = clean(bi);
    LocalBike nb = mkbike(rng.below(2), bikes[bi], ++fill);
    if (!x.in_store(nb.addr) && (int) x.store.size() >= x.cap) {   // the stack evicts the oldest bond to make room
      const int ev = bike_idx(x.store.front().addr); if (ev >= 0) { truth[ev].ordered = false; truth[ev].lost = true; }
      x.drop_bond(x.store.front().addr);
    }
    x.set_bond(nb); x.connected.insert(Bridge::k(nb.addr));
    truth[bi].ordered = ok; if (ok) truth[bi].lost = false; truth[bi].action = 1; truth[bi].fill = fill; truth[bi].known = true;
    acts.push_back({i, w.now, bi});
  };
  auto act_clear = [&](int i, int bi) {
    Bridge &x = *br[i]; if (!x.powered || !x.in_store(addr_of(bikes[bi]))) return;
    const bool ok = clean(bi);
    if (verbose) std::printf("  t=%u bridge %d clears bike %d (clean=%d)\n", w.now / 1000, i, bi, (int) ok);
    x.connected.erase(Bridge::k(addr_of(bikes[bi]))); x.delete_bond(addr_of(bikes[bi]));
    truth[bi].ordered = ok; if (ok) truth[bi].lost = false; truth[bi].action = 2; truth[bi].known = true;
    acts.push_back({i, w.now, bi});
  };
  auto act_clear_all = [&](int i) {
    Bridge &x = *br[i]; if (!x.powered) return;
    if (verbose) std::printf("  t=%u bridge %d clears all\n", w.now / 1000, i);
    std::vector<int> hit;
    for (int bi = 0; bi < 4; bi++) { const Meta *m = x.core.table().find(addr_of(bikes[bi])); if ((m && !m->tomb) || x.in_store(addr_of(bikes[bi]))) hit.push_back(bi); }
    std::vector<bool> ok; for (int bi : hit) ok.push_back(clean(bi));
    x.connected.clear(); x.delete_all();
    for (size_t k = 0; k < hit.size(); k++) { truth[hit[k]].ordered = ok[k]; if (ok[k]) truth[hit[k]].lost = false; truth[hit[k]].action = 2; truth[hit[k]].known = true; acts.push_back({i, w.now, hit[k]}); }
  };
  auto lost_power = [&](int i) {   // (b): a change this bridge made was not (or not yet) recorded and saved
    for (auto &a : acts) if (a.bridge == i && (uint32_t) (w.now - a.at) < 60000) { truth[a.bike].ordered = false; truth[a.bike].lost = true; }
    for (int bi = 0; bi < 4; bi++) {   // a version in RAM that never reached the flash
      const Meta *r = br[i]->core.table().find(addr_of(bikes[bi])), *f = br[i]->saved.find(addr_of(bikes[bi]));
      if ((r == nullptr) != (f == nullptr) || (r && (r->gen != f->gen || r->tomb != f->tomb))) { truth[bi].ordered = false; truth[bi].lost = true; }
    }
  };
  auto note_power = [&]() { for (int i = 0; i < n; i++) if (!br[i]->powered) { if (verbose) std::printf("  t=%u bridge %d has no power\n", w.now / 1000, i); lost_power(i); } };
  auto revive = [&]() { note_power(); for (int i = 0; i < n; i++) { if (!br[i]->powered) br[i]->reboot(); br[i]->online = true; br[i]->connected.clear(); br[i]->cut_save = br[i]->cut_write = -1; br[i]->fail_write = 0; } };
  auto disturb = [&]() {
    last_disturb = w.now;
    const int i = rng.below(n); const int kind = rng.below(11);
    if (verbose) std::printf("  t=%u disturb %d on bridge %d\n", w.now / 1000, kind, i);
    switch (kind) {
      case 0: br[i]->reboot(); while (rng.chance(60)) br[i]->connected.insert(Bridge::k(addr_of(bikes[rng.below(4)]))); break;   // the bikes reconnect
      case 1: if (br[i]->powered) { if (rng.chance(35)) br[i]->cut_save = rng.below(3); else br[i]->cut_write = rng.below(3); } break;
      case 2: br[i]->online = !br[i]->online; break;
      case 3: { const uint32_t old_ip = br[i]->ip, nip = next_ip++; br[i]->ip = nip; for (auto &x : br) for (auto &p : x->peer_ips) if (p == old_ip) p = nip; break; }
      case 4: { const auto key = Bridge::k(addr_of(bikes[rng.below(4)])); if (!br[i]->connected.erase(key)) br[i]->connected.insert(key); break; }
      case 5: if (!w.sent_log.empty()) w.q.push_back(w.sent_log[rng.below((int) w.sent_log.size())]); break;   // an old datagram turns up
      case 6: if (!w.q.empty()) w.q.push_back(w.q[rng.below((int) w.q.size())]); break;                         // a duplicate
      case 9: br[i]->fail_write = 1 + rng.below(2); break;   // the store refuses writes (and may leave a mixed record) until the next calm
      case 10:   // (not with a mixed record in the store: the marker protects only while the saved table survives)
        for (auto &b : br[i]->store) if (mixed_bike(b)) return;
        // the table is lost, the store is kept: the bonds it holds start again at generation 0 (they do not overwrite the group's)
        for (int bi = 0; bi < 4; bi++) if (br[i]->in_store(addr_of(bikes[bi])) || br[i]->core.table().find(addr_of(bikes[bi]))) { truth[bi].ordered = false; truth[bi].lost = true; }
        br[i]->reboot(true, true); break;
      case 8: if (n > 1 && br[i]->powered) {   // the power goes while a received bond is written; the bike is connected at the next boot and another one arrives
        const int j = (i + 1 + rng.below(n - 1)) % n, x = rng.below(4), y = (x + 1 + rng.below(3)) % 4;
        br[i]->cut_write = 1 + rng.below(2); act_pair(j, x); adv(20000);
        if (std::getenv("BOND_SYNC_SIM_STAT")) std::printf("STAT case8 cut=%d applying=%d\n", (int) !br[i]->powered, (int) br[i]->core.table().applying);
        if (!br[i]->powered) { note_power(); br[i]->reboot(); br[i]->connected.insert(Bridge::k(addr_of(bikes[x]))); }
        act_pair(j, y); }
        break;
      case 7: for (size_t k = w.q.size(); k > 1; k--) std::swap(w.q[k - 1], w.q[rng.below((int) k)]); break;    // reordering
    }
  };
  adv(5000 + rng.below(10000));
  const int rounds = 8 + rng.below(8);
  for (int r = 0; r < rounds && err.empty(); r++) {
    if (rng.chance(50)) {   // a storm: loss and disturbances, actions may come in too
      const int loss = rng.below(50);
      w.lose = [&, loss](const World::Pkt &) { return rng.below(100) < loss; };
      const int steps = 3 + rng.below(8);
      for (int k = 0; k < steps && err.empty(); k++) {
        if (rng.chance(70)) disturb();
        if (rng.chance(40)) { const int i = rng.below(n), bi = rng.below(4); const int a = rng.below(5); if (a < 3) act_pair(i, bi); else if (a == 3) act_clear(i, bi); else act_clear_all(i); }
        adv(500 + rng.below(4000)); note_power();
      }
      w.lose = nullptr; last_disturb = w.now;
    } else {   // calm: everything back to normal, then actions in step
      revive();
      adv(20000 + rng.below(20000));
      last_disturb = w.now - 15000;   // the group had 20 s or more of calm
      const int acts_n = 1 + rng.below(3);
      for (int k = 0; k < acts_n && err.empty(); k++) {
        const int i = rng.below(n), bi = rng.below(4); const int a = rng.below(6);
        if (a < 3) act_pair(i, bi); else if (a < 5) act_clear(i, bi); else act_clear_all(i);
        adv(20000 + rng.below(25000));
        if (rng.chance(25)) { br[i]->connected.clear(); }
      }
    }
  }
  // Settle: nothing disturbed any more.
  w.lose = nullptr; w.inject = nullptr;
  revive();
  adv(2000000);   // more than two resend intervals (15 min): what only the periodic exchange repairs is repaired
  if (!err.empty()) return err;
  // Components of the "can hear each other" graph.
  std::vector<int> comp(n); for (int i = 0; i < n; i++) comp[i] = i;
  for (bool ch = true; ch;) { ch = false; for (int i = 0; i < n; i++) for (uint32_t p : br[i]->peer_ips) for (int j = 0; j < n; j++) if (br[j]->ip == p && comp[j] != comp[i]) { const int a = std::min(comp[i], comp[j]); comp[i] = comp[j] = a; ch = true; } }
  auto agree = [&](Bridge &x, Bridge &y) {   // same_world, but without the bikes whose action was lost with the power
    bool any_lost = false; for (auto &t : truth) any_lost |= t.lost;   // (the slots depend on all bikes, so they are compared only if none)
    for (int bi = 0; bi < 4; bi++) {
      if (truth[bi].lost) continue;
      const uint8_t *a = addr_of(bikes[bi]);
      LocalBike *p = x.in_store(a), *q = y.in_store(a); const Meta *m = x.core.table().find(a), *o = y.core.table().find(a);
      if ((p == nullptr) != (q == nullptr)) return false;
      if (p && (std::memcmp(p->peer, q->peer, BLOB_LEN) || std::memcmp(p->our, q->our, BLOB_LEN) || (!any_lost && p->slot != q->slot))) return false;
      if ((m == nullptr) != (o == nullptr)) return false;
      if (m && (m->gen != o->gen || m->tomb != o->tomb || std::memcmp(m->origin, o->origin, 6))) return false;
    }
    return true;
  };
  std::set<std::string> live;   // bikes that are live in some table
  for (auto &x : br) for (auto &m : x->core.table().e) if (!m.tomb) live.insert(Bridge::k(m.addr));
  const bool overflow = (int) live.size() > br[0]->cap;
  for (int i = 0; i < n; i++) for (int j = i + 1; j < n; j++) if (!overflow && comp[i] == comp[j] && !agree(*br[i], *br[j])) {
    fail("bridges " + std::to_string(i) + " and " + std::to_string(j) + " do not agree");
    if (verbose) for (size_t k = w.sent_log.size() > 8 ? w.sent_log.size() - 8 : 0; k < w.sent_log.size(); k++) {
      Header h; uint8_t out[MAX_DATAGRAM]; size_t on = 0; auto &d = w.sent_log[k].data;
      if (open(KEY, d.data(), d.size(), h, out, sizeof out, on) == OpenResult::OK)
        std::printf("  sent %u->%u mac%02x clock %u session %llx ctr %u token %llx echo %llx\n", w.sent_log[k].src, w.sent_log[k].dst, h.mac[5], h.clock, (unsigned long long) h.session, h.counter, (unsigned long long) h.token, (unsigned long long) h.echo);
    }
    if (verbose) for (int q = 0; q < n; q++) {
      std::printf("  bridge %d (%s) store:", q, one_way ? "one-way" : "two-way");
      for (auto &b : br[q]->store) std::printf(" %02x/k%02x/s%d", b.addr[1], b.peer[20], b.slot);
      std::printf(" | table:");
      for (auto &m : br[q]->core.table().e) std::printf(" %02x:g%u%s%02x%s", m.addr[1], m.gen, m.tomb ? "T" : "L", m.origin[5], "");
      std::printf(" | lcp %d pending %zu applying %d clock %u peers %zu sends %d\n", (int) br[q]->core.local_check_pending(), br[q]->core.pending_count(), (int) br[q]->core.table().applying, br[q]->core.table().clock, br[q]->core.peer_count(), br[q]->sends);
      size_t from = std::getenv("BOND_SYNC_SIM_ALLLOG") ? 0 : (br[q]->logs.size() > 6 ? br[q]->logs.size() - 6 : 0);
      for (size_t l = from; l < br[q]->logs.size(); l++) std::printf("      log: %s\n", br[q]->logs[l].second.c_str());
    }
  }
  for (int i = 0; i < n; i++) {
    std::set<int> slots;
    for (auto &b : br[i]->store) { if (mixed_bike(b)) fail("a mixed record in a store at the end"); if (b.slot != NO_SLOT && !slots.insert(b.slot).second) fail("two bikes share a slot"); }
    if (br[i]->core.table().applying) {
      fail("the write marker is still set at the end");
      if (verbose) { const Table &t = br[i]->core.table(); std::printf("  bridge %d: marker on %02x, left_set %d, powered %d, store:", i, t.apply_addr[1], (int) t.left_set, (int) br[i]->powered);
        for (auto &b : br[i]->store) std::printf(" %02x/k%02x/%s", b.addr[1], b.peer[20], mixed_bike(b) ? "MIXED" : "ok");
        std::printf(" fail_write %d\n", br[i]->fail_write); }
    }
  }
  for (int bi = 0; bi < 4; bi++) {
    if (!truth[bi].known || !truth[bi].ordered) continue;
    for (int i = 0; i < n; i++) {
      LocalBike *o = br[i]->in_store(addr_of(bikes[bi])); const Meta *m = br[i]->core.table().find(addr_of(bikes[bi]));
      if (truth[bi].action == 2 && (o || (m && !m->tomb))) fail("bike " + std::to_string(bi) + " was cleared and is back on bridge " + std::to_string(i));
      if (truth[bi].action == 1 && !overflow) {
        if (!m || m->tomb) fail("bike " + std::to_string(bi) + " was paired and is lost on bridge " + std::to_string(i));
        else if (o ? o->peer[20] != truth[bi].fill : (int) br[i]->store.size() < br[i]->cap) fail("bike " + std::to_string(bi) + " is not on bridge " + std::to_string(i) + " with the last pairing's keys");
      }
    }
  }
  // Idle: no changes, nothing should reach the flash.
  std::vector<int> f0; for (auto &x : br) f0.push_back(x->flushes);
  std::vector<size_t> l0; for (auto &x : br) l0.push_back(x->logs.size());
  adv(600000);
  if (verbose) for (int i = 0; i < n; i++) {
    std::printf("  idle flushes bridge %d: %d (saves %d)\n", i, br[i]->flushes - f0[i], br[i]->saves);
    for (size_t k = l0[i]; k < br[i]->logs.size(); k++) if (br[i]->logs[k].second.find("answered") == std::string::npos) std::printf("      log: %s\n", br[i]->logs[k].second.c_str());
  }
  for (int i = 0; i < n; i++) { const int d = br[i]->flushes - f0[i]; if (flush_max && d > *flush_max) *flush_max = d; if (d > 2) fail("flash flushes while idle: " + std::to_string(d)); }
  if (verbose) std::printf("seed %llu: %d bridges, %s, stores %zu/%zu\n", (unsigned long long) seed, n, one_way ? "one-way" : "two-way", br[0]->store.size(), br[n - 1]->store.size());
  return err;
}

static const Meta *meta(Bridge &b, uint8_t a1) { return b.core.table().find(addr_of(a1)); }
static size_t tombs(Bridge &b) { size_t n = 0; for (auto &m : b.core.table().e) n += m.tomb; return n; }

int main(int argc, char **argv) {
  setvbuf(stdout, nullptr, _IONBF, 0);
  CHECK(MAX_RECORDS == 4 && MAX_TOMBSTONES == 8 && HEADER_LEN == 57 && RECORD_ENTRY_LEN == 161 && ENTRY_META_LEN == 18);

  // ===== Wire format =====
  LocalBike b1 = mkbike(0, 0x10, 0xa1), b2 = mkbike(1, 0x20, 0xb2);
  std::vector<Entry> es = {rec_entry(3, MAC_A, b1), rec_entry(5, MAC_B, b2), tomb_entry(4, MAC_C, addr_of(0x30))};
  std::vector<Entry> esr = {es[2], es[1], es[0]};
  uint8_t p1[MAX_PAYLOAD], p1r[MAX_PAYLOAD];
  size_t n1 = serialize_payload(es, p1, sizeof p1), n1r = serialize_payload(esr, p1r, sizeof p1r);
  CHECK(n1 == 1 + 2 * 161 + 18); CHECK(n1 == n1r && !std::memcmp(p1, p1r, n1));   // canonical order
  std::vector<Entry> back; CHECK(parse_payload(p1, n1, back) && back.size() == 3);
  CHECK(back[0].meta.gen == 3 && !std::memcmp(back[0].meta.origin, MAC_A, 6) && back[0].meta.hash == record_hash(b1.peer, b1.our) && back[0].meta.slot == 0);
  CHECK(back[0].meta.vhash == back[0].meta.hash);
  CHECK(back[2].meta.tomb == 1 && back[2].meta.gen == 4);
  CHECK(!parse_payload(p1, n1 - 1, back)); CHECK(!parse_payload(p1, n1 + 1, back));
  { uint8_t bad[MAX_PAYLOAD + 8];
    std::memcpy(bad, p1, n1); bad[0] = 13; CHECK(!parse_payload(bad, n1, back));
    std::memcpy(bad, p1, n1); bad[1 + 10] = 2; CHECK(!parse_payload(bad, n1, back));                       // flags
    std::memcpy(bad, p1, n1); bad[1 + 11] ^= 1; CHECK(!parse_payload(bad, n1, back));                      // entry address != record address
    std::memcpy(bad, p1, n1); std::memcpy(bad + 1, bad + 1 + 161, 18); CHECK(!parse_payload(bad, n1, back)); }   // duplicate address
  { std::vector<Entry> none; uint8_t pe[8]; CHECK(serialize_payload(none, pe, sizeof pe) == 1 && pe[0] == 0 && parse_payload(pe, 1, back) && back.empty()); }
  { std::vector<Entry> five; for (int i = 0; i < 5; i++) five.push_back(rec_entry(1, MAC_A, mkbike(0, 0x40 + i, i)));
    CHECK(serialize_payload(five, p1, sizeof p1) == 0);
    std::vector<Entry> nine; for (int i = 0; i < 9; i++) nine.push_back(tomb_entry(1, MAC_A, addr_of(0x50 + i)));
    CHECK(serialize_payload(nine, p1, sizeof p1) == 0);
    std::vector<Entry> full; for (int i = 0; i < 4; i++) full.push_back(rec_entry(1, MAC_A, mkbike(0, 0x40 + i, i)));
    for (int i = 0; i < 8; i++) full.push_back(tomb_entry(1, MAC_A, addr_of(0x50 + i)));
    size_t nf = serialize_payload(full, p1, sizeof p1); CHECK(nf == MAX_PAYLOAD);
    uint8_t nn[NONCE_LEN] = {0}; uint8_t pk[MAX_DATAGRAM];
    size_t lf = seal(KEY, H(KIND_DUAL, 0, MAC_A, 1), nn, p1, nf, pk, sizeof pk); CHECK(lf > 0 && lf <= MAX_DATAGRAM); }
  uint8_t nonce[NONCE_LEN]; for (int i = 0; i < 12; i++) nonce[i] = 0xc0 + i;
  uint8_t pl[MAX_PAYLOAD]; std::vector<Entry> two = {rec_entry(3, MAC_A, b1), rec_entry(5, MAC_B, b2)};
  size_t pn = serialize_payload(two, pl, sizeof pl);
  uint8_t pkt[MAX_DATAGRAM];
  const Header h0 = H(KIND_DUAL, 0, MAC_A, 7, 0x0807060504030201ull, 0x0d0c0b0a, 0x1817161514131211ull, 0x2827262524232221ull);
  size_t len = seal(KEY, h0, nonce, pl, pn, pkt, sizeof pkt);
  CHECK(len == HEADER_LEN + pn + TAG_LEN); CHECK(len == 57 + 1 + 2 * 161 + 16);
  CHECK(!std::memcmp(pkt, "EBS1", 4) && pkt[4] == VERSION && VERSION == 3 && pkt[5] == KIND_DUAL && pkt[6] == 0 && !std::memcmp(pkt + 7, MAC_A, 6) && pkt[13] == 7 && !std::memcmp(pkt + 45, nonce, 12));
  CHECK(pkt[17] == 1 && pkt[24] == 8 && pkt[25] == 0x0a && pkt[28] == 0x0d && pkt[29] == 0x11 && pkt[36] == 0x18 && pkt[37] == 0x21 && pkt[44] == 0x28);   // session, counter, token, echo, little endian
  CHECK(std::memcmp(pkt + HEADER_LEN, pl, pn) != 0);
  Header h; uint8_t out[MAX_DATAGRAM]; size_t on = 0;
  CHECK(open(KEY, pkt, len, h, out, sizeof out, on) == OpenResult::OK);
  CHECK(on == pn && !std::memcmp(out, pl, pn) && h.clock == 7 && h.kind == KIND_DUAL && !std::memcmp(h.mac, MAC_A, 6));
  CHECK(h.session == h0.session && h.counter == h0.counter && h.token == h0.token && h.echo == h0.echo);
  CHECK(seal(KEY, h0, nonce, pl, pn, pkt, 10) == 0);
  CHECK(seal(KEY, h0, nonce, pl, MAX_PAYLOAD + 1, pkt, sizeof pkt) == 0);
  len = seal(KEY, h0, nonce, pl, pn, pkt, sizeof pkt);
  int tampered = 0;
  for (size_t i = 0; i < len; i++) {   // every byte of header, ciphertext and tag is authenticated
    uint8_t t[MAX_DATAGRAM]; std::memcpy(t, pkt, len); t[i] ^= 0x01;
    OpenResult r = open(KEY, t, len, h, out, sizeof out, on);
    if (i < 4) CHECK(r == OpenResult::BAD_MAGIC);
    else if (i == 4) CHECK(r == OpenResult::BAD_VERSION);
    else { CHECK(r == OpenResult::BAD_TAG); if (r == OpenResult::BAD_TAG) tampered++; }
  }
  CHECK(tampered == (int) len - 5);
  uint8_t k2[32]; std::memcpy(k2, KEY, 32); k2[31] ^= 1;
  CHECK(open(k2, pkt, len, h, out, sizeof out, on) == OpenResult::BAD_TAG);
  CHECK(open(KEY, pkt, 10, h, out, sizeof out, on) == OpenResult::TOO_SHORT);
  CHECK(open(KEY, pkt, HEADER_LEN + TAG_LEN, h, out, sizeof out, on) == OpenResult::TOO_SHORT);
  { std::vector<uint8_t> big(MAX_DATAGRAM + 1, 0); std::memcpy(big.data(), pkt, 5);
    CHECK(open(KEY, big.data(), big.size(), h, out, sizeof out, on) == OpenResult::TOO_LONG); }
  CHECK(open(KEY, pkt, len - 1, h, out, sizeof out, on) == OpenResult::BAD_TAG);
  uint8_t kb[32];
  CHECK(parse_key_hex("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1F", kb) && kb[31] == 0x1f && kb[1] == 1);
  CHECK(!parse_key_hex("00", kb)); CHECK(!parse_key_hex(nullptr, kb));
  CHECK(!parse_key_hex("zz0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f", kb));

  // ===== Version order and table rules =====
  {
    Meta a{}, b{}; a.gen = 3; b.gen = 3; std::memcpy(a.origin, MAC_A, 6); std::memcpy(b.origin, MAC_B, 6);
    CHECK(compare_version(a, b) < 0 && compare_version(b, a) > 0 && compare_version(a, a) == 0);
    b.gen = 2; CHECK(compare_version(a, b) > 0);
    CHECK(remote_wins(nullptr, a)); CHECK(!remote_wins(&a, a)); CHECK(remote_wins(&b, a) && !remote_wins(&a, b));
    // equal (gen, origin): tombstone beats a record, then the greater record hash
    Meta r1{}, r2{}, t1{}; r1.vhash = 5; r2.vhash = 9; t1.tomb = 1;
    CHECK(compare_version(r1, r2) < 0 && compare_version(r2, r1) > 0 && compare_version(r2, t1) < 0 && compare_version(t1, t1) == 0);
    // `hash` (the store) is not part of the order
    r1.hash = 100; r2.hash = 1; r2.vhash = 5; CHECK(compare_version(r1, r2) == 0);
  }
  { Table t; CHECK(t.next_gen() == 1 && t.next_gen() == 2); CHECK(!t.observe_gen(1) && t.observe_gen(9) && t.clock == 9 && t.next_gen() == 10);
    CHECK(t.next_gen(1000) == 1000 && t.next_gen(1000) == 1001 && t.next_gen(5) == 1002);       // hybrid: max(clock + 1, unix)
    t.clock = UINT32_MAX - 1; CHECK(t.next_gen() == UINT32_MAX && t.next_gen() == UINT32_MAX);   // saturates, never wraps
  }
  {   // baseline() never turns a tombstone into a seed record, with a table or without
    std::vector<LocalBike> store = {mkbike(0, 0x10, 0xa1)};
    SeedRec sr; std::memcpy(sr.addr, store[0].addr, ADDR_LEN); sr.hash = record_hash(store[0].peer, store[0].our);
    for (int first = 0; first < 2; first++) {
      Table t; Meta tm{}; tm.gen = 7; tm.tomb = 1; std::memcpy(tm.addr, store[0].addr, ADDR_LEN); std::memcpy(tm.origin, MAC_A, 6); t.e.push_back(tm);
      baseline(t, store, {sr}, first != 0, MAC_B);
      CHECK(t.e.size() == 1 && t.e[0].tomb == 1 && t.e[0].gen == 7 && !std::memcmp(t.e[0].origin, MAC_A, 6));
    }
  }
  {   // local change detection
    Table t; std::vector<LocalBike> store = {mkbike(0, 0x10, 0xa1)};
    CHECK(baseline(t, store, {}, true, MAC_B) && !baseline(t, store, {}, false, MAC_B));
    CHECK(t.clock == 0 && t.e.size() == 1 && t.e[0].gen == 0 && !std::memcmp(t.e[0].origin, MAC_B, 6));   // no clock bump; the bridge's own MAC
    t.e.clear();
    SeedRec sr; std::memcpy(sr.addr, store[0].addr, ADDR_LEN); sr.hash = record_hash(store[0].peer, store[0].our);
    CHECK(baseline(t, store, {sr}, true, MAC_B) && !std::memcmp(t.e[0].origin, ZERO, 6));   // a seed record: zero origin
    t.e.clear(); store.push_back(mkbike(1, 0x20, 0xb2));
    CHECK(baseline(t, store, {sr}, false, MAC_B) && t.e.size() == 1 && t.find(addr_of(0x20)) == nullptr);   // with a table, a record that is neither is a change, not a start
    t.e.clear(); store.pop_back(); baseline(t, store, {sr}, true, MAC_B);
    CHECK(!differs(t, store));
    store.push_back(mkbike(1, 0x20, 0xb2)); CHECK(differs(t, store)); CHECK(commit_local(t, store, MAC_A) == 1);
    CHECK(t.clock == 1 && t.find(addr_of(0x20))->gen == 1 && t.find(addr_of(0x10))->gen == 0);   // only the new bike bumped
    CHECK(!differs(t, store));
    store[0].peer[30] ^= 1; CHECK(differs(t, store)); CHECK(commit_local(t, store, MAC_A) == 1 && t.find(addr_of(0x10))->gen == 2 && t.find(addr_of(0x20))->gen == 1);
    store[1].slot = 0; CHECK(!differs(t, store));                                               // a slot change is no change
    store.erase(store.begin());                                                                 // vanished: missing, not deleted
    CHECK(!differs(t, store) && commit_local(t, store, MAC_A) == 0 && t.find(addr_of(0x10))->tomb == 0 && t.clock == 2);
    CHECK(commit_deleted(t, addr_of(0x10), MAC_A) && t.find(addr_of(0x10))->tomb == 1 && t.find(addr_of(0x10))->gen == 3 && !differs(t, store));
    CHECK(!commit_deleted(t, addr_of(0x10), MAC_A) && !commit_deleted(t, addr_of(0x99), MAC_A));
    store.push_back(mkbike(0, 0x10, 0x33)); CHECK(differs(t, store) && commit_local(t, store, MAC_A) == 1 && t.find(addr_of(0x10))->tomb == 0 && t.find(addr_of(0x10))->gen == 4);
    store.push_back(mkbike(NO_SLOT, 0x77, 1)); CHECK(!differs(t, store));                      // an unknown bond without a slot is not synced
    CHECK(commit_local(t, store, MAC_A, 5000) == 0);
    store.erase(store.begin() + 1);                                                              // bike 0x10 deleted again: tombstone with the wall clock
    CHECK(commit_deleted(t, addr_of(0x10), MAC_A, 5000) && t.find(addr_of(0x10))->gen == 5000);
    // a leftover without a slot of a deleted bike is not a pairing
    store.push_back(mkbike(NO_SLOT, 0x10, 0x33));
    CHECK(!differs(t, store) && commit_local(t, store, MAC_A) == 0 && t.find(addr_of(0x10))->tomb == 1);
    CHECK(leftovers(t, store).size() == 1);
    store.back().slot = 0; CHECK(differs(t, store));                                              // with a slot it is a real re-pairing
    // tombstone cap: oldest dropped first
    Table c; std::vector<LocalBike> s2; for (int i = 0; i < 10; i++) { s2 = {mkbike(0, 0x60 + i, i)}; commit_local(c, s2, MAC_A); s2.clear(); commit_deleted(c, addr_of(0x60 + i), MAC_A); trim_table(c, s2); }
    size_t tb = 0; for (auto &m : c.e) tb += m.tomb; CHECK(tb == MAX_TOMBSTONES);
    CHECK(c.find(addr_of(0x60)) == nullptr && c.find(addr_of(0x69)) != nullptr);
    Meta old = tomb_entry(1, MAC_A, addr_of(0x90)).meta, nw = tomb_entry(900, MAC_A, addr_of(0x91)).meta;
    CHECK(c.tombstone_would_be_trimmed(old) && !c.tombstone_would_be_trimmed(nw));
    // missing entries do not grow the saved table: with 8 tombstones the room is 4, the lowest missing versions go first, never a bike in the store
    Table m; std::vector<LocalBike> in = {mkbike(0, 0x20, 1), mkbike(1, 0x21, 2)};
    for (int i = 0; i < 8; i++) { Meta x{}; std::memcpy(x.addr, addr_of(0x70 + i), ADDR_LEN); x.tomb = 1; x.gen = 100 + i; m.e.push_back(x); }
    for (int i = 0; i < 6; i++) { Meta x{}; std::memcpy(x.addr, i < 2 ? in[i].addr : addr_of(0x30 + i), ADDR_LEN); x.gen = i < 2 ? 1 : 10 + i; m.e.push_back(x); }
    trim_table(m, in);
    CHECK(m.e.size() == MAX_ENTRIES && m.find(in[0].addr) && m.find(in[1].addr) && !m.find(addr_of(0x32)) && !m.find(addr_of(0x33)) && m.find(addr_of(0x34)) && m.find(addr_of(0x35)));
  }
  {   // slot resolution
    Table t;
    auto add = [&](uint8_t a1, uint32_t gen, const uint8_t *o, uint8_t slot) { Meta x{}; std::memcpy(x.addr, addr_of(a1), ADDR_LEN); x.gen = gen; std::memcpy(x.origin, o, 6); x.slot = slot; t.e.push_back(x); };
    add(0x10, 2, MAC_A, 0); add(0x20, 2, MAC_B, 0);
    auto r = resolve_slots(t, 2);
    CHECK(r.size() == 2); for (auto &a : r) { if (!std::memcmp(a.addr, addr_of(0x20), 7)) CHECK(a.slot == 0); else CHECK(a.slot == 1); }
    add(0x30, 9, MAC_C, 1);
    r = resolve_slots(t, 2); int ns = 0; for (auto &a : r) { if (!std::memcmp(a.addr, addr_of(0x30), 7)) CHECK(a.slot == 1); if (!std::memcmp(a.addr, addr_of(0x20), 7)) CHECK(a.slot == 0); if (a.slot == NO_SLOT) ns++; }
    CHECK(ns == 1);
    Meta tomb{}; std::memcpy(tomb.addr, addr_of(0x40), 7); tomb.tomb = 1; tomb.gen = 99; tomb.slot = NO_SLOT; t.e.push_back(tomb);
    CHECK(resolve_slots(t, 2).size() == 3); CHECK(resolve_slots(t, 1).size() == 3);   // tombstones take no slot
  }

  // ===== The protocol, several bridges =====
  {   // a pairing reaches the others without a reflash, within seconds
    Cluster c({MAC_A, MAC_B, MAC_C});
    c.w.step(2000);
    CHECK(c[0].core.baseline_done() && c[0].core.clock() == 0);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    CHECK(c[1].store.size() == 1 && c[2].store.size() == 1 && same_world(c[0], c[1]) && same_world(c[0], c[2]));
    CHECK(c[0].count_logs("local change, clock 1, sent to 2 peer(s)", (int) Level::INFO) == 1);
    CHECK(c[1].count_logs("merged 1 bike(s)") == 1 && c[1].done_calls >= 1);
    int sends = c[0].sends; c.w.step(61000);
    CHECK(c[0].sends > sends && same_world(c[0], c[1]) && c[0].core.clock() == 1 && c[1].core.clock() == 1);   // resend repeats, changes nothing
    CHECK(c[1].count_logs("merged") == 1);
    for (Bridge *x : {&c[0], &c[1], &c[2]}) for (auto &l : x->logs) CHECK(l.second.find("a1a1a1") == std::string::npos);   // no key material in the log
  }
  {   // two bikes paired concurrently on two bridges: both survive on both; slot conflict resolved identically, no version bump
    Cluster c({MAC_A, MAC_B});
    c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c[1].set_bond(mkbike(0, 0x20, 0xb2)); c.w.step(15000);
    CHECK(c[0].store.size() == 2 && c[1].store.size() == 2 && same_world(c[0], c[1]));
    CHECK(c[0].in_store(addr_of(0x20))->slot == 0 && c[0].in_store(addr_of(0x10))->slot == 1);   // B's bike has the greater (gen, origin): keeps slot 0
    CHECK(c[0].core.clock() == 1 && c[1].core.clock() == 1 && meta(c[0], 0x10)->slot == 0);
    CHECK(!differs(c[0].core.table(), c[0].store) && !differs(c[1].core.table(), c[1].store));
    c.w.step(120000); CHECK(same_world(c[0], c[1]) && c[0].core.clock() == 1);
  }
  {   // three bikes, two slots: the oldest has no slot, on every bridge
    Cluster c({MAC_A, MAC_B, MAC_C}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 1)); c[1].set_bond(mkbike(1, 0x20, 2)); c[2].set_bond(mkbike(0, 0x30, 3)); c[2].cap = 4; c[0].cap = 4; c[1].cap = 4;
    c.w.step(20000);
    CHECK(same_world(c[0], c[1]) && same_world(c[1], c[2]) && c[0].store.size() == 3);
    int none = 0; for (auto &b : c[0].store) none += b.slot == NO_SLOT; CHECK(none == 1 && c[0].in_store(addr_of(0x10))->slot == NO_SLOT);
  }
  {   // same bike re-paired on two bridges at once: greater (gen, origin) wins; a later change beats an earlier one
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    c[0].set_bond(mkbike(0, 0x10, 0xc1)); c[1].set_bond(mkbike(0, 0x10, 0xd1)); c.w.step(15000);
    CHECK(same_world(c[0], c[1]) && c[0].store[0].peer[20] == 0xd1 && meta(c[0], 0x10)->gen == 2);   // equal gen: B's MAC is higher
    c[0].set_bond(mkbike(0, 0x10, 0xe1)); c.w.step(15000);
    CHECK(same_world(c[0], c[1]) && c[1].store[0].peer[20] == 0xe1 && meta(c[1], 0x10)->gen == 3);
    // replaying an old datagram changes nothing
    std::vector<uint8_t> old = c.w.sent_log[2].data;
    int w0 = c[1].writes + c[0].writes;
    c[1].core.on_datagram(c.w.now, c[0].ip, "replay", old.data(), old.size()); c.w.step(5000);
    CHECK(c[1].store[0].peer[20] == 0xe1 && c[1].writes + c[0].writes == w0);
  }
  {   // delete vs older record, delete vs newer re-pairing, an offline bridge
    Cluster c({MAC_A, MAC_B, MAC_C}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    c[2].online = false;
    c[0].delete_bond(addr_of(0x10)); c.w.step(15000);
    CHECK(c[1].store.empty() && meta(c[1], 0x10)->tomb == 1 && c[2].store.size() == 1);   // C was offline
    c[2].online = true; c.w.step(70000);
    CHECK(c[2].store.empty() && same_world(c[0], c[2]) && same_world(c[0], c[1]));
    c[1].set_bond(mkbike(0, 0x10, 0x77)); c.w.step(15000);                               // newer than the tombstone
    CHECK(c[0].store.size() == 1 && c[0].store[0].peer[20] == 0x77 && meta(c[0], 0x10)->tomb == 0 && same_world(c[0], c[2]));
  }
  {   // clearing every bond on one bridge clears them on all
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 1)); c[0].set_bond(mkbike(1, 0x20, 2)); c.w.step(15000);
    CHECK(c[1].store.size() == 2);
    c[0].delete_all(); c.w.step(15000);
    CHECK(c[1].store.empty() && tombs(c[1]) == 2 && same_world(c[0], c[1]));
  }

  // ===== Joining: a bridge without saved state must not lose against stale versions =====
  {
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    // Run the clock of the old cluster up to 50
    for (int i = 0; i < 25; i++) { c[0].set_bond(mkbike(0, 0x10, i)); c.w.step(8000); c[0].delete_bond(addr_of(0x10)); c.w.step(8000); }
    c[0].set_bond(mkbike(0, 0x10, 0xaa)); c.w.step(10000);
    CHECK(c[0].core.clock() >= 50 && c[1].store.size() == 1 && c[1].store[0].peer[20] == 0xaa);
    const uint32_t old_gen = meta(c[1], 0x10)->gen;
    // A new bridge F (erased flash) starts off the network, and the bike is paired with it
    World &w = c.w;
    Bridge F(w, 9, MAC_C); F.peer_ips = {1, 2}; F.online = false; F.boot(false);
    c[0].peer_ips.push_back(9); c[1].peer_ips.push_back(9);
    w.step(2000);
    F.set_bond(mkbike(0, 0x10, 0xbb)); w.step(30000);
    CHECK(F.core.clock() == 0 && !F.core.table().joined && F.count_logs("waiting to hear from a peer") == 1);   // held back, nothing recorded
    CHECK(c[0].store[0].peer[20] == 0xaa);
    F.online = true; w.step(15000);
    CHECK(F.core.table().joined && c[0].store[0].peer[20] == 0xbb && c[1].store[0].peer[20] == 0xbb && F.store[0].peer[20] == 0xbb);
    CHECK(meta(F, 0x10)->gen > old_gen && meta(c[0], 0x10)->gen == meta(F, 0x10)->gen);
    CHECK(F.sends >= 1 && c[0].count_logs("merged 1 bike(s)") >= 1);
  }
  {   // ... and learns the state within seconds, without waiting for the peers' resend
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    Bridge F(c.w, 9, MAC_C); F.peer_ips = {1, 2}; F.boot(false);
    c[0].peer_ips.push_back(9); c[1].peer_ips.push_back(9);
    c.w.step(3000);
    CHECK(F.store.size() == 1 && F.core.table().joined && F.count_logs("merged 1 bike(s)") == 1);   // the periodic interval is 60 s
  }
  {   // alone for three intervals: the change is recorded then
    Cluster c({MAC_A}); c[0].peer_ips = {7}; c[0].saved_valid = false; c[0].boot(false); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(100000);
    CHECK(c[0].core.clock() == 0 && c[0].count_logs("waiting to hear") == 1);
    c.w.step(100000);
    CHECK(c[0].core.clock() == 1 && meta(c[0], 0x10)->gen == 1);
  }
  {   // two NEW bridges do not release each other: a datagram of a bridge that is still joining does not count
    Cluster c({MAC_A, MAC_B}); for (auto &x : c.b) { x->saved_valid = false; x->boot(false); }
    c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(100000);
    CHECK(c[0].core.clock() == 0 && !c[0].core.table().joined && c[1].store.empty());
    c.w.step(100000);
    CHECK(c[0].core.clock() == 1 && c[1].store.size() == 1 && c[1].core.table().joined);   // then the first one settles and the second hears it
    c[1].set_bond(mkbike(0, 0x20, 0xb2)); c.w.step(10000);
    CHECK(c[0].store.size() == 2);                                                        // settled bridges record at once
  }
  {   // millis() wraps after 49.7 days: neither the join wait nor the pairing hold may come back
    Cluster c({MAC_A, MAC_B}); c[0].saved_valid = false; c[0].boot(false);
    c.w.now = 0xFFFFFFFFu - 30000;                                        // the boot deadline (3 intervals) lies across the wrap
    c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(20000);
    CHECK(c[0].core.table().joined && meta(c[1], 0x10) != nullptr);
    c[0].core.note_pairing_activity(c.w.now); c.w.step(40000);               // the hold (35 s) ends after the wrap
    c.w.jump(0x80000000u);                                                    // half a wrap later: a deadline that was kept would be "in the future" again
    c.w.step(2000);
    CHECK(!c[0].core.local_check_pending());
    c[1].set_bond(mkbike(0, 0x10, 0xb1)); c.w.step(15000);
    CHECK(c[0].store[0].peer[20] == 0xb1 && same_world(c[0], c[1]));        // not blocked by a stale hold
    Cluster d({MAC_A}); d[0].peer_ips = {7}; d[0].saved_valid = false; d[0].boot(false); d.w.now = 0xFFFFFFFFu - 100000; d.w.step(2000);
    d[0].set_bond(mkbike(0, 0x10, 0xa1)); d.w.step(200000);
    CHECK(d[0].core.clock() == 1);                                            // joined by timeout, across the wrap
    d.w.jump(0x80000000u); d.w.step(2000);
    d[0].set_bond(mkbike(0, 0x10, 0xa2)); d.w.step(10000);
    CHECK(d[0].core.clock() == 2);                                            // no new wait for a peer
  }
  {   // with a time source the generation is the wall clock: a fresh bridge wins even when it never waited
    Cluster c({MAC_A, MAC_B}, true); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    CHECK(meta(c[0], 0x10)->gen >= c.w.unix_base && meta(c[0], 0x10)->gen == meta(c[1], 0x10)->gen);
    // concurrent change on B, later by the clock but a lower MAC: the later one wins (no tie-break by MAC)
    c[1].set_bond(mkbike(0, 0x10, 0xb1)); c.w.step(7000); c[0].set_bond(mkbike(0, 0x10, 0xc1)); c[1].online = false; c.w.step(7000); c[1].online = true; c.w.step(15000);
    CHECK(same_world(c[0], c[1]) && c[1].store[0].peer[20] == 0xc1);
  }
  {   // a saved state that is gone on a bridge with bonds says so, and the bonds are only the starting point
    Cluster c({MAC_A}); World &w = c.w; Bridge F(w, 9, MAC_B); F.store = {mkbike(0, 0x10, 0x01)}; F.boot(false); w.step(2000);
    CHECK(F.count_logs("no saved sync state", (int) Level::WARN) == 1 && meta(F, 0x10)->gen == 0 && !std::memcmp(meta(F, 0x10)->origin, MAC_B, 6));
    CHECK(F.core.clock() == 0);
  }

  // ===== Item: tombstones for bonds the table does not know =====
  {   // a bike bonded here but not in the table (a leftover) is deleted by a winning tombstone
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[1].store.push_back(mkbike(NO_SLOT, 0x10, 0x01));                     // never recorded: no table entry
    c[0].set_bond(mkbike(0, 0x10, 0x01)); c.w.step(10000); c[0].delete_bond(addr_of(0x10)); c.w.step(15000);
    CHECK(c[1].store.empty() && meta(c[1], 0x10)->tomb == 1 && c[1].removes >= 1);
  }
  {   // the table says deleted but a bond without a slot is in the store: removed, never turned into a live record again
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0x01)); c.w.step(10000); c[0].delete_bond(addr_of(0x10)); c.w.step(15000);
    CHECK(c[1].store.empty() && meta(c[1], 0x10)->tomb == 1);
    uint32_t clk = c[1].core.clock(); uint32_t gen = meta(c[1], 0x10)->gen;
    c[1].store.push_back(mkbike(NO_SLOT, 0x10, 0x01)); c[1].core.mark_dirty(); c.w.step(15000);
    CHECK(c[1].store.empty() && meta(c[1], 0x10)->tomb == 1 && meta(c[1], 0x10)->gen == gen && c[1].core.clock() == clk && c[0].store.empty());
  }
  {   // a new pairing without a slot (two-bike component, address not resolved yet) is a pairing, not a leftover; and no purge during a hold
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0x01)); c.w.step(10000); c[0].delete_bond(addr_of(0x10)); c.w.step(15000);
    CHECK(c[1].store.empty() && meta(c[1], 0x10)->tomb == 1 && meta(c[1], 0x10)->hash != 0);
    c[1].set_bond(mkbike(NO_SLOT, 0x10, 0x09)); c.w.step(15000);
    CHECK(meta(c[1], 0x10)->tomb == 0 && c[1].store.size() == 1 && c[0].store.size() == 1 && c[0].store[0].peer[20] == 0x09);
    c[0].delete_bond(addr_of(0x10)); c.w.step(15000);
    c[1].core.note_pairing_activity(c.w.now); c[1].store.push_back(mkbike(NO_SLOT, 0x10, 0x09)); c[1].core.mark_dirty(); c.w.step(10000);
    CHECK(c[1].store.size() == 1);                                           // hold: the leftover is not purged yet
    c.w.step(40000);
    CHECK(c[1].store.empty());
  }
  {   // a tombstone that would be trimmed at once is neither stored nor saved nor does it touch advertising
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    Bridge &B = c[1];
    for (int i = 0; i < 8; i++) { c[0].set_bond(mkbike(0, 0x60 + i, i)); c.w.step(8000); c[0].delete_bond(addr_of(0x60 + i)); c.w.step(8000); }
    CHECK(tombs(B) == 8 && tombs(c[0]) == 8);
    int flush0 = B.flushes, done0 = B.done_calls;
    std::vector<Entry> old = {tomb_entry(1, MAC_C, addr_of(0xe0))};
    Forger f(c.w, B, MAC_C, 77); f.handshake(1); f.send(old, 1); c.w.step(2000);
    CHECK(B.core.table().find(addr_of(0xe0)) == nullptr && B.flushes == flush0 && B.done_calls == done0 && tombs(B) == 8);
  }

  // ===== Item: local changes are recorded before received entries are applied; pairing hold =====
  {   // a pairing that has not been recorded yet is not overwritten by a datagram that arrives meanwhile
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    c[0].set_bond(mkbike(0, 0x10, 0xc1)); c.w.step(500);                  // dirty, not yet looked at
    c[1].set_bond(mkbike(0, 0x10, 0xd1));                                   // B changes the same bike; its datagram reaches A in the same second
    c.w.step(30000);
    CHECK(same_world(c[0], c[1]) && c[0].store[0].peer[20] == 0xd1 && c[0].count_logs("sent to") >= 2);
    // the loser's change was recorded (gen 2 from A, gen 2 from B), then B won on the MAC: both bridges recorded their own change first
    CHECK(meta(c[0], 0x10)->gen == 3);   // B had seen A's gen 2 before it recorded its own change: Lamport, so gen 3
  }
  {   // REPEAT_PAIRING: the bond vanishes while the user pairs again; nothing is recorded as deleted, the new bond replaces the old
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    c[0].core.note_pairing_activity(c.w.now); c[0].drop_bond(addr_of(0x10)); c.w.step(6000);
    CHECK(meta(c[0], 0x10)->tomb == 0 && c[1].store.size() == 1);
    c[0].set_bond(mkbike(0, 0x10, 0xe1)); c.w.step(15000);
    CHECK(c[1].store[0].peer[20] == 0xe1 && meta(c[1], 0x10)->tomb == 0 && tombs(c[1]) == 0 && tombs(c[0]) == 0);
    // a pairing that never completes: no deletion either; B sends the bond back once the hold is over
    c[0].core.note_pairing_activity(c.w.now); c[0].drop_bond(addr_of(0x10)); c.w.step(30000);
    CHECK(c[0].store.empty() && meta(c[0], 0x10)->tomb == 0);              // still within the 35 s: nothing is taken back
    c.w.step(70000);
    CHECK(c[0].store.size() == 1 && c[0].store[0].peer[20] == 0xe1 && c[1].store.size() == 1 && tombs(c[0]) == 0 && tombs(c[1]) == 0);
    // an explicit delete (clear_bonding) is recorded at once, hold or not
    c[0].core.note_pairing_activity(c.w.now); c[0].delete_bond(addr_of(0x10)); c.w.step(3000);
    CHECK(meta(c[0], 0x10)->tomb == 1 && c[1].store.empty());
    // a link that is not encrypted yet keeps the hold going past the 35 s
    c[0].set_bond(mkbike(0, 0x10, 0xf2)); c.w.step(10000);
    c[0].pairing_link = true; c[0].core.note_pairing_activity(c.w.now); c[0].drop_bond(addr_of(0x10)); c.w.step(80000);
    CHECK(c[0].store.empty() && meta(c[0], 0x10)->tomb == 0 && c[1].store.size() == 1);
    c[0].pairing_link = false; c.w.step(70000);
    CHECK(c[0].store.size() == 1 && c[1].store.size() == 1 && tombs(c[0]) == 0);
  }
  {   // a deferred entry (bike connected) does not stop the periodic resend, and is applied when the bike disconnects
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    c[1].connected.insert(Bridge::k(addr_of(0x10)));
    c[0].set_bond(mkbike(0, 0x10, 0xc1)); c.w.step(10000);
    CHECK(c[1].store[0].peer[20] == 0xa1 && c[1].core.pending_count() == 1);
    int s0 = c[1].sends; c.w.step(130000);
    CHECK(c[1].sends >= s0 + 2 && c[1].store[0].peer[20] == 0xa1);
    c[1].connected.clear(); c.w.step(2000);
    CHECK(c[1].store[0].peer[20] == 0xc1 && c[1].core.pending_count() == 0 && same_world(c[0], c[1]));
  }
  {   // more bikes than the store holds: the extra one is ignored, nothing is evicted
    Cluster c({MAC_A, MAC_B}); c.w.step(2000); c[0].cap = 5; c[1].cap = 2;
    c[0].set_bond(mkbike(0, 0x10, 1)); c[0].set_bond(mkbike(1, 0x20, 2)); c[0].set_bond(mkbike(1, 0x30, 3)); c.w.step(20000);
    CHECK(c[1].store.size() == 2 && c[1].removes == 0 && c[1].count_logs("than the bond store holds", (int) Level::WARN) >= 1 && c[1].count_logs("cannot be used") == 0);
  }

  // ===== Generation 0 never overwrites a different local bond =====
  auto upgraded = [](Cluster &c) { for (auto &x : c.b) { x->saved_valid = false; x->boot(false); } };
  {   // two bridges upgraded with different keys for the bike: both keep theirs, the one that would have lost says so;
      // a real re-pairing on one of them resolves it for both
    Cluster c({MAC_A, MAC_B}); upgraded(c);
    c[0].store = {mkbike(0, 0x10, 0x01)}; c[1].store = {mkbike(0, 0x10, 0x02)};
    c.w.step(15000);
    CHECK(c[0].store[0].peer[20] == 0x01 && c[1].store[0].peer[20] == 0x02 && c[0].writes == 0 && c[1].writes == 0);
    CHECK(c[0].count_logs("differs between bridges", (int) Level::WARN) == 1 && c[0].core.clock() == 0 && c[1].core.clock() == 0);
    c.w.step(130000);
    CHECK(c[0].count_logs("differs between bridges") == 1 && c[0].store[0].peer[20] == 0x01);   // once, not at every resend
    c.w.step(60000);                                                          // both have finished joining (three intervals)
    c[0].set_bond(mkbike(0, 0x10, 0x03)); c.w.step(15000);
    CHECK(same_world(c[0], c[1]) && c[1].store[0].peer[20] == 0x03 && meta(c[1], 0x10)->gen == 1);
  }
  {   // a seed against bonds from before sync: the same, nothing is overwritten; a seed on an empty bridge is taken
    Cluster c({MAC_A, MAC_B, MAC_C}); upgraded(c);
    c[0].store = {mkbike(0, 0x10, 0x01)}; c[1].store = {mkbike(0, 0x10, 0x02)}; c[1].seed_from_store();
    c.w.step(15000);
    CHECK(c[0].store[0].peer[20] == 0x01 && c[1].store[0].peer[20] == 0x02 && c[0].writes + c[1].writes == 0);
    CHECK(c[2].store.size() == 1 && c[2].core.clock() == 0 && meta(c[2], 0x10)->gen == 0);       // the empty bridge took one of them
    // identical seeds on three bridges write nothing
    Cluster d({MAC_A, MAC_B, MAC_C}); upgraded(d); for (auto &x : d.b) { x->store = {mkbike(0, 0x10, 0x01)}; x->seed_from_store(); }
    d.w.step(15000); CHECK(d[0].writes + d[1].writes + d[2].writes == 0 && d[0].core.clock() == 0 && d[0].done_calls + d[1].done_calls + d[2].done_calls == 0);
  }

  // ===== Datagram checks =====
  {
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    uint8_t bad[MAX_DATAGRAM]; std::vector<uint8_t> good = c.w.sent_log.back().data; std::memcpy(bad, good.data(), good.size()); bad[good.size() - 1] ^= 1;
    c[1].core.on_datagram(c.w.now, 5, "x", bad, good.size()); c[1].core.on_datagram(c.w.now + 100, 5, "x", bad, good.size());
    CHECK(c[1].count_logs("failed authentication") == 1);                  // once a minute per sender
    c[1].core.on_datagram(c.w.now + 61000, 5, "x", bad, good.size());
    CHECK(c[1].count_logs("failed authentication") == 2);
    {   // without a flood, four bridges with a wrong key are all named
      c.w.step(122000); size_t n0 = c[1].count_logs("failed authentication");
      for (int k = 0; k < 3; k++) for (uint32_t ip = 20; ip < 24; ip++) c[1].core.on_datagram(c.w.now, ip, "x", bad, good.size());
      CHECK(c[1].count_logs("failed authentication") - n0 == 4);
    }
    // changing sender addresses push each other out of the table per sender: the overall limit holds
    c.w.step(122000);
    {
      auto ver = good; ver[4] ^= 0x7f;                                       // another protocol version: needs no key
      auto junk = good; junk[0] ^= 1;
      auto flood = [&](const std::vector<uint8_t> &d, const char *line) {
        size_t n0 = c[1].count_logs(line);
        for (uint32_t i = 0; i < 1000; i++) c[1].core.on_datagram(c.w.now, 5000 + i, "x", d.data(), d.size());
        return c[1].count_logs(line) - n0;
      };
      const std::vector<uint8_t> wrong(bad, bad + good.size());
      CHECK(flood(ver, "another sync protocol version") == 4);
      CHECK(flood(wrong, "failed authentication") == 0);                     // one limit for both lines
      CHECK(flood(junk, "Dropped datagram") == 4);
      c.w.step(61000);
      CHECK(flood(wrong, "failed authentication") == 4 && flood(ver, "another sync protocol version") == 0);
      c.w.step(61000);
      CHECK(flood(junk, "Dropped datagram") == 4 && flood(wrong, "failed authentication") == 4);   // junk does not hide the others
      Forger o(c.w, c[1], MAC_C, 6, KIND_SINGLE);                            // datagrams of the other kind
      for (int i = 0; i < 1000; i++) { o.ip = 7000 + i; o.send({}, 1); }
      CHECK(c[1].count_logs("single and dual bridges do not sync") == 4);
      c.w.step(61000);                                                       // the checks below start with free limits
    }
    const size_t k0 = c[1].count_logs("single and dual bridges do not sync");
    // a datagram of a bridge of the other kind (single-bike component)
    std::vector<Entry> e1 = {rec_entry(9, MAC_C, mkbike(0, 0x55, 5))};
    Forger other(c.w, c[1], MAC_C, 6, KIND_SINGLE); other.send(e1, 9); other.send(e1, 9);
    CHECK(c[1].count_logs("single and dual bridges do not sync", (int) Level::WARN) == k0 + 1 && c[1].core.table().find(addr_of(0x55)) == nullptr && c[1].core.clock() == 1);
    // our own datagram is ignored
    Forger own(c.w, c[1], c[1].mac, 6); own.send(e1, 9); own.send(e1, 9);
    CHECK(c[1].core.table().find(addr_of(0x55)) == nullptr && c[1].core.clock() == 1);
    // no "too far ahead" refusal (the clock is a maximum, so nobody is cut off); only the end of the number range
    Forger f(c.w, c[1], MAC_C, 7); f.handshake(5);
    f.send({rec_entry(1 + (1u << 24) + 1, MAC_C, mkbike(0, 0x55, 5))}, 5);
    CHECK(c[1].core.clock() == 2 + (1u << 24));
    f.send({rec_entry(UINT32_MAX - (1u << 20) + 1, MAC_C, mkbike(0, 0x56, 5))}, 5); f.send({rec_entry(UINT32_MAX - (1u << 20) + 1, MAC_C, mkbike(0, 0x56, 5))}, 5);
    CHECK(c[1].core.clock() == 2 + (1u << 24) && c[1].count_logs("end of the number range", (int) Level::WARN) == 1);
    f.send({rec_entry(UINT32_MAX - (1u << 20), MAC_C, mkbike(0, 0x56, 5))}, 5);
    CHECK(c[1].core.clock() == UINT32_MAX - (1u << 20));
  }
  {   // a time source that is not valid never makes a bridge drop datagrams; it says so now and then; a clock a day ahead is taken and noted
    Cluster c({MAC_A}, true); c[0].time_valid = false; c.w.step(2000);
    Forger f(c.w, c[0], MAC_C, 6); f.handshake(5);
    f.send({rec_entry(3, MAC_C, mkbike(0, 0x56, 5))}, 5); c.w.step(2000);
    CHECK(c[0].store.size() == 1 && c[0].core.clock() == 5);
    CHECK(c[0].count_logs("time is not valid yet", (int) Level::WARN) == 1); c.w.step(300000); CHECK(c[0].count_logs("time is not valid yet") == 1);
    c.w.step(300000); CHECK(c[0].count_logs("time is not valid yet") == 2);                  // once per 10 minutes
    c[0].time_valid = true;
    uint32_t u = c.w.unix_base + c.w.now / 1000;
    f.send({rec_entry(u + 86400 + 100, MAC_C, mkbike(0, 0x57, 5))}, u + 86400 + 100); c.w.step(2000);
    CHECK(c[0].core.clock() == u + 86400 + 100 && c[0].count_logs("more than a day ahead", (int) Level::WARN) == 1 && c[0].in_store(addr_of(0x57)) != nullptr);
  }
  {   // a clock that jumps ahead and back: the later pairing on another bridge still wins (Lamport catch-up)
    Cluster c({MAC_A, MAC_B}, true); c.w.step(2000);
    c[0].time_off = 10000000;                                                // A's RTC is 115 days ahead
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    CHECK(c[1].store.size() == 1 && meta(c[1], 0x10)->gen > c.w.unix_base + 9000000);
    c[0].time_off = 0;                                                       // and back to the real time
    c[1].set_bond(mkbike(0, 0x10, 0xb1)); c.w.step(10000);
    CHECK(same_world(c[0], c[1]) && c[0].store[0].peer[20] == 0xb1 && meta(c[0], 0x10)->gen == meta(c[1], 0x10)->gen);
    c[0].set_bond(mkbike(0, 0x10, 0xc1)); c.w.step(10000);                    // later still, from the bridge with the repaired clock
    CHECK(same_world(c[0], c[1]) && c[1].store[0].peer[20] == 0xc1);
  }
  {   // some bridges with a time source, some without: the counter-only one follows the wall-clock one, and its later change still wins
    Cluster c({MAC_A, MAC_B}); c[0].has_time = true; c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    CHECK(meta(c[1], 0x10)->gen >= c.w.unix_base);
    c[1].set_bond(mkbike(0, 0x10, 0xb1)); c.w.step(10000);
    CHECK(same_world(c[0], c[1]) && c[0].store[0].peer[20] == 0xb1);
    c[0].set_bond(mkbike(0, 0x10, 0xc1)); c.w.step(10000);
    CHECK(same_world(c[0], c[1]) && c[1].store[0].peer[20] == 0xc1);
  }
  {   // the tombstone/record order that the merge uses, as a table of decisions
    struct Case { uint32_t lg; const uint8_t *lo; uint32_t rg; const uint8_t *ro; bool wins; };
    Case cs[] = {{1, MAC_A, 2, MAC_A, true}, {2, MAC_A, 1, MAC_C, false}, {2, MAC_A, 2, MAC_B, true}, {2, MAC_B, 2, MAC_A, false}, {2, MAC_A, 2, MAC_A, false}};
    for (auto &x : cs) { Meta l{}, r{}; l.gen = x.lg; r.gen = x.rg; std::memcpy(l.origin, x.lo, 6); std::memcpy(r.origin, x.ro, 6); CHECK(remote_wins(&l, r) == x.wins); }
  }

  // ===== A bond that is missing is restored, never turned into a deletion =====
  {   // a lost bond store (empty store after a reboot): the others send the bond back
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    c[0].reboot(false); c.w.step(70000);
    CHECK(c[0].store.size() == 1 && c[0].store[0].peer[20] == 0xa1 && tombs(c[0]) == 0 && tombs(c[1]) == 0);
    CHECK(c[1].store.size() == 1 && meta(c[1], 0x10)->tomb == 0 && same_world(c[0], c[1]));
  }
  {   // `sync:` removed from the firmware, the bond cleared, `sync:` added again: the old table meets an empty store; the newer bond of the others wins
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    c[0].online = false; c[1].set_bond(mkbike(0, 0x10, 0xb1)); c.w.step(10000);
    c[0].store.clear(); c[0].reboot(); c[0].online = true; c.w.step(70000);
    CHECK(c[0].store.size() == 1 && c[0].store[0].peer[20] == 0xb1 && tombs(c[0]) == 0 && tombs(c[1]) == 0 && same_world(c[0], c[1]));
  }
  {   // the stack evicts a bond (or a re-pairing fails): not a deletion either, on a running bridge
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    c[0].drop_bond(addr_of(0x10)); c.w.step(20000);
    CHECK(meta(c[0], 0x10)->tomb == 0 && meta(c[1], 0x10)->tomb == 0 && c[1].store.size() == 1 && c[1].removes == 0);
    c.w.step(70000);
    CHECK(c[0].store.size() == 1 && tombs(c[0]) == 0 && tombs(c[1]) == 0 && same_world(c[0], c[1]));
  }
  {   // a deletion by the user (clear bond) is recorded in the same call, saved with a flush, and survives a reboot right after it
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    int fl = c[0].flushes;
    c[0].delete_bond(addr_of(0x10));
    CHECK(meta(c[0], 0x10)->tomb == 1 && c[0].flushes > fl && c[0].saved.find(addr_of(0x10)) != nullptr && c[0].saved.find(addr_of(0x10))->tomb == 1);
    c[0].reboot(); c.w.step(70000);
    CHECK(c[1].store.empty() && meta(c[1], 0x10)->tomb == 1 && c[0].store.empty() && meta(c[0], 0x10)->tomb == 1);
    // a bond that is still in the store was not deleted
    c[0].set_bond(mkbike(0, 0x20, 0xa2)); c.w.step(10000);
    c[0].core.note_deleted(c.w.now, addr_of(0x20)); c.w.step(1000);
    CHECK(meta(c[0], 0x20)->tomb == 0 && c[0].count_logs("still in the store") == 1);
  }
  {   // a bridge that has not joined records the deletion when the wait is over, and does not take the bond back meanwhile
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    Bridge F(c.w, 9, MAC_C); F.peer_ips = {1, 2}; F.online = false; F.store = {mkbike(0, 0x10, 0x01)}; F.boot(false);
    c[0].peer_ips.push_back(9); c[1].peer_ips.push_back(9);
    c.w.step(2000);
    F.delete_bond(addr_of(0x10)); c.w.step(5000);
    CHECK(meta(F, 0x10)->tomb == 0 && F.store.empty());
    F.online = true; c.w.step(15000);
    CHECK(F.core.table().joined && meta(F, 0x10)->tomb == 1 && F.store.empty() && c[0].store.empty() && c[1].store.empty() && meta(c[0], 0x10)->tomb == 1);
  }
  {   // a store that is full: a bond that is sent back is ignored and said so at most once a minute
    Cluster c({MAC_A, MAC_B}); c.w.step(2000); c[0].cap = 5; c[1].cap = 5;
    c[1].set_bond(mkbike(0, 0x10, 1)); c.w.step(10000);
    c[0].reboot(false);
    for (int i = 0; i < 4; i++) c[0].set_bond(mkbike(NO_SLOT, 0x21 + i, 0x30 + i));
    c.w.step(60000);
    CHECK(c[0].in_store(addr_of(0x10)) == nullptr && c[0].store.size() == 4 && tombs(c[0]) == 0);
    size_t n = c[0].count_logs("than the bond store holds"); c.w.step(180000);
    CHECK(n >= 1 && n <= 2 && c[0].count_logs("than the bond store holds") <= n + 4 && c[0].in_store(addr_of(0x10)) == nullptr);
  }

  // ===== Joined survives a reboot; the seed is only what the string holds =====
  {   // a new bridge that boots without network, is restarted, and is paired afterwards: its pairing still wins
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    for (int i = 0; i < 10; i++) { c[0].set_bond(mkbike(0, 0x10, i)); c.w.step(8000); c[0].delete_bond(addr_of(0x10)); c.w.step(8000); }
    c[0].set_bond(mkbike(0, 0x10, 0xaa)); c.w.step(10000);
    const uint32_t old_gen = meta(c[1], 0x10)->gen; CHECK(old_gen >= 20);
    Bridge F(c.w, 9, MAC_C); F.peer_ips = {1, 2}; F.online = false; F.boot(false);
    c[0].peer_ips.push_back(9); c[1].peer_ips.push_back(9);
    c.w.step(2000);
    CHECK(F.saved_valid && !F.saved.joined);
    F.reboot();                                                               // still no network
    F.set_bond(mkbike(0, 0x10, 0xbb)); c.w.step(30000);
    CHECK(F.core.clock() == 0 && !F.core.table().joined && F.count_logs("waiting to hear") >= 1 && c[0].store[0].peer[20] == 0xaa);
    F.online = true; c.w.step(20000);
    CHECK(F.saved.joined && meta(F, 0x10)->gen > old_gen && c[0].store[0].peer[20] == 0xbb && c[1].store[0].peer[20] == 0xbb);
    F.reboot(); c.w.step(1000);
    CHECK(F.core.table().joined);                                             // a settled bridge stays settled
  }
  {   // the join wait runs only while the network is up
    Cluster c({MAC_A}); c[0].peer_ips = {7}; c[0].saved_valid = false; c[0].boot(false); c[0].online = false; c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(400000);
    CHECK(c[0].core.clock() == 0);
    c[0].online = true; c.w.step(100000);
    CHECK(c[0].core.clock() == 0);
    c.w.step(100000);
    CHECK(c[0].core.clock() == 1 && c[0].saved.joined);                       // recorded after the wait, and then saved as joined
  }
  {   // a pairing made before a reboot of a bridge with seed bonds is a local change, not a seed
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    Bridge F(c.w, 9, MAC_C); F.peer_ips = {1, 2}; F.online = false; F.boot(false);
    F.store = {mkbike(0, 0x10, 0x01)}; F.seed_from_store();
    c[0].peer_ips.push_back(9); c[1].peer_ips.push_back(9);
    c.w.step(2000);
    F.set_bond(mkbike(0, 0x20, 0x02)); c.w.step(6000);                       // paired, waiting to be recorded
    F.reboot(); c.w.step(3000);
    CHECK(F.store.size() == 2 && meta(F, 0x10)->gen == 0 && !std::memcmp(meta(F, 0x10)->origin, ZERO, 6));
    F.online = true; c.w.step(20000);
    CHECK(meta(F, 0x20)->gen > 0 && !std::memcmp(meta(F, 0x20)->origin, F.mac, 6) && c[0].store.size() == 2 && c[1].store.size() == 2);
  }

  // ===== Slots =====
  {   // after a local deletion the remaining bike has the same slot on every bridge
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 1)); c[1].set_bond(mkbike(0, 0x20, 2)); c.w.step(20000);
    CHECK(c[0].in_store(addr_of(0x20))->slot == 0 && c[0].in_store(addr_of(0x10))->slot == 1 && same_world(c[0], c[1]));
    c[1].delete_bond(addr_of(0x20)); c.w.step(10000);
    CHECK(c[0].in_store(addr_of(0x10))->slot == 0 && c[1].in_store(addr_of(0x10))->slot == 0 && same_world(c[0], c[1]));
    // and after a local pairing
    c[1].set_bond(mkbike(0, 0x30, 3)); c.w.step(10000);
    CHECK(same_world(c[0], c[1]) && c[0].in_store(addr_of(0x30))->slot == 0 && c[0].in_store(addr_of(0x10))->slot == 1);
  }
  {   // a slot move that was still waiting at a shutdown is made after the next boot
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 1)); c[1].set_bond(mkbike(0, 0x20, 2)); c.w.step(20000);
    c[0].reboot(); c[0].store[0].slot = c[0].store[1].slot = 0; c[0].store[1].slot = NO_SLOT;      // the slots are not what the table resolves to
    c[0].reboot(); c.w.step(2000);
    CHECK(c[0].in_store(addr_of(0x20))->slot == 0 && c[0].in_store(addr_of(0x10))->slot == 1);
  }

  // ===== Replays =====
  {   // a recorded datagram is authentic for ever; it changes nothing: after many later deletions, a receiver reboot, a sender reboot
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    std::vector<uint8_t> D;                                                  // A -> B, carrying the bond
    for (auto &p : c.w.sent_log) if (p.src == 1 && p.dst == 2 && p.data.size() == HEADER_LEN + 1 + 161 + TAG_LEN) D = p.data;
    CHECK(!D.empty());
    c[0].delete_bond(addr_of(0x10)); c.w.step(8000);
    for (int i = 0; i < 9; i++) { c[0].set_bond(mkbike(0, 0x60 + i, i)); c.w.step(8000); c[0].delete_bond(addr_of(0x60 + i)); c.w.step(8000); }
    CHECK(tombs(c[1]) == MAX_TOMBSTONES && c[1].core.table().find(addr_of(0x10)) == nullptr);   // the tombstone of the bike is trimmed away by now
    int w0 = c[1].writes, s0 = c[1].sends;
    for (int i = 0; i < 200; i++) c[1].core.on_datagram(c.w.now, 1, "replay", D.data(), D.size());
    c.w.step(2000);
    CHECK(c[1].store.empty() && c[1].writes == w0 && meta(c[1], 0x10) == nullptr);
    CHECK(c[1].sends - s0 <= 3);                                             // 200 replays make no flood of answers
    c[1].reboot(); c.w.step(100);                                            // the receiver forgot the sessions and tokens
    s0 = c[1].sends;
    for (int i = 0; i < 200; i++) c[1].core.on_datagram(c.w.now, 1, "replay", D.data(), D.size());
    CHECK(c[1].store.empty() && c[1].writes == w0 && meta(c[1], 0x10) == nullptr && c[1].sends - s0 <= 1);
    c.w.step(5000);
    CHECK(c[1].store.empty());
    c[0].reboot(); c.w.step(5000);                                           // the sender has a new session
    for (int i = 0; i < 20; i++) c[1].core.on_datagram(c.w.now, 1, "replay", D.data(), D.size());
    CHECK(c[1].store.empty() && meta(c[1], 0x10) == nullptr);
    c[0].set_bond(mkbike(0, 0x70, 0x33)); c.w.step(70000);                   // the real sender is still heard after that
    CHECK(c[1].store.size() == 1 && c[1].store[0].peer[20] == 0x33 && same_world(c[0], c[1]));
  }
  {   // a lost datagram does not stop the handshake: the next resend continues; and once both tokens are known, nobody answers
    Cluster c({MAC_A, MAC_B, MAC_C}); c.w.step(2000);
    int n = 0; const uint32_t until = c.w.now + 40000;
    c.w.lose = [&](const World::Pkt &) { return (n++ % 3) != 2 && c.w.now < until; };
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(250000);
    CHECK(same_world(c[0], c[1]) && same_world(c[0], c[2]) && c[2].store.size() == 1);
    int before = c[0].sends + c[1].sends + c[2].sends; c.w.step(120000);
    CHECK(c[0].sends + c[1].sends + c[2].sends - before <= 3 * 2 * 2 + 2 && same_world(c[0], c[1]));   // two resend rounds of three bridges to two peers each
  }

  // ===== Clearing every bond walks a table that changes =====
  {   // eight tombstones in front of two live bikes: both bikes get their tombstone, the oldest tombstones go
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    Table t; t.joined = true; t.clock = 50;
    auto add = [&](uint8_t a1, uint32_t g, uint8_t tomb, uint8_t slot) {
      Meta m{}; std::memcpy(m.addr, addr_of(a1), ADDR_LEN); m.gen = g; m.tomb = tomb; m.slot = slot; std::memcpy(m.origin, MAC_A, 6);
      LocalBike b = mkbike(slot, a1, a1); if (!tomb) m.hash = m.vhash = record_hash(b.peer, b.our); t.e.push_back(m); };
    add(0x60, 1, 1, NO_SLOT); add(0x10, 40, 0, 0); add(0x20, 41, 0, 1); for (int i = 1; i < 8; i++) add(0x60 + i, 10 + i, 1, NO_SLOT);
    for (Bridge *x : {&c[0], &c[1]}) { x->saved = t; x->saved_valid = true; x->store = {mkbike(0, 0x10, 0x10), mkbike(1, 0x20, 0x20)}; x->reboot(); }
    c.w.step(5000); c[0].delete_all(); c.w.step(100);
    CHECK(meta(c[0], 0x10) && meta(c[0], 0x10)->tomb && meta(c[0], 0x20) && meta(c[0], 0x20)->tomb && c[0].store.empty());
    CHECK(tombs(c[0]) == MAX_TOMBSTONES && c[0].core.table().e.size() == MAX_TOMBSTONES);
    c.w.step(130000);
    CHECK(c[1].store.empty() && meta(c[1], 0x10) && meta(c[1], 0x10)->tomb && meta(c[1], 0x20) && meta(c[1], 0x20)->tomb && same_world(c[0], c[1]));
  }

  // ===== A power cut while a received bond is written =====
  {   // B is cut off at each point of applying A's re-pairing; nothing it finds in the store afterwards is a pairing of its own
    for (int stage : {0, 1, 2, 3}) {   // 3: the marker itself is not saved
      Cluster c({MAC_A, MAC_B}); c.w.step(2000);
      c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
      const uint32_t g0 = meta(c[1], 0x10)->gen; CHECK(g0 > 0 && c[1].store[0].peer[20] == 0xa1);
      const LocalBike nb = mkbike(0, 0x10, 0xc1);
      if (stage == 3) c[1].cut_save = 1; else c[1].cut_write = stage;
      c[0].set_bond(nb); c.w.step(9000);
      CHECK(!c[1].powered);
      CHECK(stage == 3 ? !c[1].saved.applying : c[1].saved.applying);                       // armed before the first write, and only then
      CHECK(c[1].saved.find(addr_of(0x10))->gen == g0);                                       // the table is the old one
      c[1].online = false; c[1].reboot(); c.w.step(120000);                                   // alone for a while
      // stage 2: both records were written, so the update is finished at boot, alone; before that it is undone
      CHECK(stage == 2 ? meta(c[1], 0x10)->gen == meta(c[0], 0x10)->gen && c[1].store[0].peer[20] == 0xc1
                       : meta(c[1], 0x10)->gen == g0 && !std::memcmp(meta(c[1], 0x10)->origin, MAC_A, 6) && !std::memcmp(meta(c[0], 0x10)->origin, MAC_A, 6));
      CHECK(c[0].store[0].peer[20] == 0xc1 && c[0].store[0].our[20] == nb.our[20] && meta(c[0], 0x10)->gen > g0 && tombs(c[0]) == 0);   // nothing reached A
      c[1].online = true; c.w.step(70000);
      CHECK(c[1].store.size() == 1 && !std::memcmp(c[1].store[0].peer, nb.peer, BLOB_LEN) && !std::memcmp(c[1].store[0].our, nb.our, BLOB_LEN));
      CHECK(same_world(c[0], c[1]) && !c[1].core.table().applying && !c[1].saved.applying && tombs(c[1]) == 0);
    }
  }
  {   // a bike B did not know: its bond is complete but not recorded when the power goes; B finishes the update alone
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[1].cut_write = 2; c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(9000);
    CHECK(!c[1].powered && c[1].store.size() == 1);
    c[1].online = false; c[1].reboot(); c.w.step(120000);
    CHECK(meta(c[1], 0x10) && meta(c[1], 0x10)->gen == meta(c[0], 0x10)->gen && !std::memcmp(meta(c[1], 0x10)->origin, MAC_A, 6) && c[1].store.size() == 1 && !c[1].core.table().applying);
    c[1].online = true; c.w.step(70000);
    CHECK(same_world(c[0], c[1]) && !std::memcmp(meta(c[1], 0x10)->origin, MAC_A, 6));
  }
  {   // after the interrupted write the user pairs the bike again here: that is a pairing
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    c[1].cut_write = 1; c[0].set_bond(mkbike(0, 0x10, 0xc1)); c.w.step(9000);
    c[1].online = false; c[1].reboot(); c.w.step(5000);
    c[1].set_bond(mkbike(0, 0x10, 0xd1)); c.w.step(30000);
    c[1].online = true; c.w.step(70000);
    CHECK(c[0].store[0].peer[20] == 0xd1 && c[1].store[0].peer[20] == 0xd1 && !std::memcmp(meta(c[0], 0x10)->origin, c[1].mac, 6) && same_world(c[0], c[1]));
  }

  // ===== The leftover of a cut-off write is never taken for a pairing =====
  {   // B is cut off while it writes bike X; after the boot a new bike Y arrives (and A is away): X's mixed record is not committed
    Cluster c({MAC_A, MAC_B, MAC_C}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    c[2].online = false; c[1].cut_write = 1; const LocalBike nb = mkbike(0, 0x10, 0xc1); c[0].set_bond(nb); c.w.step(9000);
    CHECK(!c[1].powered);
    c[0].online = false; c[1].reboot(); c[2].online = true; c.w.step(5000);
    c[2].set_bond(mkbike(1, 0x20, 0x22)); c.w.step(90000);
    CHECK(!std::memcmp(meta(c[1], 0x10)->origin, MAC_A, 6));
    c[0].online = true; c.w.step(130000);
    CHECK(!std::memcmp(c[0].in_store(addr_of(0x10))->our, nb.our, BLOB_LEN) && same_world(c[0], c[1]) && same_world(c[0], c[2]) && c[1].store.size() == 2);
  }
  {   // the same, with X and Y in one datagram and both bikes connected (the removal and the writes wait)
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    c[1].cut_write = 1; const LocalBike nb = mkbike(0, 0x10, 0xc1); c[0].set_bond(nb); c.w.step(9000);
    c[1].online = false; c[1].reboot(); c[1].connected = {Bridge::k(addr_of(0x10)), Bridge::k(addr_of(0x20))};
    c[0].set_bond(mkbike(1, 0x20, 0x22)); c.w.step(9000);
    c[1].online = true; c.w.step(130000);
    CHECK(c[1].core.table().applying && !std::memcmp(meta(c[1], 0x10)->origin, MAC_A, 6) && !std::memcmp(c[0].in_store(addr_of(0x10))->our, nb.our, BLOB_LEN));
    c[1].connected.clear(); c.w.step(70000);
    CHECK(same_world(c[0], c[1]) && c[1].store.size() == 2 && !c[1].core.table().applying && !c[1].saved.applying);
  }
  {   // the leftover's hash is saved at the first boot; a bond paired since is a pairing, not the leftover (also after another reboot)
    for (int again = 0; again < 2; again++) {
      Cluster c({MAC_A, MAC_B}); c.w.step(2000);
      c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
      c[1].cut_write = 1; c[0].set_bond(mkbike(0, 0x10, 0xc1)); c.w.step(9000);
      c[1].online = false; c[1].reboot(); c[1].connected = {Bridge::k(addr_of(0x10))}; c.w.step(3000);
      CHECK(c[1].saved.applying && c[1].saved.left_set && c[1].core.table().left_hash == c[1].saved.left_hash);   // saved right away
      const uint32_t left = c[1].saved.left_hash;
      const LocalBike mine = mkbike(0, 0x10, 0x77);
      c[1].set_bond(mine); c[1].connected.clear();   // the user pairs the bike again, and it disconnects
      if (again) { c[1].reboot(); c[1].connected.clear(); }
      for (int k = 0; k < 100 && c[1].core.table().applying; k++) c.w.step(100);
      CHECK(!c[1].core.table().applying && !c[1].saved.applying && !c[1].saved.left_set);   // cleared and saved in the same moment
      CHECK(record_hash(mine.peer, mine.our) != left);
      c[1].online = true; c.w.step(130000);
      CHECK(!c[1].core.table().applying && !c[1].core.table().left_set && !c[1].saved.applying && !c[1].saved.left_set);
      CHECK(!std::memcmp(meta(c[0], 0x10)->origin, MAC_B, 6) && c[0].in_store(addr_of(0x10))->peer[20] == 0x77 && same_world(c[0], c[1]));
    }
  }
  {   // another bike arrives while the leftover of X waits for X to disconnect: it waits too (the marker is never taken over)
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    c[1].cut_write = 1; const LocalBike nb = mkbike(0, 0x10, 0xc1); c[0].set_bond(nb); c.w.step(9000);
    c[1].online = false; c[1].reboot(); c[1].connected = {Bridge::k(addr_of(0x10))}; c[1].online = true;
    c[0].set_bond(mkbike(1, 0x20, 0x22)); c.w.step(60000);
    CHECK(c[1].core.table().applying && !std::memcmp(c[1].core.table().apply_addr, addr_of(0x10), ADDR_LEN) && c[1].in_store(addr_of(0x20)) == nullptr);
    c[1].connected.clear();
    for (int k = 0; k < 600 && c[1].core.table().applying; k++) c.w.step(100);
    CHECK(!c[1].core.table().applying && !c[1].saved.applying && !c[1].saved.left_set);   // the clear is saved when it is made
    c.w.step(70000);
    CHECK(same_world(c[0], c[1]) && c[1].store.size() == 2 && !c[1].core.table().applying);
  }
  for (int late = 0; late < 2; late++) {   // a write fails and leaves a mixed record, with two bikes in one datagram: the marker is settled before the next bike is written
    // (late: after 2^31 ms of uptime, where "timer 0" is not long ago any more)
    Cluster c({MAC_A, MAC_B}); if (late) c.w.now = 0xA0000000u; c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c[0].set_bond(mkbike(1, 0x20, 0xa2)); c.w.step(10000);
    c[1].fail_write = 1;
    c[0].set_bond(mkbike(0, 0x10, 0xc1)); c[0].set_bond(mkbike(1, 0x20, 0xc2)); c.w.step(60000);
    size_t sent_mixed = 0;
    for (auto &p : c.w.sent_log) {
      Header h; uint8_t out[MAX_DATAGRAM]; size_t on = 0; std::vector<Entry> es;
      if (p.src == 2 && open(KEY, p.data.data(), p.data.size(), h, out, sizeof out, on) == OpenResult::OK && parse_payload(out, on, es))
        for (auto &e : es) if (!e.meta.tomb && (uint8_t) (e.peer[20] ^ e.our[20]) != 0x5a) sent_mixed++;
    }
    CHECK(sent_mixed == 0 && !std::memcmp(meta(c[1], 0x10)->origin, MAC_A, 6) && !std::memcmp(meta(c[1], 0x20)->origin, MAC_A, 6));
    c[1].reboot(); c[1].fail_write = 0; c.w.step(2000000);   // (a reboot with a mixed record left: it is not a pairing)
    CHECK(same_world(c[0], c[1]) && !c[1].core.table().applying && !std::memcmp(meta(c[0], 0x10)->origin, MAC_A, 6) && c[1].store[0].peer[20] == 0xc1);
  }
  {   // a write that never works: a few tries, then longer and longer waits (not 1200 flushes an hour)
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    c[1].fail_write = 2; c[0].set_bond(mkbike(0, 0x10, 0xc1)); c.w.step(30000);
    const int f0 = c[1].flushes; c.w.step(3600000);
    CHECK(c[1].flushes - f0 < 80 && c[1].store[0].peer[20] == 0xa1);
    c[1].fail_write = 0; c.w.step(3600000);   // the wait ends within an hour, and the bond is written
    CHECK(c[1].store[0].peer[20] == 0xc1 && same_world(c[0], c[1]));
  }
  {   // ... and a newer version is not held back by the wait for an older one
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    c[1].fail_write = 2; c[0].set_bond(mkbike(0, 0x10, 0xc1)); c.w.step(1800000);
    c[0].set_bond(mkbike(0, 0x10, 0xd1)); c[1].fail_write = 0; c.w.step(70000);
    CHECK(c[1].store[0].peer[20] == 0xd1 && same_world(c[0], c[1]));
  }
  {   // replays from invented addresses, a thousand a second, while a real bridge restarts: it syncs, and the others get few answers
    Cluster c({MAC_A, MAC_B}); c.w.step(5000); c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(30000);
    std::vector<uint8_t> D; for (auto &p : c.w.sent_log) if (p.src == 1 && p.dst == 2) { D = p.data; break; }
    uint32_t spoof = 1000; c.w.inject = [&](int round) { if (round == 0) for (int i = 0; i < 10; i++) { c[0].core.on_datagram(c.w.now, spoof, "x", D.data(), D.size()); c[1].core.on_datagram(c.w.now, spoof++, "x", D.data(), D.size()); } };
    const size_t before = c.w.sent_log.size();
    c[1].reboot(false); c[1].store.clear(); c.w.step(60000);   // a bridge that comes back with nothing
    CHECK(same_world(c[0], c[1]) && c[1].store.size() == 1);   // within 60 s, with 100 invented addresses a second
    size_t to_spoof = 0; for (size_t i = before; i < c.w.sent_log.size(); i++) to_spoof += c.w.sent_log[i].dst >= 1000;
    CHECK(to_spoof <= 2 * 10 * 60 + 40);   // at most 10 a second at each of the two bridges (and the first second's burst)
  }
  {   // the marker cannot be saved: nothing is written
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    c[1].save_fails = true; c[0].set_bond(mkbike(0, 0x10, 0xc1)); c.w.step(60000);
    CHECK(c[1].store[0].peer[20] == 0xa1 && c[1].store[0].our[20] == mkbike(0, 0x10, 0xa1).our[20] && c[1].writes == 1);
    c[1].save_fails = false; c.w.step(130000);
    CHECK(c[1].store[0].peer[20] == 0xc1 && same_world(c[0], c[1]));
  }
  {   // waiting entries cost no flash writes: two bikes whose bonds are held back by a connection, and a full store
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    for (int i = 0; i < 2; i++) c[0].set_bond(mkbike(i, 0x10 + i * 16, 1 + i));
    c.w.step(10000);
    c[1].connected = {Bridge::k(addr_of(0x10)), Bridge::k(addr_of(0x20))};
    for (int i = 0; i < 2; i++) c[0].set_bond(mkbike(i, 0x10 + i * 16, 0x51 + i));
    c.w.step(10000);
    int f = c[1].flushes; c.w.step(600000);
    CHECK(c[1].flushes - f == 0 && !c[1].core.table().applying && !c[1].saved.applying);
    c[1].connected.clear(); c.w.step(70000);
    CHECK(same_world(c[0], c[1]));
    Cluster d({MAC_A, MAC_B}); d.w.step(2000); d[0].cap = 5;
    for (int i = 0; i < 4; i++) d[0].set_bond(mkbike(i % 2, 0x10 + i * 16, i + 1));
    d.w.step(30000); f = d[1].flushes; d.w.step(600000);
    CHECK(d[1].flushes - f == 0 && !d[1].saved.applying && d[1].store.size() == 3);
  }
  {   // somebody who does not know the key makes no allocation
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    uint8_t junk[200]; for (size_t i = 0; i < sizeof junk; i++) junk[i] = (uint8_t) (i * 7);
    std::memcpy(junk, "EBS1", 4); junk[4] = VERSION;
    for (int i = 0; i < 50; i++) { junk[10] = (uint8_t) i; c[0].core.on_datagram(c.w.now, 70 + i, "junk", junk, sizeof junk); }
    CHECK(c[0].core.peer_count() == 1);   // B only
  }

  {   // no memory for a new bridge: its datagrams are dropped, nothing breaks, and the sync works once there is memory
    Cluster c({MAC_A, MAC_B}); g_alloc_fail = true;
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(60000);
    CHECK(c[1].core.peer_count() == 0 && c[1].store.empty());
    g_alloc_fail = false; c.w.step(60000);
    CHECK(c[1].core.peer_count() == 1 && same_world(c[0], c[1]) && c[1].store.size() == 1);
  }
  // ===== One-way peer lists =====
  for (int drop = 0; drop < 6; drop++) {   // B lists nobody; one of the first datagrams is lost
    Cluster c({MAC_A, MAC_B}); c[1].peer_ips.clear(); int n = 0; c.w.lose = [&](const World::Pkt &) { return n++ == drop; };
    c.w.step(5000); c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(300000);
    CHECK(c[1].store.size() == 1 && same_world(c[0], c[1]));
  }
  {   // the receiver's address changes
    Cluster c({MAC_A, MAC_B}); c[1].peer_ips.clear(); c.w.step(5000);
    c[1].ip = 55; c[0].peer_ips = {55}; c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(300000);
    CHECK(c[1].store.size() == 1 && same_world(c[0], c[1]));
    c[1].ip = 56; c[0].peer_ips = {56}; c[0].set_bond(mkbike(0, 0x10, 0xb1)); c.w.step(300000);
    CHECK(c[1].store[0].peer[20] == 0xb1 && same_world(c[0], c[1]));
  }
  {   // a replay of the real session from another address uses nothing of the budget the real bridge needs
    Cluster c({MAC_A, MAC_B}); c[1].peer_ips.clear(); c.w.step(5000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(30000);
    std::vector<uint8_t> D; for (auto &p : c.w.sent_log) if (p.src == 1 && p.dst == 2) { D = p.data; break; }   // A's first datagram, echo 0
    c.w.inject = [&](int round) { if (round == 0) c[1].core.on_datagram(c.w.now, 66, "replay", D.data(), D.size()); };
    c[1].ip = 55; c[0].peer_ips = {55}; c[0].set_bond(mkbike(0, 0x10, 0xb1)); c.w.step(100000);
    CHECK(c[1].store[0].peer[20] == 0xb1);
  }

  {   // both bridges change their address at the same time (found by the simulation: their datagrams without a challenge
      // used up the limit of the answers that carry one, and the handshake never finished)
    for (int one_way = 0; one_way < 2; one_way++) {
      Cluster c({MAC_A, MAC_B}); if (one_way) c[1].peer_ips.clear(); c.w.step(5000);
      c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(30000);
      c[0].ip = 71; c[1].ip = 72; c[0].peer_ips = {72}; if (!one_way) c[1].peer_ips = {71}; else c[1].peer_ips.clear();
      c[1].set_bond(mkbike(1, 0x20, 0xb2)); c[0].set_bond(mkbike(0, 0x10, 0xc1)); c.w.step(300000);
      CHECK(same_world(c[0], c[1]) && c[1].store.size() == 2 && c[1].in_store(addr_of(0x10))->peer[20] == 0xc1);
    }
  }

  {   // one replay of the real session from another address: B answers it once, and keeps sending to A only
    Cluster c({MAC_A, MAC_B}); c[1].peer_ips.clear(); c.w.step(5000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(30000);
    std::vector<uint8_t> D; for (auto &p : c.w.sent_log) if (p.src == 1 && p.dst == 2) { D = p.data; break; }
    const size_t before = c.w.sent_log.size();
    c[1].core.on_datagram(c.w.now, 66, "replay", D.data(), D.size());
    c[1].set_bond(mkbike(1, 0x20, 0xb2)); c.w.step(1000000);   // B has no list: A's next periodic datagram is what B answers
    size_t to_66 = 0; for (size_t i = before; i < c.w.sent_log.size(); i++) to_66 += c.w.sent_log[i].dst == 66;
    CHECK(to_66 == 1 && c[0].in_store(addr_of(0x20)) != nullptr && same_world(c[0], c[1]));
  }
  {   // a storm of datagrams of the real session with a wrong echo from one address: a few answers per second at most
    Cluster c({MAC_A, MAC_B}); c.w.step(5000); c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(30000);
    std::vector<uint8_t> D; for (auto &p : c.w.sent_log) if (p.src == 1 && p.dst == 2) { D = p.data; break; }
    const size_t before = c.w.sent_log.size();
    for (int i = 0; i < 1000; i++) { c[1].core.on_datagram(c.w.now, 67, "replay", D.data(), D.size()); if (i % 100 == 99) c.w.step(1000); }
    size_t to_67 = 0; for (size_t i = before; i < c.w.sent_log.size(); i++) to_67 += c.w.sent_log[i].dst == 67;
    CHECK(to_67 >= 1 && to_67 <= 40);   // 10 s: at most 4 a second
  }

  // ===== A seed under a tombstone =====
  {   // the bike is connected at boot: the seed record stays out of the way, is not a pairing, and goes when the bike is gone
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    LocalBike s = mkbike(0, 0x10, 1); c[0].set_bond(s); c.w.step(10000); c[0].delete_bond(addr_of(0x10)); c.w.step(10000);
    const uint32_t g = meta(c[1], 0x10)->gen;
    c[1].store = {s}; c[1].seeds = {s}; c[1].online = false; c[1].reboot(); c[1].connected = {Bridge::k(addr_of(0x10))}; c.w.step(5000);
    CHECK(meta(c[1], 0x10)->tomb == 1 && meta(c[1], 0x10)->gen == g && c[1].store.size() == 1);
    c[1].connected.clear(); c.w.step(5000);
    CHECK(c[1].store.empty());
    c[1].online = true; c.w.step(70000);
    CHECK(c[1].store.empty() && c[0].store.empty() && meta(c[0], 0x10)->tomb == 1 && same_world(c[0], c[1]));
  }

  // ===== `bonds:` is a starting point: also when the import does not run =====
  for (int del = 0; del < 2; del++) {   // `sync:` removed, the bond cleared, the static import brings the old keys back, `sync:` added again
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    LocalBike seed = mkbike(0, 0x10, 0x01); c[0].set_bond(seed); c.w.step(10000);
    if (del) c[0].delete_bond(addr_of(0x10)); else c[0].set_bond(mkbike(0, 0x10, 0xc1));
    c.w.step(10000);
    const uint32_t g = meta(c[1], 0x10)->gen;
    c[1].store.clear(); c[1].store.push_back(seed); c[1].seeds = {seed}; c[1].online = false; c[1].reboot(); c.w.step(60000);
    // alone: the seed is not taken for a pairing (it is generation 0, anything the group has beats it) nor a tombstone undone
    CHECK(del ? (meta(c[1], 0x10)->gen == g && meta(c[1], 0x10)->tomb && c[1].store.empty())
              : (meta(c[1], 0x10)->gen == 0 && !std::memcmp(meta(c[1], 0x10)->origin, ZERO, 6) && c[1].store[0].peer[20] == 0x01));
    c[1].online = true; c.w.step(70000);
    CHECK(c[0].store.size() == (del ? 0u : 1u) && (del || c[0].store[0].peer[20] == 0xc1));
    CHECK(c[1].store.size() == c[0].store.size() && (del || c[1].store[0].peer[20] == 0xc1));
    CHECK(meta(c[0], 0x10)->gen == g && meta(c[1], 0x10)->gen == g && meta(c[0], 0x10)->tomb == del && meta(c[1], 0x10)->tomb == del && same_world(c[0], c[1]));
  }
  {   // no table at all, the seed in the store, the group has moved on: the seed does not win
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    LocalBike seed = mkbike(0, 0x10, 0x01); c[0].set_bond(mkbike(0, 0x10, 0xc1)); c.w.step(10000);
    c[1].store = {seed}; c[1].seeds = {seed}; c[1].reboot(false, true); c.w.step(70000);
    CHECK(c[0].store[0].peer[20] == 0xc1 && c[1].store[0].peer[20] == 0xc1 && same_world(c[0], c[1]));
  }

  // ===== Slots when the user deletes a bike in a slot =====
  for (int wipe_first = 1; wipe_first >= 0; wipe_first--) {   // (0 is the old order, kept to see what it did)
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 1)); c[1].set_bond(mkbike(0, 0x20, 2)); c.w.step(20000);   // 0x20 is newer: slot 0; 0x10 moved to slot 1
    c[0].set_bond(mkbike(0, 0x30, 3)); c.w.step(20000);                                          // three bikes, two slots: 0x10 has none
    CHECK(c[0].in_store(addr_of(0x10))->slot == NO_SLOT);
    c[0].delete_slot(addr_of(0x20), wipe_first); c.w.step(20000);
    LocalBike *x = c[0].in_store(addr_of(0x10));
    CHECK((x->slot != NO_SLOT) == (wipe_first == 1));                                            // the other bike took the freed slot, and keeps it
  }

  // ===== A recorded datagram replayed over and over does not hold up the sync =====
  for (int per : {100, 200, 300}) for (int mode = 0; mode < 3; mode++) {   // mode: same address, another address, another address and at every step of the handshake
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    std::vector<std::vector<uint8_t>> rec;                                                       // what A sent B in each of its sessions
    auto grab = [&]() { for (auto &p : c.w.sent_log) if (p.src == 1 && p.dst == 2) rec.push_back(p.data); };
    grab(); c[0].reboot(); c.w.step(8000); grab(); c[0].reboot(); c.w.step(8000);
    size_t n = 0; uint32_t last = 0;
    c.w.inject = [&](int round) {
      if (mode < 2 ? (round != 0 || c.w.now - last < (uint32_t) per) : false) return;
      last = c.w.now; auto &d = rec[n++ % rec.size()];
      if (mode == 2 && round > 7) return;
      c[1].core.on_datagram(c.w.now, mode ? 66 : 1, "replay", d.data(), d.size());
    };
    c[0].set_bond(mkbike(0, 0x10, 0xb1)); c[1].set_bond(mkbike(1, 0x20, 0xb2));
    uint32_t t0 = c.w.now; bool a_got = false, b_got = false;
    for (int i = 0; i < 300 && !(a_got && b_got); i++) {                                         // the change must arrive within seconds, in both directions
      c.w.step(100); a_got = c[1].store.size() >= 1 && c[1].in_store(addr_of(0x10)) && c[1].in_store(addr_of(0x10))->peer[20] == 0xb1;
      b_got = c[0].in_store(addr_of(0x20)) != nullptr;
    }
    CHECK(a_got && b_got && c.w.now - t0 <= 20000);
    c.w.inject = nullptr; c.w.step(70000);
    CHECK(same_world(c[0], c[1]) && tombs(c[1]) == 0);
  }
  {   // a replay from another address does not move where B sends its datagrams to A
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    std::vector<uint8_t> D; for (auto &p : c.w.sent_log) if (p.src == 1 && p.dst == 2) D = p.data;
    c[0].reboot(); c.w.step(8000);
    c[1].core.on_datagram(c.w.now, 66, "replay", D.data(), D.size());
    size_t k = c.w.sent_log.size(); c[1].set_bond(mkbike(1, 0x20, 0xb2)); c.w.step(10000);
    int n = 0, bad = 0;
    for (size_t i = k; i < c.w.sent_log.size(); i++) {
      auto &p = c.w.sent_log[i]; if (p.src != 2 || p.dst != 1) continue;
      Header h; uint8_t out[MAX_DATAGRAM]; size_t on = 0; n++;
      if (open(KEY, p.data.data(), p.data.size(), h, out, sizeof out, on) != OpenResult::OK || h.token == 0 || h.echo == 0) bad++;
    }
    CHECK(n >= 1 && bad == 0 && c[0].in_store(addr_of(0x20)) != nullptr);
  }
  {   // answers to a session that has not proved itself do not use up the answers owed to a peer that has
    Cluster c({MAC_B}); c.w.step(2000);
    Forger f(c.w, c[0], MAC_C, 50); f.handshake(1);
    Forger stale(c.w, c[0], MAC_C, 51); stale.session = 0x9999; stale.send({}, 1);              // another session of the same bridge, from another address
    int s0 = c[0].sends; f.token = 0x78; f.send({}, 1);                                           // its challenge changed: it is owed an answer, at once
    CHECK(c[0].sends == s0 + 1);
  }
  {   // the sender reboots, the receiver does not: an old datagram of the sender's earlier session, replayed twice, changes nothing
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    std::vector<uint8_t> D1; for (auto &p : c.w.sent_log) if (p.src == 1 && p.dst == 2 && p.data.size() == HEADER_LEN + 1 + 161 + TAG_LEN) D1 = p.data;
    CHECK(!D1.empty());
    c[0].delete_bond(addr_of(0x10)); c.w.step(8000);
    for (int i = 0; i < 9; i++) { c[0].set_bond(mkbike(0, 0x60 + i, i)); c.w.step(8000); c[0].delete_bond(addr_of(0x60 + i)); c.w.step(8000); }
    CHECK(c[1].core.table().find(addr_of(0x10)) == nullptr);                                     // the tombstone is gone: only the handshake keeps the bond out
    c[0].reboot(); c.w.step(10000);                                                              // a new session of A, proved at B
    for (int i = 0; i < 2; i++) { c[1].core.on_datagram(c.w.now, 1, "replay", D1.data(), D1.size()); c.w.step(1000); }
    c.w.step(5000);
    CHECK(c[1].store.empty() && c[0].store.empty() && meta(c[1], 0x10) == nullptr);
    int w0 = c[1].writes; for (int i = 0; i < 2; i++) { c[1].core.on_datagram(c.w.now, 1, "replay", D1.data(), D1.size()); c.w.step(1000); }
    CHECK(c[1].writes == w0 && c[1].store.empty());
  }

  // ===== The bond store is full =====
  {   // the real store holds 3 by default: a bond that does not fit is said so once a minute, not at every resend
    Cluster c({MAC_A, MAC_B}); c.w.step(2000); c[0].cap = 5;
    for (Bridge *x : {&c[0], &c[1]}) x->core.set_interval_ms(10000);                              // resends every 10 s: the limit is what keeps it to one line a minute
    for (int i = 0; i < 4; i++) c[0].set_bond(mkbike(i % 2, 0x10 + i * 16, i + 1));
    c.w.step(300000);
    CHECK(c[1].store.size() == 3 && c[1].count_logs("cannot be used") == 0);
    size_t n = c[1].count_logs("than the bond store holds"); CHECK(n >= 1 && n <= 6);
  }

  // ===== A bond that is missing here is not something the sender lacks =====
  {   // F can never take the bike (no room); A lost its bond: A does not answer F's every datagram for a bond it cannot send
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
    Bridge F(c.w, 9, MAC_C); F.peer_ips = {1, 2}; F.cap = 0; F.saved.joined = true; F.saved_valid = true; F.boot(true);
    c[0].peer_ips.push_back(9); c[1].peer_ips.push_back(9);
    c.w.step(60000);
    c[0].cap = 0; c[0].drop_bond(addr_of(0x10)); c.w.step(5000);
    int s0 = c[0].sends; c.w.step(300000);
    CHECK(meta(c[0], 0x10) && !meta(c[0], 0x10)->tomb && c[0].sends - s0 <= 12);                // the periodic rounds only
  }

  // ===== A deletion that waits for the join is not undone by a bridge that is joining too =====
  {
    Cluster c({MAC_A, MAC_B}); c.w.step(2000);
    LocalBike seed = mkbike(0, 0x10, 0x01);
    Bridge F(c.w, 8, MAC_A), G(c.w, 9, MAC_C);
    F.mac[5] = 0x08; G.mac[5] = 0x09; F.configure(); G.configure();
    F.peer_ips = {9}; G.peer_ips = {8};
    for (Bridge *x : {&F, &G}) { x->store = {seed}; x->seed_from_store(); x->boot(false); }
    c.w.step(3000);
    F.delete_bond(addr_of(0x10)); c.w.step(20000);                                               // both are joining: G's datagrams do not release F
    CHECK(!F.core.table().joined && meta(F, 0x10)->tomb == 0 && F.store.empty() && F.writes == 0);
  }

  // ===== Cross-check with Python's cryptography (optional) =====
  if (argc >= 3) {
    std::ifstream f(argv[1], std::ios::binary);
    std::vector<uint8_t> pyp((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    CHECK(!pyp.empty());
    OpenResult r = open(KEY, pyp.data(), pyp.size(), h, out, sizeof out, on);
    CHECK(r == OpenResult::OK);
    CHECK(h.clock == 0x01020304 && h.kind == KIND_DUAL && !std::memcmp(h.mac, MAC_B, 6));
    CHECK(h.session == 0x1122334455667788ull && h.counter == 0xa1b2c3d4 && h.token == 0x0102030405060708ull && h.echo == 0xf1f2f3f4f5f6f7f8ull);
    std::vector<Entry> got; CHECK(parse_payload(out, on, got) && got.size() == 3);
    if (got.size() == 3) {
      CHECK(got[0].meta.gen == 3 && !std::memcmp(got[0].meta.origin, MAC_A, 6) && got[0].meta.slot == 0 && got[0].peer[20] == 0xa1);
      CHECK(got[2].meta.tomb == 1 && got[2].meta.gen == 4);
    }
    uint8_t pl2[MAX_PAYLOAD]; size_t pn2 = serialize_payload(es, pl2, sizeof pl2);
    uint8_t outp[MAX_DATAGRAM]; size_t ol = seal(KEY, H(KIND_DUAL, 0, MAC_B, 0x01020304, 0x1122334455667788ull, 0xa1b2c3d4, 0x0102030405060708ull, 0xf1f2f3f4f5f6f7f8ull), nonce, pl2, pn2, outp, sizeof outp);
    std::ofstream o(argv[2], std::ios::binary); o.write((const char *) outp, ol);
  }
  // ===== Long gaps: a limit or a backoff last used more than 2^31 ms (24.9 days) ago must not refuse anything =====
  {
    auto days_pass = [](Cluster &c, int days) { for (int h = 0; h < days * 24; h++) { c.w.jump(3600000 - 2000); c.w.step(2000); } };
    auto arrives = [](Cluster &c, int i, uint8_t key, int max_ms) {
      for (int t = 0; t <= max_ms; t += 100) { LocalBike *o = c[i].in_store(addr_of(0x10)); if (o && o->peer[20] == key) return true; c.w.step(100); }
      return false; };
    for (int days : {1, 26, 40}) {
      for (bool one_way : {false, true}) {   // a bridge restarts long after its last restart: the other one still answers its handshake
        Cluster c({MAC_A, MAC_B}); if (one_way) c[1].peer_ips.clear();
        c.w.step(5000); c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(20000); c[0].reboot(); c.w.step(20000);
        days_pass(c, days);
        c[0].reboot(); c.w.step(3000); c[0].set_bond(mkbike(0, 0x10, 0xc1));
        CHECK(arrives(c, 1, 0xc1, 70000));
      }
      {   // B lists nobody and has answered nothing for long: its change still reaches A
        Cluster c({MAC_A, MAC_B}); c[1].peer_ips.clear();
        c.w.step(5000); c[1].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(130000); CHECK(c[0].store.size() == 1);
        days_pass(c, days);
        c[1].set_bond(mkbike(0, 0x10, 0xc1)); CHECK(arrives(c, 0, 0xc1, 130000));
      }
      {   // B gave up writing, then the sender was away for long
        Cluster c({MAC_A, MAC_B}); c.w.step(2000); c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(10000);
        c[1].fail_write = 2; c[0].set_bond(mkbike(0, 0x10, 0xc1)); c.w.step(40000); c[0].online = false; c[1].fail_write = 0;
        days_pass(c, days);
        c[0].online = true; CHECK(arrives(c, 1, 0xc1, 130000));
      }
    }
    for (int days : {1, 26, 40}) {   // a new bridge pairs a bike without any network, which comes much later
      Cluster c({MAC_A, MAC_B}); c[1].saved_valid = false; c[1].reboot(true, true); c[1].online = false;
      c.w.step(3000); c[1].set_bond(mkbike(0, 0x10, 0xb1)); days_pass(c, days);
      c[1].online = true; CHECK(arrives(c, 0, 0xb1, 600000));
    }
    {   // the cap on answers to invented addresses, seen long after its last use
      Cluster c({MAC_A, MAC_B}); c.w.step(5000); c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(20000);
      std::vector<uint8_t> D; for (auto &p : c.w.sent_log) if (p.src == 1 && p.dst == 2) { D = p.data; break; }
      auto flood = [&](uint32_t from) { int s0 = c[1].sends; for (uint32_t i = 0; i < 20; i++) c[1].core.on_datagram(c.w.now, from + i, "x", D.data(), D.size()); return c[1].sends - s0; };
      const size_t a0 = c[1].count_logs("answered a datagram");
      CHECK(flood(1000) == 10); days_pass(c, 26); CHECK(flood(2000) == 10);
      // the log line about an answer has an overall limit, the answers do not depend on it
      c.w.step(61000); const size_t a1 = c[1].count_logs("answered a datagram"); int sent = 0;
      for (uint32_t t = 0; t < 20; t++) { sent += flood(3000 + 100 * t); c.w.step(1000); }
      CHECK(a1 > a0 && sent == 200 && c[1].count_logs("answered a datagram") - a1 <= 4);
    }
    {   // invented addresses do not push a known one out of its own limit (one answer per 250 ms)
      Cluster c({MAC_A, MAC_B}); c.w.step(5000); c[0].set_bond(mkbike(0, 0x10, 0xa1)); c.w.step(20000);
      std::vector<uint8_t> D; for (auto &p : c.w.sent_log) if (p.src == 1 && p.dst == 2) { D = p.data; break; }
      const size_t l0 = c.w.sent_log.size(); uint32_t inv = 100000;
      for (int t = 0; t < 1000; t++) {
        for (int k = 0; k < 2; k++) { c[1].core.on_datagram(c.w.now, 1, "x", D.data(), D.size()); for (int j = 0; j < 4; j++) c[1].core.on_datagram(c.w.now, inv++, "x", D.data(), D.size()); }
        c.w.step(10);
      }
      size_t to_a = 0; for (size_t i = l0; i < c.w.sent_log.size(); i++) to_a += c.w.sent_log[i].src == 2 && c.w.sent_log[i].dst == 1;
      CHECK(to_a < 700);   // 10 s; it was 2000, one per spoofed datagram
    }
  }
  // ===== Randomized simulation =====
  {
    uint64_t first = 1, last = 1000;   // the fixed list; BOND_SYNC_SIM_SEEDS=a-b (or a single number) runs others
    if (const char *e = std::getenv("BOND_SYNC_SIM_SEEDS")) { unsigned long long a = 0, b = 0; const int k = std::sscanf(e, "%llu-%llu", &a, &b); first = a; last = k == 2 ? b : a; }
    int bad = 0, flush_max = 0;
    for (uint64_t sd = first; sd <= last; sd++) {
      std::string e = run_sim(sd, std::getenv("BOND_SYNC_SIM_VERBOSE") != nullptr, &flush_max);
      checks++; if (!e.empty()) { fails++; if (bad++ < 20) std::printf("FAIL simulation seed %llu: %s\n", (unsigned long long) sd, e.c_str()); }
    }
    std::printf("simulation: seeds %llu-%llu, %d failed, most flushes of a bridge while idle: %d\n", (unsigned long long) first, (unsigned long long) last, bad, flush_max);
  }
  std::printf("%d checks, %d failed\n", checks, fails);
  return fails ? 1 : 0;
}
