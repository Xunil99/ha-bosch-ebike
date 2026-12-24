#pragma once

// Bond sync wire format and merge rules (see esphome/SHARED_IDENTITY.md,
// "Automatic sync between bridges").
//
// This file is deliberately free of ESPHome and NimBLE headers: it only needs
// the PSA crypto API that ESP-IDF's mbedTLS provides, so tests/ can compile it
// on a host and check the packet format and the accept/ignore rules without a
// device. It is duplicated in the sibling component (the two cannot share
// source files); keep both copies identical apart from the namespace.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <algorithm>
#include <array>
#include <vector>

#include "psa/crypto.h"

namespace esphome {
namespace bosch_ebike_ldi_dual {
namespace bond_sync {

// A bond record in the field-by-field little-endian layout of the export blob
// ("v1", see SEC_BLOB_LEN in the component): 71 bytes, address type + address
// first. Opaque here. Slot + peer record + own record make one bond.
static constexpr size_t BLOB_LEN = 71;
static constexpr size_t BOND_WIRE_LEN = 1 + 2 * BLOB_LEN;
static constexpr size_t ADDR_LEN = 7;  // address type + 6 address bytes
static constexpr uint8_t NO_SLOT = 0xff;

// Datagram: header | ciphertext | tag. The whole header is the GCM AAD, so the
// sender MAC, the generation and the replay fields cannot be altered without
// failing the tag.
//   magic "EBS1" 4 | version 1 | kind 1 | flags 1 | sender MAC 6 | clock u32 LE 4 |
//   session u64 LE 8 | counter u32 LE 4 | token u64 LE 8 | echo u64 LE 8 | nonce 12
// `kind` says which component the sender is (single or dual bridge). The two
// differ in what a slot means, so they must not merge each other's bonds.
// `flags` bit 0 (FLAG_FRESH): the sender has not finished joining (it has no
// saved state and has not heard a settled peer yet); its datagram does not
// count as "a peer has spoken" for another bridge that is joining.
// session/counter/token/echo stop replays (see Core::on_datagram): a recorded
// datagram is authentic for ever, so a receiver only uses one that proves it
// is current. `session` is random per boot of the sender, `counter` grows by
// one per datagram within a session, `token` is the sender's challenge to this
// receiver (0 = none yet) and `echo` the receiver's challenge as the sender
// last saw it (0 = none yet).
static constexpr uint8_t MAGIC[4] = {'E', 'B', 'S', '1'};
// 3: replay protection fields (57 byte header). Older builds are dropped as
// BAD_VERSION instead of failing authentication.
static constexpr uint8_t VERSION = 3;
static constexpr uint8_t KIND_SINGLE = 1;
static constexpr uint8_t KIND_DUAL = 2;
static constexpr size_t NONCE_LEN = 12;
static constexpr uint8_t FLAG_FRESH = 1;
static constexpr size_t HEADER_LEN = 4 + 1 + 1 + 1 + 6 + 4 + 8 + 4 + 8 + 8 + NONCE_LEN;
static constexpr size_t OFF_KIND = 5;
static constexpr size_t OFF_FLAGS = 6;
static constexpr size_t OFF_MAC = 7;
static constexpr size_t OFF_CLOCK = 13;
static constexpr size_t OFF_SESSION = 17;
static constexpr size_t OFF_COUNTER = 25;
static constexpr size_t OFF_TOKEN = 29;
static constexpr size_t OFF_ECHO = 37;
static constexpr size_t OFF_NONCE = 45;
static constexpr size_t TAG_LEN = 16;
static constexpr size_t KEY_LEN = 32;
// Stays well below the smallest usable Ethernet/Wi-Fi MTU, so a datagram is
// never fragmented.
static constexpr size_t MAX_DATAGRAM = 1200;

// Payload = count byte + entries. One entry per bike (keyed by its identity
// address): a record entry carries the bike's bond, a tombstone entry says
// "this bike was deleted". Each starts with the same metadata:
//   gen u32 LE 4 | origin MAC 6 | flags 1 (bit0 = tombstone) | address 7
// and a record entry continues with   slot 1 | peer record 71 | own record 71.
static constexpr size_t ENTRY_META_LEN = 4 + 6 + 1 + ADDR_LEN;  // 18
static constexpr size_t RECORD_ENTRY_LEN = ENTRY_META_LEN + BOND_WIRE_LEN;
// A bridge holds a handful of bonds (CONFIG_BT_NIMBLE_MAX_BONDS, default 3).
static constexpr size_t MAX_RECORDS = 4;
// Tombstones are kept so that a deletion beats an older record on a bridge that
// was offline. They are capped; the oldest (lowest generation) go first, so a
// bridge that stays off long enough for more than this many deletions to
// happen could bring a deleted bike back (a recorded datagram cannot: it is
// not used without the handshake, see Header).
static constexpr size_t MAX_TOMBSTONES = 8;
static constexpr size_t MAX_ENTRIES = MAX_RECORDS + MAX_TOMBSTONES;
static constexpr size_t MAX_PAYLOAD = 1 + MAX_RECORDS * RECORD_ENTRY_LEN + MAX_TOMBSTONES * ENTRY_META_LEN;
static_assert(HEADER_LEN + MAX_PAYLOAD + TAG_LEN <= MAX_DATAGRAM, "all entries must fit one datagram");

// ---- Entries ------------------------------------------------------------------

// Version of one bike's entry. The greater version wins; see compare_version().
struct Meta {
  uint8_t addr[ADDR_LEN];
  uint8_t origin[6];  // Wi-Fi MAC of the bridge where the change happened; zeros = seed
  uint8_t tomb;       // 1 = the bike was deleted
  uint8_t slot;       // slot the bike claims (dual component), NO_SLOT if none
  uint32_t gen;       // clock value of the change (see Table::next_gen)
  uint32_t hash;      // of the records as stored here, to see local changes; not sent
  uint32_t vhash;     // of the records this version stands for; last tie-break, not sent
};

struct Entry {
  Meta meta;
  uint8_t peer[BLOB_LEN];  // unused for a tombstone
  uint8_t our[BLOB_LEN];
};

inline uint32_t fnv1(const uint8_t *data, size_t len, uint32_t h = 2166136261u) {
  for (size_t i = 0; i < len; i++) {
    h *= 16777619u;
    h ^= data[i];
  }
  return h;
}

// FNV-1 (32 bit) over both records. Not a security feature (the AEAD tag is);
// it only tells "this bike's records changed" from "did not" cheaply. The slot
// is left out on purpose: slots are resolved locally and must never count as a
// change.
inline uint32_t record_hash(const uint8_t *peer, const uint8_t *our) {
  return fnv1(our, BLOB_LEN, fnv1(peer, BLOB_LEN));
}

// Order of two versions: generation first, then the origin MAC. Two bridges
// that change the same bike at the same time get different origins, so the
// order is total and every bridge picks the same winner. Only where (gen,
// origin) are equal can two bridges hold different records under one version:
// the static `bonds:` seed (gen 0, zero origin) flashed with different keys, or
// the baseline of two bridges that were upgraded with different bonds. Those
// are ordered by deleted-before-live and then by `vhash`, so they converge too.
// `vhash` is the hash of the records the version was made with, kept apart from
// `hash` (what the store holds now) so that a store that normalizes a record
// slightly cannot make a bridge keep re-applying the same version.
inline int compare_version(const Meta &a, const Meta &b) {
  if (a.gen != b.gen) return a.gen < b.gen ? -1 : 1;
  int c = std::memcmp(a.origin, b.origin, 6);
  if (c != 0) return c < 0 ? -1 : 1;
  if (a.tomb != b.tomb) return a.tomb < b.tomb ? -1 : 1;
  if (a.tomb) return 0;
  if (a.vhash != b.vhash) return a.vhash < b.vhash ? -1 : 1;
  return 0;
}

// A received entry replaces ours if it is a greater version. No local entry:
// the remote one wins (for a tombstone that only stores it).
inline bool remote_wins(const Meta *local, const Meta &remote) {
  return local == nullptr || compare_version(*local, remote) < 0;
}

inline void sort_entries(std::vector<Entry> &v) {
  std::sort(v.begin(), v.end(), [](const Entry &a, const Entry &b) {
    return std::memcmp(a.meta.addr, b.meta.addr, ADDR_LEN) < 0;
  });
}

// count byte + the entries. Returns the length, or 0 if it does not fit or `cap`
// is too small.
inline size_t serialize_payload(std::vector<Entry> entries, uint8_t *out, size_t cap) {
  size_t records = 0, tombs = 0;
  for (const Entry &e : entries) (e.meta.tomb ? tombs : records)++;
  if (records > MAX_RECORDS || tombs > MAX_TOMBSTONES) return 0;
  size_t need = 1 + records * RECORD_ENTRY_LEN + tombs * ENTRY_META_LEN;
  if (cap < need) return 0;
  sort_entries(entries);
  size_t o = 0;
  out[o++] = (uint8_t) entries.size();
  for (const Entry &e : entries) {
    for (int i = 0; i < 4; i++) out[o++] = (uint8_t) (e.meta.gen >> (8 * i));
    std::memcpy(out + o, e.meta.origin, 6);
    o += 6;
    out[o++] = e.meta.tomb ? 1 : 0;
    std::memcpy(out + o, e.meta.addr, ADDR_LEN);
    o += ADDR_LEN;
    if (e.meta.tomb) continue;
    out[o++] = e.meta.slot;
    std::memcpy(out + o, e.peer, BLOB_LEN);
    o += BLOB_LEN;
    std::memcpy(out + o, e.our, BLOB_LEN);
    o += BLOB_LEN;
  }
  return o;
}

// Exact-length parse; any deviation rejects the whole payload. The records
// themselves are validated by the component (it knows what NimBLE accepts).
// A record's address must match both records, and an address must not repeat.
inline bool parse_payload(const uint8_t *in, size_t len, std::vector<Entry> &out) {
  out.clear();
  if (len < 1 || in[0] > MAX_ENTRIES) return false;
  size_t o = 1, records = 0, tombs = 0;
  for (uint8_t i = 0; i < in[0]; i++) {
    if (len - o < ENTRY_META_LEN) return false;
    Entry e;
    std::memset(&e, 0, sizeof e);
    e.meta.gen = (uint32_t) in[o] | (uint32_t) in[o + 1] << 8 | (uint32_t) in[o + 2] << 16 | (uint32_t) in[o + 3] << 24;
    o += 4;
    std::memcpy(e.meta.origin, in + o, 6);
    o += 6;
    uint8_t flags = in[o++];
    if (flags > 1) return false;
    e.meta.tomb = flags;
    std::memcpy(e.meta.addr, in + o, ADDR_LEN);
    o += ADDR_LEN;
    e.meta.slot = NO_SLOT;
    if (e.meta.tomb) {
      tombs++;
    } else {
      if (len - o < BOND_WIRE_LEN) return false;
      e.meta.slot = in[o++];
      std::memcpy(e.peer, in + o, BLOB_LEN);
      o += BLOB_LEN;
      std::memcpy(e.our, in + o, BLOB_LEN);
      o += BLOB_LEN;
      if (std::memcmp(e.peer, e.meta.addr, ADDR_LEN) != 0 || std::memcmp(e.our, e.meta.addr, ADDR_LEN) != 0)
        return false;
      e.meta.hash = e.meta.vhash = record_hash(e.peer, e.our);
      records++;
    }
    for (const Entry &p : out) {
      if (std::memcmp(p.meta.addr, e.meta.addr, ADDR_LEN) == 0) return false;
    }
    out.push_back(e);
  }
  return o == len && records <= MAX_RECORDS && tombs <= MAX_TOMBSTONES;
}


// ---- The table of versions and the merge -------------------------------------

// One Meta per known bike (records and tombstones), plus the Lamport clock.
// Pure data and rules, so the host test can run the merge of several bridges
// against each other. The component supplies what the NimBLE store holds
// (LocalBike) and carries out the writes and deletes.
struct Table {
  uint32_t clock{0};
  // This bridge has taken part in the group: it heard a settled peer, or its
  // own change was recorded. Saved, so that a reboot does not make a bridge
  // that never got on the network look settled, or a settled one look new.
  bool joined{false};
  // A received bond is being written to the store (see Core::process_pending_):
  // saved BEFORE the first write, cleared when the write is done. A power cut in
  // between leaves it set, and the store may then hold a mixed record (the own
  // record of the new bond next to the peer record of the old one) or the
  // received one before it was recorded. Neither is a pairing made here:
  // Core::settle_applying_() removes that record again.
  bool applying{false};
  uint8_t apply_addr[ADDR_LEN]{};
  // The leftover itself, once it is known: the hash of the record that the cut
  // left in the store, saved at the first boot. It tells that leftover from a
  // bond paired since (a different hash), which is a pairing like any other and
  // must not be removed. Cleared with the marker.
  bool left_set{false};
  uint32_t left_hash{0};
  // The version that write stands for, saved with the marker: if the cut came
  // after both records were written, the store holds exactly that bond and the
  // update is finished at boot instead of undone (the sender may be off).
  Meta apply_meta{};
  std::vector<Meta> e;

  Meta *find(const uint8_t *addr) {
    for (Meta &m : e)
      if (std::memcmp(m.addr, addr, ADDR_LEN) == 0) return &m;
    return nullptr;
  }
  const Meta *find(const uint8_t *addr) const { return const_cast<Table *>(this)->find(addr); }
  void remove(const uint8_t *addr) {
    for (size_t i = 0; i < e.size(); i++)
      if (std::memcmp(e[i].addr, addr, ADDR_LEN) == 0) {
        e.erase(e.begin() + i);
        return;
      }
  }
  // Lamport rule: every datagram moves our clock up to the highest generation
  // it carries, so the next local change is greater than anything we have seen.
  // Returns true if the clock moved.
  bool observe_gen(uint32_t gen) {
    if (gen <= clock) return false;
    clock = gen;
    return true;
  }
  // Generation of a local change. With a valid wall clock (`unix_now` != 0) it
  // is max(clock + 1, unix_now): still above everything seen, but a change
  // made later by the clock also beats one made earlier on a bridge whose
  // counter is far behind, such as a freshly flashed or erased one. Without a
  // time source it is the plain Lamport value (a causal order only).
  uint32_t next_gen(uint32_t unix_now = 0) {
    uint64_t g = std::max<uint64_t>((uint64_t) clock + 1, unix_now);
    clock = g > UINT32_MAX ? UINT32_MAX : (uint32_t) g;
    return clock;
  }
  // Would trim_tombstones() drop this tombstone straight away (the table is
  // full of newer ones)? Then storing it is pointless.
  bool tombstone_would_be_trimmed(const Meta &m) const {
    size_t n = 0;
    for (const Meta &o : e) {
      if (!o.tomb || std::memcmp(o.addr, m.addr, ADDR_LEN) == 0) continue;
      n++;
    }
    if (n < MAX_TOMBSTONES) return false;
    for (const Meta &o : e) {
      if (!o.tomb || std::memcmp(o.addr, m.addr, ADDR_LEN) == 0) continue;
      if (compare_version(m, o) > 0) return false;  // it would push an older one out instead
    }
    return true;
  }
  // Keeps at most MAX_TOMBSTONES tombstones, dropping the lowest versions.
  void trim_tombstones() {
    while (true) {
      size_t n = 0;
      Meta *oldest = nullptr;
      for (Meta &m : e) {
        if (!m.tomb) continue;
        n++;
        if (oldest == nullptr || compare_version(m, *oldest) < 0) oldest = &m;
      }
      if (n <= MAX_TOMBSTONES) return;
      remove(oldest->addr);
    }
  }
};

// What the NimBLE store holds for one bike.
struct LocalBike {
  uint8_t addr[ADDR_LEN];
  uint8_t slot;  // NO_SLOT if it has none
  uint8_t peer[BLOB_LEN];
  uint8_t our[BLOB_LEN];
};

// A bond whose bike the table knows as deleted, and that is the very record
// that was deleted (same hash) and has no slot, is a leftover of that deletion
// (the delete did not reach the store, or the stack wrote the bond again late):
// it is not a pairing and must not bring the bike back (see leftovers()). A
// different record is a new pairing even without a slot: the two-bike component
// can show a fresh bond without a slot until the bike's address is resolved.
inline bool is_leftover(const Meta &m, const LocalBike &b) {
  return m.tomb && b.slot == NO_SLOT && m.hash != 0 && m.hash == record_hash(b.peer, b.our);
}

inline const LocalBike *find_bike(const std::vector<LocalBike> &cur, const uint8_t *addr) {
  for (const LocalBike &b : cur)
    if (std::memcmp(b.addr, addr, ADDR_LEN) == 0) return &b;
  return nullptr;
}

// Keeps the table within what is saved (MAX_ENTRIES): at most MAX_TOMBSTONES
// tombstones, then, if it is still too long, the entries whose bond is gone
// from the store ("missing", see differs()) with the lowest versions. A bike
// that is in the store is never dropped.
inline void trim_table(Table &t, const std::vector<LocalBike> &cur) {
  t.trim_tombstones();
  while (t.e.size() > MAX_ENTRIES) {
    const Meta *lowest = nullptr;
    for (const Meta &m : t.e) {
      if (m.tomb || find_bike(cur, m.addr) != nullptr) continue;
      if (lowest == nullptr || compare_version(m, *lowest) < 0) lowest = &m;
    }
    if (lowest == nullptr) return;
    uint8_t addr[ADDR_LEN];
    std::memcpy(addr, lowest->addr, ADDR_LEN);
    t.remove(addr);
  }
}

// Does the store differ from the table? Slots do not count (they are resolved
// locally). A bike without a slot that the table does not know is not synced
// (a leftover that never belonged to a slot). A live table entry whose bond is
// not in the store is NOT a difference: a bond can be missing for many reasons
// (lost store, an eviction, a failed re-pairing) and none of them is a deletion;
// only an explicit one is (note_deleted). It stays "missing", is left out of
// what is sent, and the other bridges send the bond back.
inline bool differs(const Table &t, const std::vector<LocalBike> &cur) {
  for (const LocalBike &b : cur) {
    const Meta *m = t.find(b.addr);
    if (m == nullptr) {
      if (b.slot == NO_SLOT) continue;
      return true;
    }
    if (is_leftover(*m, b)) continue;
    if (m->tomb || m->hash != record_hash(b.peer, b.our)) return true;
  }
  return false;
}

// Bonds in the store that are leftovers of a recorded deletion: to be deleted
// from the store, not to be taken as a pairing.
inline std::vector<std::array<uint8_t, ADDR_LEN>> leftovers(const Table &t, const std::vector<LocalBike> &cur) {
  std::vector<std::array<uint8_t, ADDR_LEN>> out;
  for (const LocalBike &b : cur) {
    const Meta *m = t.find(b.addr);
    if (m == nullptr || !is_leftover(*m, b)) continue;
    std::array<uint8_t, ADDR_LEN> a;
    std::memcpy(a.data(), b.addr, ADDR_LEN);
    out.push_back(a);
  }
  return out;
}

// Records local changes in the table: a bike that is new or whose records
// changed gets (next generation, own MAC). Returns the number of changed bikes.
// `unix_now` is the wall clock in seconds, or 0 without a valid time.
inline int commit_local(Table &t, const std::vector<LocalBike> &cur, const uint8_t *own_mac, uint32_t unix_now = 0) {
  int changed = 0;
  for (const LocalBike &b : cur) {
    Meta *m = t.find(b.addr);
    uint32_t h = record_hash(b.peer, b.our);
    if (m == nullptr && b.slot == NO_SLOT) continue;
    if (m != nullptr && is_leftover(*m, b)) continue;
    if (m != nullptr && !m->tomb && m->hash == h) continue;
    if (m == nullptr) {
      t.e.push_back(Meta{});
      m = &t.e.back();
      std::memcpy(m->addr, b.addr, ADDR_LEN);
    }
    m->gen = t.next_gen(unix_now);
    std::memcpy(m->origin, own_mac, 6);
    m->tomb = 0;
    m->slot = b.slot;
    m->hash = m->vhash = h;
    changed++;
  }
  trim_table(t, cur);
  return changed;
}

// The user deleted this bike's bond here (the only way a tombstone starts): its
// entry becomes a tombstone with (next generation, own MAC). The caller has
// checked that the bond is gone from the store. The hash of the deleted record
// stays in the tombstone: it is how a later copy of that very record is
// recognised as a leftover (is_leftover()). False if there is no live entry.
inline bool commit_deleted(Table &t, const uint8_t *addr, const uint8_t *own_mac, uint32_t unix_now = 0) {
  Meta *m = t.find(addr);
  if (m == nullptr || m->tomb) return false;
  m->gen = t.next_gen(unix_now);
  std::memcpy(m->origin, own_mac, 6);
  m->tomb = 1;
  m->slot = NO_SLOT;
  m->vhash = 0;
  return true;
}

// What the `bonds:` import left in the store: address and record hash of every
// bond of the configured string.
struct SeedRec {
  uint8_t addr[ADDR_LEN];
  uint32_t hash;
};

// The starting point: the store as it is becomes generation 0, which every real
// change beats. It is not a change and does not move the clock, so freshly
// flashed bridges with the same seed do not fight. A bond equal to a seed
// record gets a zero origin; other bonds present at the very first boot
// (`first`: there was no saved table) get the bridge's own MAC, which beats a
// seed (and two such stores converge by origin, then by hash). With a saved
// table, a bond that is neither the table's nor a seed is not a starting point:
// it is a local change that was not recorded before the reboot (a pairing), and
// the normal check records it. Returns true if the table changed.
inline bool baseline(Table &t, const std::vector<LocalBike> &cur, const std::vector<SeedRec> &seeds, bool first,
                     const uint8_t *own_mac) {
  static const uint8_t zero[6] = {0, 0, 0, 0, 0, 0};
  bool changed = false;
  for (const LocalBike &b : cur) {
    uint32_t h = record_hash(b.peer, b.our);
    Meta *m = t.find(b.addr);
    if (m != nullptr && (m->tomb || m->hash == h)) continue;  // a tombstone is never replaced by a seed
    bool seed = false;
    for (const SeedRec &s : seeds)
      if (s.hash == h && std::memcmp(s.addr, b.addr, ADDR_LEN) == 0) seed = true;
    if (!seed && !first) continue;
    if (m == nullptr) {
      t.e.push_back(Meta{});
      m = &t.e.back();
      std::memcpy(m->addr, b.addr, ADDR_LEN);
    }
    m->gen = 0;
    std::memcpy(m->origin, seed ? zero : own_mac, 6);
    m->tomb = 0;
    m->slot = b.slot;
    m->hash = m->vhash = h;
    changed = true;
  }
  return changed;
}

// Builds the entries to send from the table and the store. A bike whose records
// in the store are not the ones its version stands for (a change that has not
// been recorded yet, or a pairing in progress) is left out: its records must
// never go out under the old version, where a receiver could take them for
// that version.
inline std::vector<Entry> build_entries(const Table &t, const std::vector<LocalBike> &cur) {
  std::vector<Entry> out;
  for (const Meta &m : t.e) {
    Entry en;
    std::memset(&en, 0, sizeof en);
    en.meta = m;
    if (!m.tomb) {
      bool found = false;
      for (const LocalBike &b : cur) {
        if (std::memcmp(b.addr, m.addr, ADDR_LEN) != 0) continue;
        if (record_hash(b.peer, b.our) != m.hash) continue;
        std::memcpy(en.peer, b.peer, BLOB_LEN);
        std::memcpy(en.our, b.our, BLOB_LEN);
        found = true;
      }
      if (!found) continue;  // not in the store, or not recorded yet; nothing to send
    }
    out.push_back(en);
  }
  return out;
}

struct SlotAssign {
  uint8_t addr[ADDR_LEN];
  uint8_t slot;  // NO_SLOT = no free slot for this bike
};

// Which bike sits in which slot, decided from the table alone, so every bridge
// with the same table decides the same. Each bike asks for the slot in its
// entry; if two ask for one, the greater (gen, origin) keeps it and the other
// takes a free slot, or none. Moving a bike this way is a local decision and
// changes no version: bridges would otherwise ping-pong.
inline std::vector<SlotAssign> resolve_slots(const Table &t, int num_slots) {
  std::vector<const Meta *> live;
  for (const Meta &m : t.e)
    if (!m.tomb) live.push_back(&m);
  std::sort(live.begin(), live.end(), [](const Meta *a, const Meta *b) {
    int c = compare_version(*a, *b);
    if (c != 0) return c > 0;  // greater version first
    return std::memcmp(a->addr, b->addr, ADDR_LEN) > 0;
  });
  std::vector<SlotAssign> out;
  std::vector<bool> taken((size_t) num_slots, false);
  for (const Meta *m : live) {
    SlotAssign a;
    std::memcpy(a.addr, m->addr, ADDR_LEN);
    a.slot = NO_SLOT;
    if (m->slot < num_slots && !taken[m->slot]) {
      a.slot = m->slot;
      taken[m->slot] = true;
    }
    out.push_back(a);
  }
  // Second pass in the same order: bikes without their own slot take the lowest free one.
  for (SlotAssign &a : out) {
    if (a.slot != NO_SLOT) continue;
    for (int s = 0; s < num_slots; s++) {
      if (!taken[s]) {
        a.slot = (uint8_t) s;
        taken[s] = true;
        break;
      }
    }
  }
  return out;
}

// ---- Packet: seal / open ----------------------------------------------------

struct Header {
  uint8_t kind;
  uint8_t flags;
  uint8_t mac[6];
  uint32_t clock;    // sender's clock when it sent this
  uint64_t session;  // random per boot of the sender, never 0
  uint32_t counter;  // per session, +1 per datagram
  uint64_t token;    // the sender's challenge to this receiver, 0 = none yet
  uint64_t echo;     // the receiver's challenge as the sender last saw it, 0 = none yet
};

namespace detail {
// Imports the key for one operation and destroys it again. Keeping no key
// handle around means no PSA key slot is held for the lifetime of the firmware.
struct PsaKey {
  psa_key_id_t id{0};
  bool ok{false};
  explicit PsaKey(const uint8_t *key) {
    if (psa_crypto_init() != PSA_SUCCESS) return;
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attr, KEY_LEN * 8);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&attr, PSA_ALG_GCM);
    this->ok = psa_import_key(&attr, key, KEY_LEN, &this->id) == PSA_SUCCESS;
    psa_reset_key_attributes(&attr);
  }
  ~PsaKey() {
    if (this->ok) psa_destroy_key(this->id);
  }
  PsaKey(const PsaKey &) = delete;
  PsaKey &operator=(const PsaKey &) = delete;
};

inline void put_le32(uint8_t *p, uint32_t v) {
  for (int i = 0; i < 4; i++) p[i] = (uint8_t) (v >> (8 * i));
}
inline uint32_t get_le32(const uint8_t *p) {
  return (uint32_t) p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24;
}
inline void put_le64(uint8_t *p, uint64_t v) {
  for (int i = 0; i < 8; i++) p[i] = (uint8_t) (v >> (8 * i));
}
inline uint64_t get_le64(const uint8_t *p) { return (uint64_t) get_le32(p) | (uint64_t) get_le32(p + 4) << 32; }
}  // namespace detail

// Builds a datagram into `out`. Returns its length, 0 on error (payload too
// big, output too small, crypto failure). `nonce` must be fresh random data
// for every datagram: GCM breaks completely if a nonce repeats under one key.
inline size_t seal(const uint8_t *key, const Header &hdr, const uint8_t *nonce, const uint8_t *payload,
                   size_t payload_len, uint8_t *out, size_t cap) {
  if (payload_len == 0 || payload_len > MAX_PAYLOAD) return 0;
  const size_t total = HEADER_LEN + payload_len + TAG_LEN;
  if (total > MAX_DATAGRAM || cap < total) return 0;
  size_t o = 0;
  std::memcpy(out + o, MAGIC, 4);
  o += 4;
  out[o++] = VERSION;
  out[o++] = hdr.kind;
  out[o++] = hdr.flags;
  std::memcpy(out + o, hdr.mac, 6);
  o += 6;
  detail::put_le32(out + o, hdr.clock);
  o += 4;
  detail::put_le64(out + o, hdr.session);
  o += 8;
  detail::put_le32(out + o, hdr.counter);
  o += 4;
  detail::put_le64(out + o, hdr.token);
  o += 8;
  detail::put_le64(out + o, hdr.echo);
  o += 8;
  std::memcpy(out + o, nonce, NONCE_LEN);
  o += NONCE_LEN;
  detail::PsaKey k(key);
  if (!k.ok) return 0;
  size_t written = 0;
  // PSA appends the tag to the ciphertext, which is exactly the wire layout.
  psa_status_t st = psa_aead_encrypt(k.id, PSA_ALG_GCM, nonce, NONCE_LEN, out, HEADER_LEN, payload,
                                     payload_len, out + HEADER_LEN, cap - HEADER_LEN, &written);
  if (st != PSA_SUCCESS || written != payload_len + TAG_LEN) return 0;
  return HEADER_LEN + written;
}

enum class OpenResult : uint8_t {
  OK,
  TOO_SHORT,
  TOO_LONG,
  BAD_MAGIC,
  BAD_VERSION,
  BAD_TAG,  // wrong key or tampered
  CRYPTO_ERROR,
};

// Checks and decrypts a datagram. On OK, `hdr` holds the (now authenticated)
// header fields and `payload` the plaintext. Cheap checks come
// first, so junk on the port costs no AES.
inline OpenResult open(const uint8_t *key, const uint8_t *in, size_t len, Header &hdr, uint8_t *payload,
                       size_t payload_cap, size_t &payload_len) {
  if (len < HEADER_LEN + 1 + TAG_LEN) return OpenResult::TOO_SHORT;
  if (len > MAX_DATAGRAM) return OpenResult::TOO_LONG;
  if (std::memcmp(in, MAGIC, 4) != 0) return OpenResult::BAD_MAGIC;
  if (in[4] != VERSION) return OpenResult::BAD_VERSION;
  const size_t clen = len - HEADER_LEN;  // ciphertext + tag
  if (payload_cap < clen - TAG_LEN) return OpenResult::TOO_LONG;
  detail::PsaKey k(key);
  if (!k.ok) return OpenResult::CRYPTO_ERROR;
  size_t written = 0;
  psa_status_t st = psa_aead_decrypt(k.id, PSA_ALG_GCM, in + OFF_NONCE, NONCE_LEN, in, HEADER_LEN,
                                     in + HEADER_LEN, clen, payload, payload_cap, &written);
  if (st == PSA_ERROR_INVALID_SIGNATURE) return OpenResult::BAD_TAG;
  if (st != PSA_SUCCESS) return OpenResult::CRYPTO_ERROR;
  payload_len = written;
  hdr.kind = in[OFF_KIND];
  hdr.flags = in[OFF_FLAGS];
  std::memcpy(hdr.mac, in + OFF_MAC, 6);
  hdr.clock = detail::get_le32(in + OFF_CLOCK);
  hdr.session = detail::get_le64(in + OFF_SESSION);
  hdr.counter = detail::get_le32(in + OFF_COUNTER);
  hdr.token = detail::get_le64(in + OFF_TOKEN);
  hdr.echo = detail::get_le64(in + OFF_ECHO);
  return OpenResult::OK;
}

// Key text -> bytes. 64 hex digits, either case; false for anything else.
inline bool parse_key_hex(const char *hex, uint8_t *out) {
  if (hex == nullptr || std::strlen(hex) != KEY_LEN * 2) return false;
  for (size_t i = 0; i < KEY_LEN; i++) {
    int v[2];
    for (int j = 0; j < 2; j++) {
      char c = hex[2 * i + j];
      v[j] = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
      if (v[j] < 0) return false;
    }
    out[i] = (uint8_t) (v[0] << 4 | v[1]);
  }
  return true;
}

}  // namespace bond_sync
}  // namespace bosch_ebike_ldi_dual
}  // namespace esphome
