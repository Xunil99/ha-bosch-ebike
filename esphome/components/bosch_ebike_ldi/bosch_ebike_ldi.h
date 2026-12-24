#pragma once

#ifdef USE_ESP32

#include "esphome/core/component.h"
#ifdef USE_BOSCH_EBIKE_LDI_SHARED_IDENTITY
#include "esphome/core/preferences.h"
#endif
#include "esphome/components/binary_sensor/binary_sensor.h"
#include "esphome/components/sensor/sensor.h"
#include "livedata_decoder.h"
#ifdef USE_BOSCH_EBIKE_LDI_SYNC
#include "bond_sync.h"
#endif
#include <string>
#include <cstdint>
#ifdef USE_BOSCH_EBIKE_LDI_SHARED_IDENTITY
#include <cstring>
#include <vector>
#endif

namespace esphome {
namespace bosch_ebike_ldi {

extern const uint8_t LDI_SERVICE_UUID128[16];
extern const uint8_t LDI_LIVE_DATA_CHR_UUID128[16];
static constexpr uint16_t LDI_APPEARANCE_CYCLING = 0x0480;

class BoschEbikeLdi : public Component
#ifdef USE_BOSCH_EBIKE_LDI_SYNC
    , public bond_sync::Host
#endif
{
 public:
  void setup() override;
  void loop() override;
  void dump_config() override;
  float get_setup_priority() const override;

  void set_device_name(const std::string &name) { this->device_name_ = name; }

  // ---- Sensor wiring (set from sensor.py / binary_sensor.py codegen) ----
  void set_speed_sensor(sensor::Sensor *s)              { speed_sensor_ = s; }
  void set_cadence_sensor(sensor::Sensor *s)            { cadence_sensor_ = s; }
  void set_rider_power_sensor(sensor::Sensor *s)        { rider_power_sensor_ = s; }
  void set_ambient_brightness_sensor(sensor::Sensor *s) { ambient_brightness_sensor_ = s; }
  void set_battery_soc_sensor(sensor::Sensor *s)        { battery_soc_sensor_ = s; }
  void set_odometer_sensor(sensor::Sensor *s)           { odometer_sensor_ = s; }

  void set_connected_sensor(binary_sensor::BinarySensor *s)         { connected_sensor_ = s; }
  void set_light_sensor(binary_sensor::BinarySensor *s)             { light_sensor_ = s; }
  void set_system_locked_sensor(binary_sensor::BinarySensor *s)     { system_locked_sensor_ = s; }
  void set_charger_connected_sensor(binary_sensor::BinarySensor *s) { charger_connected_sensor_ = s; }
  void set_light_reserve_sensor(binary_sensor::BinarySensor *s)     { light_reserve_sensor_ = s; }
  void set_diagnosis_active_sensor(binary_sensor::BinarySensor *s)  { diagnosis_active_sensor_ = s; }
  void set_bike_in_motion_sensor(binary_sensor::BinarySensor *s)    { bike_in_motion_sensor_ = s; }

  // ---- Called from NimBLE callback context ----
  void on_connect_state_change(bool connected);
  void on_live_data_notify(const uint8_t *data, size_t len);

  void clear_bonding();

  // Open the discoverable pairing window (default 5 min). While it is open the
  // bridge advertises with the LDI service solicitation so a Flow app can add
  // it; outside the window the bridge advertises privately (no solicitation,
  // non-discoverable, whitelist) so it is invisible to other users' Flow apps
  // while the bonded bike can still reconnect. Exposed as an HA button.
  void start_pairing();
  // True while the pairing window is open (for an HA status binary_sensor).
  bool is_pairing();

  // Master advertising toggle (HA switch, default ON). When OFF the bridge
  // only advertises during a pairing window (boot 5 min / button) and is
  // otherwise fully silent; when ON it additionally does private reconnect
  // advertising to the bonded bike. The 5-minute boot window runs regardless.
  void set_advertising_enabled(bool enabled);
  bool advertising_enabled();

  // ---- Shared identity (several bridges acting as one accessory) ----
  // Compiled in only with a `shared_identity:` block (USE_BOSCH_EBIKE_LDI_SHARED_IDENTITY);
  // without the block this is all absent, so the binary equals one built without
  // the feature.
#ifdef USE_BOSCH_EBIKE_LDI_SHARED_IDENTITY
  // Set from codegen. The address is in display order (first octet as written
  // in YAML), the form esp_iface_mac_addr_set() takes.
  void set_shared_bt_address(uint8_t a0, uint8_t a1, uint8_t a2, uint8_t a3, uint8_t a4, uint8_t a5) {
    const uint8_t mac[6] = {a0, a1, a2, a3, a4, a5};
    std::memcpy(this->shared_bt_address_, mac, 6);
    this->has_shared_bt_address_ = true;
  }
  // Points at a string literal from the generated code, so no copy is made.
  void set_shared_bonds(const char *bonds) { this->shared_bonds_ = bonds; }
  // Log all bonds as one "SHARED_BONDS: v1;..." line (contains key material!).
  // Meant for a template button, like clear_bonding().
  void export_bonds();
#else
  // A lambda on an export button may call this even when the build has no
  // `shared_identity:`: it compiles, does nothing and says why.
  void export_bonds() {
    ESP_LOGW("bosch_ebike_ldi", "export_bonds() needs a shared_identity: block in the YAML");
  }
#endif

  // ---- Bond sync between bridges (shared_identity: sync) ----
  // Set from codegen; without a `sync:` block they are never called and the
  // whole feature is compiled out.
#ifdef USE_BOSCH_EBIKE_LDI_SYNC
  void set_sync_key(const char *key_hex) { this->sync_.set_key(key_hex); }
  void add_sync_peer(const char *host) { this->sync_.add_peer(host); }
  void set_sync_port(uint16_t port) { this->sync_.set_port(port); }
  void set_sync_interval_ms(uint32_t ms) { this->sync_.set_interval_ms(ms); }
#ifdef USE_BOSCH_EBIKE_LDI_SYNC_TIME
  void set_sync_time(time::RealTimeClock *time) { this->sync_.set_time(time); }
#endif
  // bond_sync::Host
  bool sync_ready() override;
  bool sync_collect(std::vector<bond_sync::LocalBike> &out) override;
  bond_sync::ApplyResult sync_check_write(const bond_sync::Entry &e) override;
  bond_sync::ApplyResult sync_write(const bond_sync::Entry &e) override;
  bond_sync::ApplyResult sync_remove(const uint8_t *addr) override;
  int sync_slots() override;
  bond_sync::ApplyResult sync_assign_slots(const std::vector<bond_sync::SlotAssign> &assign) override;
  void sync_done() override;
  bool sync_pairing_in_progress() override;
#endif
  // A pairing is under way or has just failed (re-pairing request, a link that
  // dropped before it was encrypted). The bond sync then leaves the store alone
  // for a few seconds (no bond is taken back or removed): the pairing may still
  // finish and bring its own bond. Callable from any task.
  void note_pairing_activity() {
#ifdef USE_BOSCH_EBIKE_LDI_SYNC
    this->sync_.note_pairing_activity();
#endif
  }
  // The bond store may have changed (pairing, re-pairing, clearing). Callable
  // from any task, including the NimBLE host task: it only sets a flag that
  // loop() looks at later.
  void note_bonds_changed() {
#ifdef USE_BOSCH_EBIKE_LDI_SYNC
    this->sync_.mark_dirty();
#endif
  }

 protected:
#ifdef USE_BOSCH_EBIKE_LDI_SYNC
  bond_sync::BondSync sync_;
  bool collect_bonds_(std::vector<bond_sync::LocalBike> &out);
  bool bike_connected_(const uint8_t *addr7);
  bool sync_changed_{false};  // the store was written since the last sync_done()
#endif
  std::string device_name_{"HA eBike Bridge"};

#ifdef USE_BOSCH_EBIKE_LDI_SHARED_IDENTITY
  bool has_shared_bt_address_{false};
  uint8_t shared_bt_address_[6]{0, 0, 0, 0, 0, 0};
  const char *shared_bonds_{nullptr};
  // FNV-1 hash of the bonds string imported on the last boot (see the import).
  ESPPreferenceObject bonds_hash_pref_;
  // Writes the configured bonds into the NimBLE store; runs from setup().
  void import_shared_bonds_();
#ifdef USE_BOSCH_EBIKE_LDI_SYNC
  void add_sync_seeds_();
#endif
#endif

  // Connection state plumbing
  bool pending_connected_state_{false};
  bool last_published_connected_{false};
  bool connection_dirty_{false};

  // Last decoded values (held across notifications since fields may be sparse)
  LiveData latest_;
  bool data_dirty_{false};

  // Sensors
  sensor::Sensor *speed_sensor_{nullptr};
  sensor::Sensor *cadence_sensor_{nullptr};
  sensor::Sensor *rider_power_sensor_{nullptr};
  sensor::Sensor *ambient_brightness_sensor_{nullptr};
  sensor::Sensor *battery_soc_sensor_{nullptr};
  sensor::Sensor *odometer_sensor_{nullptr};

  binary_sensor::BinarySensor *connected_sensor_{nullptr};
  binary_sensor::BinarySensor *light_sensor_{nullptr};
  binary_sensor::BinarySensor *system_locked_sensor_{nullptr};
  binary_sensor::BinarySensor *charger_connected_sensor_{nullptr};
  binary_sensor::BinarySensor *light_reserve_sensor_{nullptr};
  binary_sensor::BinarySensor *diagnosis_active_sensor_{nullptr};
  binary_sensor::BinarySensor *bike_in_motion_sensor_{nullptr};

  void publish_decoded_();
};

}  // namespace bosch_ebike_ldi
}  // namespace esphome

#endif
