#pragma once

// Runtime bond sync between bridges (see esphome/SHARED_IDENTITY.md,
// "Automatic sync between bridges"). Compiled only when a `sync:` block is
// configured. This file and bond_sync.cpp are the ESPHome side: socket, peer
// lookup, preference, log. The protocol logic is bond_sync_core.h, which has no
// ESPHome includes so that it can be tested on a host.
// Duplicated in the sibling component; keep both copies identical apart from the
// namespace, the USE_ define and KIND.

#include "esphome/core/defines.h"

#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SYNC

#include "esphome/core/preferences.h"
#include "esphome/components/socket/socket.h"
#include "esphome/components/socket/ipv4_resolve.h"
#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SYNC_TIME
#include "esphome/components/time/real_time_clock.h"
#endif
#include "bond_sync_core.h"

#include <memory>
#include <string>
#include <vector>

namespace esphome {
namespace bosch_ebike_ldi_dual {
namespace bond_sync {

// The bridge component implements this (all on the main loop task).
using Host = StoreHost;

class BondSync : public CoreHost {
 public:
  static constexpr uint8_t KIND = KIND_DUAL;

  BondSync() : core_(this, KIND) {}

  void set_host(Host *host) { this->host_ = host; }
  // Points at a string literal from the generated code (64 hex digits).
  void set_key(const char *key_hex) { this->key_hex_ = key_hex; }
  void add_peer(const char *host);
  void set_port(uint16_t port) { this->port_ = port; }
  void set_interval_ms(uint32_t ms) { this->interval_ms_ = ms; }
#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SYNC_TIME
  void set_time(time::RealTimeClock *time) { this->time_ = time; }
#endif

  // Reads the persisted versions, clock and join state and prepares buffers and
  // crypto. Called from the component's setup(), BEFORE the static `bonds:`
  // import, because the import is skipped once the clock is above 0. Returns
  // false (and stays disabled) when the key is unusable.
  bool begin();
  bool enabled() const { return this->enabled_; }
  // The sync clock; above 0 once this bridge has synced or had a change of its
  // own, which is when the static `bonds:` import stops running.
  uint32_t clock() const { return this->core_.clock(); }
  // The static `bonds:` import ran at this boot with this bond (peer and own
  // record, export layout): a store record equal to it is the baseline
  // (generation 0), not a local change.
  void add_seed(const uint8_t *peer, const uint8_t *our) { this->core_.add_seed(peer, our); }
  // The user deleted a bond here (clear_bonding), after it is gone from the store.
  void note_deleted(const uint8_t *addr) { this->core_.note_deleted(millis(), addr); }
  void note_deleted_all() { this->core_.note_deleted_all(millis()); }
  // The bond store may have changed (pairing, re-pairing, clear). Safe to call
  // from the NimBLE host task: it only sets a flag; loop() does the work.
  void mark_dirty() { this->core_.mark_dirty(); }
  // A pairing is under way or just failed; see Core::note_pairing_activity().
  void note_pairing_activity() { this->core_.note_pairing_activity(millis()); }

  void loop();
  void dump_config();

  // CoreHost: store calls go to the bridge component, the rest is below.
  bool sync_ready() override { return this->host_->sync_ready(); }
  bool sync_collect(std::vector<LocalBike> &out) override { return this->host_->sync_collect(out); }
  ApplyResult sync_check_write(const Entry &e) override { return this->host_->sync_check_write(e); }
  ApplyResult sync_write(const Entry &e) override { return this->host_->sync_write(e); }
  ApplyResult sync_remove(const uint8_t *addr) override { return this->host_->sync_remove(addr); }
  int sync_slots() override { return this->host_->sync_slots(); }
  ApplyResult sync_assign_slots(const std::vector<SlotAssign> &a) override { return this->host_->sync_assign_slots(a); }
  void sync_done() override { this->host_->sync_done(); }
  bool sync_pairing_in_progress() override { return this->host_->sync_pairing_in_progress(); }
  uint32_t sync_unix_time() override;
  bool sync_has_time_source() override;
  void sync_random(uint8_t *out, size_t len) override;
  size_t sync_peer_count() override { return this->peers_.size(); }
  uint32_t sync_peer_ip(size_t i) override { return this->peers_[i]->have_addr ? this->peers_[i]->addr : 0; }
  bool sync_send(uint32_t ip, const uint8_t *data, size_t len) override;
  bool sync_save(const Table &t, bool flush) override;
  void sync_log(Level level, const char *msg) override;

 protected:
  struct Stored {  // persisted (ESPHome preference)
    uint32_t clock;
    uint32_t joined;
    uint32_t applying;  // a received bond was being written (Table::applying)
    uint8_t apply_addr[ADDR_LEN];
    uint8_t left_set;   // Table::left_set
    uint32_t left_hash;
    Meta apply_meta;
    uint32_t count;
    Meta e[MAX_ENTRIES];
  };
  struct Peer {
    std::string host;
    socket::Ipv4Resolve resolve;
    bool started{false};
    bool have_addr{false};
    uint32_t addr{0};  // network order, last successful lookup
    bool retry_pending{false};
    uint32_t waits_since{0};
    uint32_t wait_ms{0};
  };

  bool open_socket_(uint32_t now);
  void service_peers_(uint32_t now);
  void receive_(uint32_t now);

  Host *host_{nullptr};
  Core core_;
  const char *key_hex_{nullptr};
  std::vector<std::unique_ptr<Peer>> peers_;
  uint16_t port_{18600};
  uint32_t interval_ms_{60000};
  Limit send_log_;
  bool enabled_{false};
#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SYNC_TIME
  time::RealTimeClock *time_{nullptr};
#endif

  std::unique_ptr<socket::UDPSocket> sock_;
  bool sock_retry_pending_{false};
  uint32_t sock_tried_at_{0};
  bool rx_more_{false};
  std::unique_ptr<uint8_t[]> rx_;  // one more than MAX_DATAGRAM, to see oversize datagrams

  ESPPreferenceObject pref_;
};

}  // namespace bond_sync
}  // namespace bosch_ebike_ldi_dual
}  // namespace esphome

#endif  // USE_BOSCH_EBIKE_LDI_DUAL_SYNC
