#ifdef USE_ESP32

#include "bosch_ebike_ldi.h"
#if defined(USE_BOSCH_EBIKE_LDI_SYNC) && !defined(USE_BOSCH_EBIKE_LDI_SHARED_IDENTITY)
// codegen emits _SYNC only together with _SHARED_IDENTITY; the sync code uses its helpers.
#error "USE_BOSCH_EBIKE_LDI_SYNC needs USE_BOSCH_EBIKE_LDI_SHARED_IDENTITY"
#endif
#include "esphome/core/log.h"
#include "esphome/core/helpers.h"
#include "esphome/core/application.h"
#ifdef USE_BOSCH_EBIKE_LDI_SHARED_IDENTITY
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#endif

extern "C" {
#include "esp_bt.h"
#include "esp_log.h"
#ifdef USE_BOSCH_EBIKE_LDI_SHARED_IDENTITY
#include "esp_mac.h"
#endif
#include "nvs_flash.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#ifdef USE_BOSCH_EBIKE_LDI_SYNC
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#endif
#include "host/ble_hs.h"
#include "host/ble_uuid.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "nimble/hci_common.h"  // BLE_HCI_ADV_FILT_* advertising filter policies
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
// NVS-backed bond store (provided by NimBLE's ble_store_config helper)
void ble_store_config_init(void);
}

namespace esphome {
namespace bosch_ebike_ldi {

static const char *const TAG = "bosch_ebike_ldi";

// Spec V1.0: 0000xxxx-eaa2-11e9-81b4-2a2ae2dbcce4 with xxxx=eb20/eb21.
// NimBLE expects 128-bit UUIDs in little-endian byte order.
const uint8_t LDI_SERVICE_UUID128[16] = {
    0xe4, 0xcc, 0xdb, 0xe2, 0x2a, 0x2a, 0xb4, 0x81,
    0xe9, 0x11, 0xa2, 0xea, 0x20, 0xeb, 0x00, 0x00,
};
const uint8_t LDI_LIVE_DATA_CHR_UUID128[16] = {
    0xe4, 0xcc, 0xdb, 0xe2, 0x2a, 0x2a, 0xb4, 0x81,
    0xe9, 0x11, 0xa2, 0xea, 0x21, 0xeb, 0x00, 0x00,
};

// AD type for 128-bit Service Solicitation list (BT Core Suppl. Part A §1.10).
static constexpr uint8_t AD_TYPE_SOL_UUIDS128 = 0x15;

// Singleton pointer so static C-callbacks can reach the instance.
static BoschEbikeLdi *g_instance = nullptr;

// ---- Forward decls for static callbacks -------------------------------------
static void ble_host_task(void *param);
static void on_stack_reset(int reason);
static void on_stack_sync();
static int gap_event_handler(struct ble_gap_event *event, void *arg);
static int on_disc_svc(uint16_t conn_handle, const struct ble_gatt_error *error,
                       const struct ble_gatt_svc *svc, void *arg);
static int on_disc_chr(uint16_t conn_handle, const struct ble_gatt_error *error,
                       const struct ble_gatt_chr *chr, void *arg);
static int on_disc_dsc(uint16_t conn_handle, const struct ble_gatt_error *error,
                       uint16_t chr_val_handle,
                       const struct ble_gatt_dsc *dsc, void *arg);
static int on_cccd_write(uint16_t conn_handle, const struct ble_gatt_error *error,
                         struct ble_gatt_attr *attr, void *arg);
static int on_chr_read(uint16_t conn_handle, const struct ble_gatt_error *error,
                       struct ble_gatt_attr *attr, void *arg);
static int on_mtu_exchange(uint16_t conn_handle, const struct ble_gatt_error *error,
                           uint16_t mtu, void *arg);
// One-time diagnostic full-GATT scan (issue #42): enumerate every service and
// characteristic the bike exposes over the LDI accessory link, logged once per
// boot. Read-only; runs after the eb20/eb21 live-data path is already up.
static int on_diag_svc(uint16_t conn_handle, const struct ble_gatt_error *error,
                       const struct ble_gatt_svc *svc, void *arg);
static int on_diag_chr(uint16_t conn_handle, const struct ble_gatt_error *error,
                       const struct ble_gatt_chr *chr, void *arg);
static bool g_diag_scan_done = false;

// ---- Per-connection discovery state -----------------------------------------
struct ConnectionContext {
  uint16_t conn_handle{BLE_HS_CONN_HANDLE_NONE};
  uint16_t live_chr_val_handle{0};
  uint16_t live_chr_end_handle{0};
  uint16_t live_svc_start_handle{0};
  uint16_t live_svc_end_handle{0};
  bool encrypted{false};
};
static ConnectionContext g_conn;

// ---- Helpers ----------------------------------------------------------------
static void log_hex(const char *prefix, const uint8_t *buf, size_t len) {
  // Log up to 64 bytes inline to keep the log readable.
  char hex[3 * 64 + 1];
  size_t to_print = len < 64 ? len : 64;
  for (size_t i = 0; i < to_print; i++) {
    snprintf(&hex[i * 3], 4, "%02x ", buf[i]);
  }
  hex[to_print > 0 ? (to_print * 3 - 1) : 0] = '\0';
  ESP_LOGD(TAG, "%s len=%u: %s%s", prefix, (unsigned) len, hex, len > 64 ? " …" : "");
}

// Build raw advertising payload including Service Solicitation 128-bit (AD 0x15).
// NimBLE's ble_hs_adv_fields struct cannot represent solicitation, so we build
// the byte sequence by hand and pass it to ble_gap_adv_set_data().
static int build_adv_payload(uint8_t *buf, size_t buf_len, size_t *out_len,
                             const std::string &name, bool pairing) {
  size_t pos = 0;
  // 1) Flags. Pairing window: LE General Discoverable + BR/EDR Not Supported
  //    (0x06) so a Flow app can find and add the bridge. Private reconnect
  //    mode: BR/EDR Not Supported only (0x04) -> NOT discoverable, so other
  //    users' Flow apps do not list it.
  if (pos + 3 > buf_len) return -1;
  buf[pos++] = 0x02; buf[pos++] = 0x01; buf[pos++] = (uint8_t) (pairing ? 0x06 : 0x04);

  // 2) Appearance (LE): Cycling generic = 0x0480
  if (pos + 4 > buf_len) return -1;
  buf[pos++] = 0x03; buf[pos++] = 0x19;
  buf[pos++] = (uint8_t) (LDI_APPEARANCE_CYCLING & 0xff);
  buf[pos++] = (uint8_t) ((LDI_APPEARANCE_CYCLING >> 8) & 0xff);

  // 3) Service Solicitation – 128-bit (AD type 0x15), UUID in little-endian.
  //    ONLY in the pairing window: the solicitation is exactly what makes a
  //    Flow app recognise us as a pairable Bosch accessory. In private
  //    reconnect mode we omit it; the bonded bike reconnects by our address.
  if (pairing) {
    if (pos + 2 + 16 > buf_len) return -1;
    buf[pos++] = 1 + 16; buf[pos++] = AD_TYPE_SOL_UUIDS128;
    memcpy(&buf[pos], LDI_SERVICE_UUID128, 16);
    pos += 16;
  }

  // 4) Complete Local Name (truncate if needed; total adv payload max 31 bytes).
  size_t remaining = buf_len - pos;
  size_t name_max = remaining >= 2 ? remaining - 2 : 0;
  size_t name_len = name.size() < name_max ? name.size() : name_max;
  if (name_len > 0) {
    buf[pos++] = (uint8_t) (1 + name_len);
    buf[pos++] = 0x09;  // Complete Local Name
    memcpy(&buf[pos], name.data(), name_len);
    pos += name_len;
  }

  *out_len = pos;
  return 0;
}

// Cache for static use in start_advertising().
extern std::string g_device_name_cache;

// Pairing window. While > 0 and not yet elapsed, advertise discoverable with
// the LDI solicitation (Flow app can add the bridge). Otherwise advertise
// privately so other users' Flow apps never see it. Set by start_pairing()
// and, on first boot without a bond, by on_stack_sync().
static constexpr uint32_t PAIRING_WINDOW_MS = 5 * 60 * 1000;  // 5 minutes
static uint32_t g_pairing_until_ms = 0;

// Master advertising toggle (HA switch). Default on. When off, the bridge only
// advertises inside a pairing window (boot / button); otherwise it stays fully
// silent (no background reconnect). The boot window always overrides this.
static bool g_adv_enabled = true;

// True once the NimBLE host has synced (on_stack_sync ran). Until then NO GAP
// or bond-store call is safe. The 'eBike Advertising' switch restores its
// persisted state during early boot (RESTORE_DEFAULT_ON) and would otherwise
// call ble_gap_*/the bond store before the stack is ready -> boot crash on the
// 2nd boot once the NVS store is populated (Issue #41).
static bool g_ble_synced = false;

static bool pairing_window_open() {
  return g_pairing_until_ms != 0 && (int32_t) (g_pairing_until_ms - millis()) > 0;
}

// Periodic advertising watchdog (forum reports from wulf and Friedhofsblond,
// issue #59 thread): start_advertising() already re-arms on every disconnect,
// failed connect attempt, and pairing-window expiry, but a bridge left
// running for a long time with nothing in that list happening (e.g. a
// Sonoff charge-limiter that just sits there advertising privately for
// days) has no periodic check that it is actually still advertising. If
// any NimBLE/controller edge case silently stops it without going through
// one of those paths, the bridge would stay invisible indefinitely with no
// log to explain why - both reports describe exactly this symptom (a bike
// failing to reconnect until the advertising is manually restarted via the
// "eBike Advertising" switch). Checked every ADV_WATCHDOG_INTERVAL_MS while
// disconnected; a no-op almost always, since ble_gap_adv_active() normally
// reports true already.
static constexpr uint32_t ADV_WATCHDOG_INTERVAL_MS = 30000;
static uint32_t g_last_adv_watchdog_ms = 0;

// Periodic forced re-arm (Friedhofsblond, forum follow-up to issue #59). The
// watchdog above only fires when ble_gap_adv_active() reports FALSE, so it is
// blind to the failure that was actually reported: the switch is on, NimBLE
// still considers itself to be advertising, and yet a waking bike never
// connects - until the user flips the "eBike Advertising" switch off and on.
// That switch does something the watchdog never does: a real
// ble_gap_adv_stop() followed by start_advertising(), which also rebuilds the
// bond whitelist. So do exactly that on a slow timer while disconnected. The
// gap is a few milliseconds and there is no connection to disturb.
// start_advertising() resets the clock, so this only triggers when
// advertising has been running untouched for the full interval.
static constexpr uint32_t ADV_REARM_INTERVAL_MS = 300000;  // 5 min
static uint32_t g_last_adv_rearm_ms = 0;

// Upper bound for reading bonded peers (well above NimBLE's default 3 bonds).
static constexpr int MAX_BOND_PROBE = 8;

// Number of bikes currently bonded in the NVS store.
static int bonded_peer_count() {
  ble_addr_t addrs[MAX_BOND_PROBE];
  int num = 0;
  if (ble_store_util_bonded_peers(addrs, &num, MAX_BOND_PROBE) != 0)
    return 0;
  return num;
}

// Restrict who may scan/connect to the bonded bike(s) only.
static void apply_bond_whitelist() {
  ble_addr_t addrs[MAX_BOND_PROBE];
  int num = 0;
  if (ble_store_util_bonded_peers(addrs, &num, MAX_BOND_PROBE) == 0 && num > 0)
    ble_gap_wl_set(addrs, num);
}

static int start_advertising() {
  const bool pairing = pairing_window_open();

  // Outside a pairing window, advertise only if the master switch is on AND a
  // bike is bonded (private reconnect). Otherwise stay fully silent. A pairing
  // window (boot / button) always advertises, regardless of the switch.
  if (!pairing && (!g_adv_enabled || bonded_peer_count() == 0)) {
    ESP_LOGI(TAG, "Idle (advertising %s, pairing window closed). Press 'Pairing starten' to add a bike.",
             g_adv_enabled ? "on but no bond" : "disabled");
    return 0;
  }

  uint8_t adv_buf[31];
  size_t adv_len = 0;
  if (build_adv_payload(adv_buf, sizeof(adv_buf), &adv_len, g_device_name_cache, pairing) != 0) {
    ESP_LOGE(TAG, "adv payload build failed");
    return -1;
  }

  int rc = ble_gap_adv_set_data(adv_buf, adv_len);
  if (rc != 0) {
    ESP_LOGE(TAG, "ble_gap_adv_set_data failed: %d", rc);
    return rc;
  }

  struct ble_gap_adv_params adv_params = {};
  adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
  adv_params.itvl_min = 0;  // use default (~1.28 s)
  adv_params.itvl_max = 0;
  if (pairing) {
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    adv_params.filter_policy = BLE_HCI_ADV_FILT_NONE;
  } else {
    // Private reconnect: not discoverable, only the bonded bike may connect.
    adv_params.disc_mode = BLE_GAP_DISC_MODE_NON;
    apply_bond_whitelist();
    adv_params.filter_policy = BLE_HCI_ADV_FILT_BOTH;
  }

  rc = ble_gap_adv_start(BLE_OWN_ADDR_PUBLIC, nullptr, BLE_HS_FOREVER,
                         &adv_params, gap_event_handler, nullptr);
  if (rc != 0) {
    ESP_LOGE(TAG, "ble_gap_adv_start failed: %d", rc);
  } else {
    // Any successful (re)start restarts the forced-re-arm clock, so the
    // periodic re-arm in loop() only fires after advertising has genuinely
    // been left alone for the whole interval.
    g_last_adv_rearm_ms = millis();
    ESP_LOGI(TAG, "Advertising started (%s), name='%s'",
             pairing ? "PAIRING: discoverable + solicitation eb20"
                     : "private reconnect: non-discoverable, whitelist, no solicitation",
             g_device_name_cache.c_str());
  }
  return rc;
}

// Definition of the cache declared above.
std::string g_device_name_cache;

#ifdef USE_BOSCH_EBIKE_LDI_SHARED_IDENTITY
// ---- Shared identity: bond export/import blob (format v1) -------------------
// Several bridges can act as ONE accessory for the bike if they share the BT
// address AND the bond records (see esphome/SHARED_IDENTITY.md). The records
// travel as text: "v1;" + bonds joined by ";", each "<slot>:<peer_sec>:<our_sec>"
// with both records as lowercase hex. A record is serialized field by field in
// a fixed little-endian layout, never memcpy'd from the struct, because the
// struct layout depends on the NimBLE config (e.g. bond_count only exists with
// BLE_STORE_MAX_BONDS) and must not leak into a blob that other builds read.
//   addr type 1 | addr 6 (NimBLE order) | key_size 1 | ediv 2 | rand 8 |
//   ltk 16 | irk 16 | csrk 16 | sign_counter 4 | flags 1   = 71 bytes
// flags: bit0 ltk_present, bit1 irk_present, bit2 csrk_present,
//        bit3 authenticated, bit4 sc
// This block is duplicated in the sibling component (they cannot share source
// files); keep both copies identical.
static constexpr size_t SEC_BLOB_LEN = 71;
static constexpr size_t SEC_BLOB_HEX_LEN = SEC_BLOB_LEN * 2;

struct SharedBond {
  int slot;
  struct ble_store_value_sec peer;
  struct ble_store_value_sec our;
};

static void put_le(uint8_t *p, uint64_t v, int n) {
  for (int i = 0; i < n; i++) p[i] = (uint8_t) (v >> (8 * i));
}

static uint64_t get_le(const uint8_t *p, int n) {
  uint64_t v = 0;
  for (int i = 0; i < n; i++) v |= (uint64_t) p[i] << (8 * i);
  return v;
}

static void sec_to_blob(const struct ble_store_value_sec &s, uint8_t *out) {
  size_t o = 0;
  out[o++] = s.peer_addr.type;
  std::memcpy(out + o, s.peer_addr.val, 6); o += 6;
  out[o++] = s.key_size;
  put_le(out + o, s.ediv, 2); o += 2;
  put_le(out + o, s.rand_num, 8); o += 8;
  // Keys that are flagged absent may hold stale bytes in the struct; zero them
  // so equal records always serialize equally (the import compares blobs).
  std::memset(out + o, 0, 48);
  if (s.ltk_present) std::memcpy(out + o, s.ltk, 16);
  if (s.irk_present) std::memcpy(out + o + 16, s.irk, 16);
  if (s.csrk_present) std::memcpy(out + o + 32, s.csrk, 16);
  o += 48;
  put_le(out + o, s.sign_counter, 4); o += 4;
  out[o++] = (s.ltk_present ? 0x01 : 0) | (s.irk_present ? 0x02 : 0) |
             (s.csrk_present ? 0x04 : 0) | (s.authenticated ? 0x08 : 0) |
             (s.sc ? 0x10 : 0);
}

static bool blob_to_sec(const uint8_t *in, struct ble_store_value_sec &s) {
  std::memset(&s, 0, sizeof s);
  size_t o = 0;
  s.peer_addr.type = in[o++];
  std::memcpy(s.peer_addr.val, in + o, 6); o += 6;
  s.key_size = in[o++];
  s.ediv = (uint16_t) get_le(in + o, 2); o += 2;
  s.rand_num = get_le(in + o, 8); o += 8;
  std::memcpy(s.ltk, in + o, 16);
  std::memcpy(s.irk, in + o + 16, 16);
  std::memcpy(s.csrk, in + o + 32, 16);
  o += 48;
  s.sign_counter = (uint32_t) get_le(in + o, 4); o += 4;
  uint8_t flags = in[o];
  s.ltk_present = flags & 0x01;
  s.irk_present = (flags >> 1) & 0x01;
  s.csrk_present = (flags >> 2) & 0x01;
  s.authenticated = (flags >> 3) & 0x01;
  s.sc = (flags >> 4) & 0x01;
  // Reject what the stack would never have produced, so a garbled paste cannot
  // plant a record NimBLE then trips over.
  if (s.peer_addr.type > BLE_ADDR_RANDOM || s.key_size > 16 || (flags & 0xe0) != 0)
    return false;
  return s.ltk_present || s.irk_present || s.csrk_present;
}

static void hex_encode(const uint8_t *in, size_t n, std::string &out) {
  static const char DIGITS[] = "0123456789abcdef";
  for (size_t i = 0; i < n; i++) {
    out += DIGITS[in[i] >> 4];
    out += DIGITS[in[i] & 0x0f];
  }
}

static int hex_nibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static bool hex_decode(const char *in, size_t n_bytes, uint8_t *out) {
  for (size_t i = 0; i < n_bytes; i++) {
    int hi = hex_nibble(in[2 * i]);
    int lo = hex_nibble(in[2 * i + 1]);
    if (hi < 0 || lo < 0) return false;
    out[i] = (uint8_t) (hi << 4 | lo);
  }
  return true;
}

// "<slot>:<peer hex>:<our hex>" is exactly this long.
static constexpr size_t SHARED_BOND_TEXT_LEN = 1 + 1 + SEC_BLOB_HEX_LEN + 1 + SEC_BLOB_HEX_LEN;

// Parses the whole string before anything is applied, so a truncated or
// mangled paste imports nothing instead of half a bond list. unique_slots is
// for the two-bike component, where two bonds on one slot cannot both be kept.
static bool parse_shared_bonds(const char *str, std::vector<SharedBond> &out, bool unique_slots) {
  if (std::strncmp(str, "v1;", 3) != 0) {
    ESP_LOGE(TAG, "Shared identity: bonds must start with \"v1;\"");
    return false;
  }
  const char *p = str + 3;
  while (true) {
    const char *end = std::strchr(p, ';');
    size_t len = end != nullptr ? (size_t) (end - p) : std::strlen(p);
    size_t idx = out.size();
    if (len != SHARED_BOND_TEXT_LEN || (p[0] != '0' && p[0] != '1') || p[1] != ':' ||
        p[2 + SEC_BLOB_HEX_LEN] != ':') {
      ESP_LOGE(TAG, "Shared identity: bond %u is malformed (length %u, expected %u)",
               (unsigned) idx, (unsigned) len, (unsigned) SHARED_BOND_TEXT_LEN);
      return false;
    }
    SharedBond b;
    uint8_t blob[SEC_BLOB_LEN];
    b.slot = p[0] - '0';
    if (!hex_decode(p + 2, SEC_BLOB_LEN, blob) || !blob_to_sec(blob, b.peer) ||
        !hex_decode(p + 3 + SEC_BLOB_HEX_LEN, SEC_BLOB_LEN, blob) || !blob_to_sec(blob, b.our)) {
      ESP_LOGE(TAG, "Shared identity: bond %u has invalid hex or record data", (unsigned) idx);
      return false;
    }
    if (ble_addr_cmp(&b.peer.peer_addr, &b.our.peer_addr) != 0) {
      ESP_LOGE(TAG, "Shared identity: bond %u: peer and own record belong to different addresses",
               (unsigned) idx);
      return false;
    }
    for (const SharedBond &prev : out) {
      if (ble_addr_cmp(&prev.peer.peer_addr, &b.peer.peer_addr) == 0) {
        ESP_LOGE(TAG, "Shared identity: bond %u repeats an earlier peer address", (unsigned) idx);
        return false;
      }
      if (unique_slots && prev.slot == b.slot) {
        ESP_LOGE(TAG, "Shared identity: bond %u repeats slot %d", (unsigned) idx, b.slot);
        return false;
      }
    }
    out.push_back(b);
    if (end == nullptr) return true;
    p = end + 1;
  }
}

// Store access goes through ble_hs_cfg.store_{read,write}_cb directly instead
// of ble_store_{read,write}_*(): the import runs in setup() before the host
// task exists, and ble_store_write_peer_sec() would also program the peer's IRK
// into the controller's resolving list via HCI, which is not up yet. The host
// restores all stored IRKs into the controller during sync anyway. Nothing else
// touches the store this early, so skipping ble_hs_lock() is safe as well.
enum SecState { SEC_MISSING, SEC_EQUAL, SEC_DIFFERS };

// `locked`: go through ble_store_read(), which takes ble_hs_lock() like every
// other host store access. The bond sync uses it at runtime, while the host
// task is running; the boot import has no host task yet and skips the lock.
static bool store_sec_read(int obj_type, const ble_addr_t &addr, struct ble_store_value_sec &out, bool locked = false) {
  union ble_store_key key;
  union ble_store_value cur;
  std::memset(&key, 0, sizeof key);
  std::memset(&cur, 0, sizeof cur);
  key.sec.peer_addr = addr;
  const int rc = locked ? ble_store_read(obj_type, &key, &cur) : ble_hs_cfg.store_read_cb(obj_type, &key, &cur);
  if (rc != 0) return false;
  out = cur.sec;
  return true;
}

static SecState store_sec_state(int obj_type, const struct ble_store_value_sec &want, bool locked = false) {
  struct ble_store_value_sec cur;
  if (!store_sec_read(obj_type, want.peer_addr, cur, locked)) return SEC_MISSING;
  uint8_t a[SEC_BLOB_LEN], b[SEC_BLOB_LEN];
  sec_to_blob(cur, a);
  sec_to_blob(want, b);
  return std::memcmp(a, b, SEC_BLOB_LEN) == 0 ? SEC_EQUAL : SEC_DIFFERS;
}

static int store_sec_write(int obj_type, const struct ble_store_value_sec &sec) {
  union ble_store_value val;
  std::memset(&val, 0, sizeof val);
  // bond_count (if the build has it) stays 0: the store assigns it on write.
  val.sec = sec;
  int rc = ble_hs_cfg.store_write_cb(obj_type, &val);
  if (rc != 0) {
    ESP_LOGE(TAG, "Shared identity: store write failed rc=%d%s", rc,
             rc == BLE_HS_ESTORE_CAP ? " (bond store full, raise CONFIG_BT_NIMBLE_MAX_BONDS)" : "");
  }
  return rc;
}

static void store_sec_delete(int obj_type, const ble_addr_t &addr) {
  union ble_store_key key;
  std::memset(&key, 0, sizeof key);
  key.sec.peer_addr = addr;
  ble_hs_cfg.store_delete_cb(obj_type, &key);
}

static void format_addr(const uint8_t *nimble_val, char *out);

// Imports one bond (own and peer record) as a whole; the pair is never mixed
// from two pairings, because that would never match the bike's keys.
//
// `yaml_wins` is true when the blob is new (a fresh export was deployed):
// differing local records are replaced. When it is the same blob as on the last
// boot, only MISSING records are written: a differing local record means the
// bike was re-paired here since, and silently undoing that on every boot would
// be worse. Writes only when needed, so an unchanged boot does no NVS write.
enum ImportResult {
  IMPORT_UNCHANGED,  // nothing to do, or the local bond was kept
  IMPORT_WRITTEN,
  IMPORT_NO_ROOM,  // the bond store is full; trying again changes nothing
  IMPORT_FAILED,   // a write failed for another reason
};

static ImportResult import_one_bond(const SharedBond &b, bool yaml_wins) {
  const SecState our_st = store_sec_state(BLE_STORE_OBJ_TYPE_OUR_SEC, b.our);
  const SecState peer_st = store_sec_state(BLE_STORE_OBJ_TYPE_PEER_SEC, b.peer);
  if (our_st == SEC_EQUAL && peer_st == SEC_EQUAL) return IMPORT_UNCHANGED;
  if (our_st == SEC_DIFFERS || peer_st == SEC_DIFFERS) {
    char addr[18];
    format_addr(b.peer.peer_addr.val, addr);
    if (!yaml_wins) {
      ESP_LOGW(TAG, "Shared identity: local bond for %s is newer than configured bonds, keeping it; "
                    "re-export and update all bridges", addr);
      return IMPORT_UNCHANGED;
    }
    ESP_LOGW(TAG, "Shared identity: local bond for %s differs from configured bonds, replacing", addr);
  }
  // Both previous records, to put the pair back if a write fails. NimBLE changes
  // its RAM copy before it saves to flash, so a failed write can leave the new
  // record in RAM; undoing both sides leaves the old bond or none, never half of
  // each. (A store that is full refuses the write without changing anything.)
  struct ble_store_value_sec prev_our, prev_peer;
  if ((our_st == SEC_DIFFERS && !store_sec_read(BLE_STORE_OBJ_TYPE_OUR_SEC, b.our.peer_addr, prev_our)) ||
      (peer_st == SEC_DIFFERS && !store_sec_read(BLE_STORE_OBJ_TYPE_PEER_SEC, b.peer.peer_addr, prev_peer)))
    return IMPORT_FAILED;
  int rc = our_st == SEC_EQUAL ? 0 : store_sec_write(BLE_STORE_OBJ_TYPE_OUR_SEC, b.our);
  if (rc == 0 && peer_st != SEC_EQUAL) rc = store_sec_write(BLE_STORE_OBJ_TYPE_PEER_SEC, b.peer);
  if (rc == 0) return IMPORT_WRITTEN;
  if (our_st == SEC_MISSING) store_sec_delete(BLE_STORE_OBJ_TYPE_OUR_SEC, b.our.peer_addr);
  if (our_st == SEC_DIFFERS) store_sec_write(BLE_STORE_OBJ_TYPE_OUR_SEC, prev_our);
  if (peer_st == SEC_MISSING) store_sec_delete(BLE_STORE_OBJ_TYPE_PEER_SEC, b.peer.peer_addr);
  if (peer_st == SEC_DIFFERS) store_sec_write(BLE_STORE_OBJ_TYPE_PEER_SEC, prev_peer);
  return rc == BLE_HS_ESTORE_CAP ? IMPORT_NO_ROOM : IMPORT_FAILED;
}

static void format_addr(const uint8_t *nimble_val, char *out) {
  // NimBLE keeps addresses least-significant byte first; people read them the
  // other way round.
  std::snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x", nimble_val[5], nimble_val[4],
                nimble_val[3], nimble_val[2], nimble_val[1], nimble_val[0]);
}

// Own BT identity address in display order, filled by on_stack_sync() so
// dump_config() and the user can find the value for `bt_address`.
static char g_own_addr_str[18] = "";
#endif  // USE_BOSCH_EBIKE_LDI_SHARED_IDENTITY

// ---- Stack lifecycle --------------------------------------------------------
static void on_stack_reset(int reason) {
  ESP_LOGW(TAG, "BLE stack reset, reason=%d", reason);
}

static void on_stack_sync() {
  int rc = ble_hs_util_ensure_addr(0);
  if (rc != 0) {
    ESP_LOGE(TAG, "ensure_addr failed: %d", rc);
    return;
  }
#ifdef USE_BOSCH_EBIKE_LDI_SHARED_IDENTITY
  // Log our identity address once so users can copy it into `bt_address`
  // (shared identity). Public address = what the bike bonded with.
  uint8_t own_addr[6];
  if (ble_hs_id_copy_addr(BLE_ADDR_PUBLIC, own_addr, nullptr) == 0) {
    format_addr(own_addr, g_own_addr_str);
    ESP_LOGI(TAG, "Bluetooth address: %s", g_own_addr_str);
  }
#endif
  ble_svc_gap_device_name_set(g_device_name_cache.c_str());
  ble_svc_gap_device_appearance_set(LDI_APPEARANCE_CYCLING);
  // Open the pairing window for ~5 min after EVERY boot (not only when no bond
  // exists). This lets the user (re-)pair or add a bike right after power-up
  // without needing the HA button. When it elapses, loop() switches the bridge
  // to private (non-discoverable, whitelist) advertising so it is no longer
  // visible to other users' Flow apps. A successful connect closes it early.
  g_pairing_until_ms = millis() + PAIRING_WINDOW_MS;
  ESP_LOGI(TAG, "Boot pairing window open for %u min",
           (unsigned) (PAIRING_WINDOW_MS / 60000));
  g_ble_synced = true;  // host is up now; switch/button BLE calls are safe
  start_advertising();
}

static void ble_host_task(void *param) {
  nimble_port_run();
  nimble_port_freertos_deinit();
}

// ---- GAP event handler ------------------------------------------------------
static int gap_event_handler(struct ble_gap_event *event, void *arg) {
  switch (event->type) {
    case BLE_GAP_EVENT_CONNECT: {
      ESP_LOGI(TAG, "GAP CONNECT status=%d conn_handle=%u",
               event->connect.status, event->connect.conn_handle);
      if (event->connect.status == 0) {
#ifdef USE_BOSCH_EBIKE_LDI_SYNC
        // On a bond-resume NimBLE may deliver ENC_CHANGE before this CONNECT
        // (see below): the link is already encrypted then, and the sync reads
        // that (sync_pairing_in_progress). A disconnect resets g_conn, so the
        // same handle here is this link.
        if (g_conn.conn_handle != event->connect.conn_handle) g_conn.encrypted = false;
#else
        g_conn.encrypted = false;
#endif
        g_conn.conn_handle = event->connect.conn_handle;
        // A bike connected -> pairing succeeded; close the discoverable window
        // so we drop to private advertising on the next disconnect.
        g_pairing_until_ms = 0;
        if (g_instance) g_instance->on_connect_state_change(true);

        // Workaround for LDI-001: bike doesn't initiate DLE. We do.
        ble_gap_set_data_len(event->connect.conn_handle, 251, 2120);
      } else {
        // Connection failed – resume advertising.
        start_advertising();
      }
      return 0;
    }
    case BLE_GAP_EVENT_DISCONNECT: {
      ESP_LOGW(TAG, "GAP DISCONNECT reason=0x%02x",
               event->disconnect.reason);
#ifdef USE_BOSCH_EBIKE_LDI_SYNC
      const bool was_encrypted = g_conn.encrypted;
#endif
      g_conn = ConnectionContext{};
      if (g_instance) g_instance->on_connect_state_change(false);
#ifdef USE_BOSCH_EBIKE_LDI_SYNC
      // A link that dropped before it was encrypted may be a pairing that
      // failed half way; see note_pairing_activity().
      if (g_instance && !was_encrypted) g_instance->note_pairing_activity();
#endif
      start_advertising();
      return 0;
    }
    case BLE_GAP_EVENT_ENC_CHANGE: {
      ESP_LOGI(TAG, "Encryption changed status=%d conn_handle=%u",
               event->enc_change.status, event->enc_change.conn_handle);
      if (event->enc_change.status == 0) {
        // A pairing (or a bond-resume) just completed. Only flags the bond sync
        // to look at the store later: no store access from this callback.
#ifdef USE_BOSCH_EBIKE_LDI_SYNC
        if (g_instance) g_instance->note_bonds_changed();
#endif
        // IMPORTANT: use the conn_handle from the event itself, NOT
        // g_conn.conn_handle. On bond-resume reconnects NimBLE delivers
        // ENC_CHANGE before BLE_GAP_EVENT_CONNECT to user-space, so our
        // global state may still hold the previous (NONE) handle. The
        // event handle is always valid.
        uint16_t handle = event->enc_change.conn_handle;
        g_conn.conn_handle = handle;
        g_conn.encrypted = true;
        // Workaround for LDI-001/003: initiate MTU ourselves.
        int rc = ble_gattc_exchange_mtu(handle, on_mtu_exchange, nullptr);
        if (rc != 0) {
          ESP_LOGE(TAG, "exchange_mtu start failed: %d (handle=%u)", rc, handle);
        }
      } else {
        ESP_LOGE(TAG, "Pairing failed; consider clearing bonding on both sides.");
      }
      return 0;
    }
    case BLE_GAP_EVENT_MTU: {
      ESP_LOGI(TAG, "MTU updated channel=%u mtu=%u",
               event->mtu.channel_id, event->mtu.value);
      return 0;
    }
    case BLE_GAP_EVENT_NOTIFY_RX: {
      // The eBike is GATT server – it sends notifications on eb21.
      uint16_t handle = event->notify_rx.attr_handle;
      uint16_t len = OS_MBUF_PKTLEN(event->notify_rx.om);
      uint8_t buf[256];
      uint16_t copy_len = len < sizeof(buf) ? len : sizeof(buf);
      os_mbuf_copydata(event->notify_rx.om, 0, copy_len, buf);
      log_hex("NOTIFY_RX raw", buf, copy_len);
      ESP_LOGI(TAG, "NOTIFY handle=0x%04x len=%u indication=%d",
               handle, len, event->notify_rx.indication);
      if (g_instance) g_instance->on_live_data_notify(buf, copy_len);
      return 0;
    }
    case BLE_GAP_EVENT_REPEAT_PAIRING: {
      // Existing bond – delete and let the bike re-pair.
      struct ble_gap_conn_desc desc;
      if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) {
        ble_store_util_delete_peer(&desc.peer_id_addr);
      }
#ifdef USE_BOSCH_EBIKE_LDI_SYNC
      if (g_instance) {
        g_instance->note_bonds_changed();
        g_instance->note_pairing_activity();
      }
#endif
      return BLE_GAP_REPEAT_PAIRING_RETRY;
    }
    case BLE_GAP_EVENT_PASSKEY_ACTION: {
      // Just-Works LESC – no passkey expected. Confirm if asked.
      struct ble_sm_io pkey = {};
      if (event->passkey.params.action == BLE_SM_IOACT_NUMCMP) {
        pkey.action = BLE_SM_IOACT_NUMCMP;
        pkey.numcmp_accept = 1;
        ble_sm_inject_io(event->passkey.conn_handle, &pkey);
      }
      return 0;
    }
    case BLE_GAP_EVENT_SUBSCRIBE: {
      ESP_LOGD(TAG, "GAP SUBSCRIBE attr=0x%04x reason=%d notify=%d indicate=%d",
               event->subscribe.attr_handle, event->subscribe.reason,
               event->subscribe.cur_notify, event->subscribe.cur_indicate);
      return 0;
    }
    case BLE_GAP_EVENT_DATA_LEN_CHG: {
      ESP_LOGI(TAG, "DLE updated tx_max=%u rx_max=%u",
               event->data_len_chg.max_tx_octets,
               event->data_len_chg.max_rx_octets);
      return 0;
    }
    default:
      ESP_LOGV(TAG, "GAP event type=%d", event->type);
      return 0;
  }
}

// ---- GATT discovery callbacks ----------------------------------------------
static int on_mtu_exchange(uint16_t conn_handle, const struct ble_gatt_error *error,
                           uint16_t mtu, void *arg) {
  if (error != nullptr && error->status != 0) {
    ESP_LOGE(TAG, "MTU exchange failed status=0x%x", error->status);
    return 0;
  }
  ESP_LOGI(TAG, "MTU exchange complete mtu=%u – starting service discovery", mtu);

  ble_uuid128_t svc_uuid;
  svc_uuid.u.type = BLE_UUID_TYPE_128;
  memcpy(svc_uuid.value, LDI_SERVICE_UUID128, 16);
  int rc = ble_gattc_disc_svc_by_uuid(conn_handle, &svc_uuid.u, on_disc_svc, nullptr);
  if (rc != 0) {
    ESP_LOGE(TAG, "disc_svc_by_uuid failed: %d", rc);
  }
  return 0;
}

static int on_disc_svc(uint16_t conn_handle, const struct ble_gatt_error *error,
                       const struct ble_gatt_svc *svc, void *arg) {
  if (error == nullptr) return 0;
  if (error->status == BLE_HS_EDONE) {
    if (g_conn.live_svc_start_handle == 0) {
      ESP_LOGE(TAG, "Service eb20 NOT found on peer. Is the eBike v19+?");
      return 0;
    }
    // Service found – discover its characteristics.
    ble_uuid128_t chr_uuid;
    chr_uuid.u.type = BLE_UUID_TYPE_128;
    memcpy(chr_uuid.value, LDI_LIVE_DATA_CHR_UUID128, 16);
    int rc = ble_gattc_disc_chrs_by_uuid(conn_handle,
                                         g_conn.live_svc_start_handle,
                                         g_conn.live_svc_end_handle,
                                         &chr_uuid.u, on_disc_chr, nullptr);
    if (rc != 0) ESP_LOGE(TAG, "disc_chrs_by_uuid failed: %d", rc);
    return 0;
  }
  if (error->status != 0) {
    ESP_LOGE(TAG, "disc_svc error 0x%x", error->status);
    return 0;
  }
  if (svc != nullptr) {
    g_conn.live_svc_start_handle = svc->start_handle;
    g_conn.live_svc_end_handle = svc->end_handle;
    ESP_LOGI(TAG, "Service eb20 found, handles 0x%04x-0x%04x",
             svc->start_handle, svc->end_handle);
  }
  return 0;
}

static int on_disc_chr(uint16_t conn_handle, const struct ble_gatt_error *error,
                       const struct ble_gatt_chr *chr, void *arg) {
  if (error == nullptr) return 0;
  if (error->status == BLE_HS_EDONE) {
    if (g_conn.live_chr_val_handle == 0) {
      ESP_LOGE(TAG, "Characteristic eb21 NOT found on peer.");
      return 0;
    }
    // Find the CCCD via descriptor discovery.
    int rc = ble_gattc_disc_all_dscs(conn_handle,
                                     g_conn.live_chr_val_handle,
                                     g_conn.live_chr_end_handle,
                                     on_disc_dsc, nullptr);
    if (rc != 0) ESP_LOGE(TAG, "disc_all_dscs failed: %d", rc);
    return 0;
  }
  if (error->status != 0) {
    ESP_LOGE(TAG, "disc_chr error 0x%x", error->status);
    return 0;
  }
  if (chr != nullptr) {
    g_conn.live_chr_val_handle = chr->val_handle;
    g_conn.live_chr_end_handle = g_conn.live_svc_end_handle;
    ESP_LOGI(TAG, "Char eb21 found val_handle=0x%04x props=0x%02x",
             chr->val_handle, chr->properties);
  }
  return 0;
}

static int on_disc_dsc(uint16_t conn_handle, const struct ble_gatt_error *error,
                       uint16_t chr_val_handle,
                       const struct ble_gatt_dsc *dsc, void *arg) {
  if (error == nullptr) return 0;
  if (error->status == BLE_HS_EDONE) return 0;
  if (error->status != 0) {
    ESP_LOGE(TAG, "disc_dsc error 0x%x", error->status);
    return 0;
  }
  // CCCD has UUID 0x2902.
  if (dsc != nullptr && dsc->uuid.u.type == BLE_UUID_TYPE_16 &&
      dsc->uuid.u16.value == 0x2902) {
    ESP_LOGI(TAG, "CCCD at handle 0x%04x – enabling notifications", dsc->handle);
    uint8_t value[2] = {0x01, 0x00};  // notifications
    int rc = ble_gattc_write_flat(conn_handle, dsc->handle, value, sizeof(value),
                                  on_cccd_write, nullptr);
    if (rc != 0) ESP_LOGE(TAG, "CCCD write start failed: %d", rc);
  }
  return 0;
}

static int on_cccd_write(uint16_t conn_handle, const struct ble_gatt_error *error,
                         struct ble_gatt_attr *attr, void *arg) {
  if (error != nullptr && error->status != 0) {
    ESP_LOGE(TAG, "CCCD write failed status=0x%x", error->status);
    return 0;
  }
  ESP_LOGI(TAG, "CCCD written – issuing initial read for full snapshot");

  // Per Spec §2.2.3.2 a Read returns the latest values of ALL available
  // LiveData fields. Notifications only carry changed fields, so without
  // this read we'd never see steady-state values like battery_soc or speed=0.
  if (g_conn.live_chr_val_handle != 0) {
    int rc = ble_gattc_read(conn_handle, g_conn.live_chr_val_handle,
                            on_chr_read, nullptr);
    if (rc != 0) {
      ESP_LOGE(TAG, "ble_gattc_read failed: %d", rc);
    }
  }
  return 0;
}

static int on_chr_read(uint16_t conn_handle, const struct ble_gatt_error *error,
                       struct ble_gatt_attr *attr, void *arg) {
  if (error != nullptr && error->status != 0) {
    ESP_LOGE(TAG, "Initial read failed status=0x%x", error->status);
    return 0;
  }
  if (attr == nullptr || attr->om == nullptr) {
    ESP_LOGW(TAG, "Initial read returned no payload");
    return 0;
  }
  uint16_t len = OS_MBUF_PKTLEN(attr->om);
  uint8_t buf[256];
  uint16_t copy_len = len < sizeof(buf) ? len : sizeof(buf);
  os_mbuf_copydata(attr->om, 0, copy_len, buf);
  log_hex("INITIAL_READ raw", buf, copy_len);
  ESP_LOGI(TAG, "Initial read got %u bytes – parsing as full snapshot", len);
  if (g_instance) g_instance->on_live_data_notify(buf, copy_len);

  // One-time diagnostic: enumerate ALL GATT services + characteristics so any
  // undocumented surface beyond eb20/eb21 shows up in the log (issue #42). Runs
  // once per boot, here (after the live-data path is up), so it never competes
  // with the connect/discovery/read procedures above. Read-only.
  if (!g_diag_scan_done) {
    ESP_LOGI(TAG, "Running one-time full GATT scan (diagnostic, issue #42)");
    int rc = ble_gattc_disc_all_svcs(conn_handle, on_diag_svc, nullptr);
    if (rc == 0) {
      g_diag_scan_done = true;
    } else {
      ESP_LOGW(TAG, "diag disc_all_svcs start failed: %d (will retry on reconnect)", rc);
    }
  }
  return 0;
}

static int on_diag_svc(uint16_t conn_handle, const struct ble_gatt_error *error,
                       const struct ble_gatt_svc *svc, void *arg) {
  if (error == nullptr) return 0;
  if (error->status == BLE_HS_EDONE) {
    // All services listed; now enumerate every characteristic on the device.
    int rc = ble_gattc_disc_all_chrs(conn_handle, 0x0001, 0xffff, on_diag_chr, nullptr);
    if (rc != 0) ESP_LOGW(TAG, "diag disc_all_chrs start failed: %d", rc);
    return 0;
  }
  if (error->status != 0) {
    ESP_LOGW(TAG, "diag disc_all_svcs error 0x%x", error->status);
    return 0;
  }
  if (svc != nullptr) {
    char buf[BLE_UUID_STR_LEN];
    ble_uuid_to_str(&svc->uuid.u, buf);
    ESP_LOGI(TAG, "GATT scan: service %s handles 0x%04x-0x%04x",
             buf, svc->start_handle, svc->end_handle);
  }
  return 0;
}

static int on_diag_chr(uint16_t conn_handle, const struct ble_gatt_error *error,
                       const struct ble_gatt_chr *chr, void *arg) {
  if (error == nullptr) return 0;
  if (error->status == BLE_HS_EDONE) {
    ESP_LOGI(TAG, "GATT scan complete");
    return 0;
  }
  if (error->status != 0) {
    ESP_LOGW(TAG, "diag disc_all_chrs error 0x%x", error->status);
    return 0;
  }
  if (chr != nullptr) {
    char buf[BLE_UUID_STR_LEN];
    ble_uuid_to_str(&chr->uuid.u, buf);
    ESP_LOGI(TAG, "GATT scan: characteristic %s def=0x%04x val=0x%04x props=0x%02x",
             buf, chr->def_handle, chr->val_handle, chr->properties);
  }
  return 0;
}

// ---- ESPHome Component lifecycle -------------------------------------------
#ifdef USE_BOSCH_EBIKE_LDI_SYNC
// The bond sync syncs at most MAX_RECORDS bonds in one datagram.
#if MYNEWT_VAL(BLE_STORE_MAX_BONDS) > 4
#error "Bond sync carries at most 4 bonds: set CONFIG_BT_NIMBLE_MAX_BONDS to 4 or less"
#endif

// While the bond sync writes a bond (g_sync_write_task is its task), a full
// store must not evict the oldest bond to make room; see sync_write(). Every
// other store overflow, including the ones during a pairing on the host task,
// gets the stack's default handling as before. NimBLE calls this in the task of
// the failing write, so the task handle tells the two apart without a flag that
// another task could see.
static TaskHandle_t g_sync_write_task = nullptr;
static int sync_store_status_cb(struct ble_store_status_event *event, void *arg) {
  if (event->event_code == BLE_STORE_EVENT_OVERFLOW && g_sync_write_task != nullptr &&
      g_sync_write_task == xTaskGetCurrentTaskHandle())
    return BLE_HS_EREJECT;
  return ble_store_util_status_rr(event, arg);
}
#endif

void BoschEbikeLdi::setup() {
  g_instance = this;
  g_device_name_cache = this->device_name_;

  ESP_LOGI(TAG, "Initializing Bosch eBike LDI bridge (v0.1)");

#ifdef USE_BOSCH_EBIKE_LDI_SHARED_IDENTITY
  // Shared identity: the controller reads its address through
  // esp_read_mac(ESP_MAC_BT) while nimble_port_init() brings it up, so the
  // override has to be in place before that call.
  if (this->has_shared_bt_address_) {
    esp_err_t mac_err = esp_iface_mac_addr_set(this->shared_bt_address_, ESP_MAC_BT);
    if (mac_err != ESP_OK) {
      ESP_LOGE(TAG, "Shared identity: setting the Bluetooth address failed: %d", mac_err);
      this->mark_failed();
      return;
    }
  }
#endif

  // NVS is already initialized by ESPHome before our setup() runs.
  esp_err_t ret = nimble_port_init();
  if (ret != ESP_OK) {
    ESP_LOGE(TAG, "nimble_port_init failed: %d", ret);
    this->mark_failed();
    return;
  }

  ble_hs_cfg.reset_cb = on_stack_reset;
  ble_hs_cfg.sync_cb = on_stack_sync;
  ble_hs_cfg.sm_io_cap = BLE_HS_IO_NO_INPUT_OUTPUT;
  ble_hs_cfg.sm_bonding = 1;
  ble_hs_cfg.sm_sc = 1;
  ble_hs_cfg.sm_mitm = 0;
  ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
  ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
#ifdef USE_BOSCH_EBIKE_LDI_SYNC
  ble_hs_cfg.store_status_cb = sync_store_status_cb;
#else
  ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
#endif

  ble_svc_gap_init();
  ble_svc_gatt_init();
  ble_store_config_init();  // NVS-backed bond store

#ifdef USE_BOSCH_EBIKE_LDI_SHARED_IDENTITY
  // Shared identity: bonds must be in the store before the host task starts,
  // because the host restores the peers' IRKs into the controller's resolving
  // list during sync. Bonds written later would not resolve the bike's private
  // address until the next reboot.
  //
  // With bond sync on and a clock above 0, the bridge has synced or had a
  // local change, so the store (not the YAML) is the truth: importing the old
  // `bonds:` string again would resurrect a bond that was removed meanwhile.
  // The first boot (generation 0) seeds from `bonds:` as before. Whether or not
  // the import runs, the sync is told what `bonds:` holds: a bond equal to it is
  // the starting point, never a pairing (add_sync_seeds_()), also when a
  // firmware without `sync:` refilled the store from `bonds:` in between.
#ifdef USE_BOSCH_EBIKE_LDI_SYNC
  this->sync_.set_host(this);
  if (this->sync_.begin()) this->add_sync_seeds_();
  if (this->sync_.enabled() && this->sync_.clock() > 0) {
    if (this->shared_bonds_ != nullptr)
      ESP_LOGI(TAG, "Shared identity: not importing bonds, bond sync is at clock %u",
               (unsigned) this->sync_.clock());
  } else {
    this->import_shared_bonds_();
  }
#else
  this->import_shared_bonds_();
#endif
#endif  // USE_BOSCH_EBIKE_LDI_SHARED_IDENTITY

  nimble_port_freertos_init(ble_host_task);
}

void BoschEbikeLdi::loop() {
#ifdef USE_BOSCH_EBIKE_LDI_SYNC
  this->sync_.loop();
#endif
  if (this->connection_dirty_) {
    this->connection_dirty_ = false;
    bool s = this->pending_connected_state_;
    if (s != this->last_published_connected_) {
      this->last_published_connected_ = s;
      if (this->connected_sensor_ != nullptr) {
        this->connected_sensor_->publish_state(s);
      }
      ESP_LOGI(TAG, "Connection state -> %s", s ? "connected" : "disconnected");
    }
  }
  if (this->data_dirty_) {
    this->data_dirty_ = false;
    this->publish_decoded_();
  }

  // Pairing window auto-expiry: once it lapses and we are not connected, drop
  // back to private (non-discoverable, whitelist) advertising so the bridge
  // stops being visible to other users' Flow apps.
  if (g_pairing_until_ms != 0 && (int32_t) (g_pairing_until_ms - millis()) <= 0) {
    g_pairing_until_ms = 0;
    if (!this->last_published_connected_) {
      ESP_LOGI(TAG, "Pairing window expired -> private reconnect advertising");
      ble_gap_adv_stop();
      start_advertising();
    }
  }

  // Advertising watchdog - see its declaration above for the full rationale.
  if (g_ble_synced && !this->last_published_connected_) {
    uint32_t now = millis();
    if (now - g_last_adv_watchdog_ms >= ADV_WATCHDOG_INTERVAL_MS) {
      g_last_adv_watchdog_ms = now;
      const bool pairing = pairing_window_open();
      bool should_advertise = pairing || (g_adv_enabled && bonded_peer_count() > 0);
      if (should_advertise && !ble_gap_adv_active()) {
        ESP_LOGW(TAG, "Advertising watchdog: expected to be advertising but was not - restarting");
        start_advertising();
      } else if (should_advertise && !pairing &&
                 now - g_last_adv_rearm_ms >= ADV_REARM_INTERVAL_MS) {
        // Advertising claims to be active but nothing has connected for a
        // long time. Force the same stop+start the manual switch performs,
        // which also refreshes the bond whitelist. Skipped while a pairing
        // window is open so an in-progress pairing is never interrupted.
        ESP_LOGI(TAG, "Advertising re-arm: still disconnected after %u min - restarting advertising",
                 (unsigned) (ADV_REARM_INTERVAL_MS / 60000));
        ble_gap_adv_stop();
        start_advertising();
      }
    }
  }
}

void BoschEbikeLdi::publish_decoded_() {
  // Convert raw scales into HA-friendly units. Each sensor publishes
  // unconditionally (ESPHome itself dedupes on equal values).
  if (this->latest_.speed_present && this->speed_sensor_) {
    this->speed_sensor_->publish_state(this->latest_.speed_raw / 100.0f);
  }
  if (this->latest_.cadence_present && this->cadence_sensor_) {
    this->cadence_sensor_->publish_state(this->latest_.cadence);
  }
  if (this->latest_.rider_power_present && this->rider_power_sensor_) {
    this->rider_power_sensor_->publish_state(this->latest_.rider_power);
  }
  if (this->latest_.ambient_brightness_present && this->ambient_brightness_sensor_) {
    this->ambient_brightness_sensor_->publish_state(this->latest_.ambient_brightness_raw / 1000.0f);
  }
  if (this->latest_.battery_soc_present && this->battery_soc_sensor_) {
    this->battery_soc_sensor_->publish_state(this->latest_.battery_soc);
  }
  if (this->latest_.odometer_present && this->odometer_sensor_) {
    // publish in km (one decimal will be obvious in HA)
    this->odometer_sensor_->publish_state(this->latest_.odometer / 1000.0f);
  }

  if (this->latest_.bike_light_present && this->light_sensor_) {
    // 1 = OFF, 2 = ON, 0 = INVALID -> treat invalid as off
    this->light_sensor_->publish_state(this->latest_.bike_light == 2);
  }
  if (this->latest_.system_locked_present && this->system_locked_sensor_) {
    // HA device_class=lock: ON=unlocked, OFF=locked. We invert here so
    // the user sees "Abgeschlossen" when the bike is actually locked.
    this->system_locked_sensor_->publish_state(!this->latest_.system_locked);
  }
  if (this->latest_.charger_connected_present && this->charger_connected_sensor_) {
    this->charger_connected_sensor_->publish_state(this->latest_.charger_connected);
  }
  if (this->latest_.light_reserve_present && this->light_reserve_sensor_) {
    this->light_reserve_sensor_->publish_state(this->latest_.light_reserve);
  }
  if (this->latest_.diagnosis_active_present && this->diagnosis_active_sensor_) {
    this->diagnosis_active_sensor_->publish_state(this->latest_.diagnosis_active);
  }
  if (this->latest_.bike_not_driving_present && this->bike_in_motion_sensor_) {
    // Spec field is "bike_not_driving" – we expose the inverse, "in motion"
    this->bike_in_motion_sensor_->publish_state(!this->latest_.bike_not_driving);
  }
}

void BoschEbikeLdi::dump_config() {
  ESP_LOGCONFIG(TAG, "Bosch eBike LDI Bridge:");
  ESP_LOGCONFIG(TAG, "  Device name: %s", this->device_name_.c_str());
  ESP_LOGCONFIG(TAG, "  Service UUID: 0000eb20-eaa2-11e9-81b4-2a2ae2dbcce4");
  ESP_LOGCONFIG(TAG, "  Live Data Char: 0000eb21-eaa2-11e9-81b4-2a2ae2dbcce4");
  ESP_LOGCONFIG(TAG, "  Appearance: 0x0480 (Cycling)");
#ifdef USE_BOSCH_EBIKE_LDI_SHARED_IDENTITY
  if (g_own_addr_str[0] != '\0') ESP_LOGCONFIG(TAG, "  Bluetooth address: %s", g_own_addr_str);
  if (this->has_shared_bt_address_ || this->shared_bonds_ != nullptr) {
    char addr[18] = "not set";
    if (this->has_shared_bt_address_) {
      const uint8_t *m = this->shared_bt_address_;  // display order
      std::snprintf(addr, sizeof addr, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2],
                    m[3], m[4], m[5]);
    }
    int n_bonds = 0;
    for (const char *p = this->shared_bonds_; p != nullptr && *p != '\0'; p++) {
      if (*p == ';') n_bonds++;
    }
    ESP_LOGCONFIG(TAG, "  Shared identity: address %s, %d bond(s) configured", addr, n_bonds);
    // Self-check: the controller should report the address we asked for. It is
    // not known yet if the host has not synced by the first dump.
    if (this->has_shared_bt_address_ && g_own_addr_str[0] != '\0' &&
        std::strcmp(addr, g_own_addr_str) != 0) {
      ESP_LOGW(TAG, "  Controller address %s differs from configured bt_address %s", g_own_addr_str, addr);
    }
  }
#endif
  ESP_LOGCONFIG(TAG, "  Status: v0.6 – advertising watchdog (issue #59)");
#ifdef USE_BOSCH_EBIKE_LDI_SYNC
  this->sync_.dump_config();
#endif
}

float BoschEbikeLdi::get_setup_priority() const {
  return setup_priority::AFTER_WIFI;
}

void BoschEbikeLdi::on_connect_state_change(bool connected) {
  this->pending_connected_state_ = connected;
  this->connection_dirty_ = true;
  if (!connected) {
    // Reset "present" flags so stale values don't get re-published on reconnect.
    this->latest_ = LiveData{};
  }
}

void BoschEbikeLdi::on_live_data_notify(const uint8_t *data, size_t len) {
  LiveData snapshot;
  if (!decode_live_data(data, len, snapshot)) {
    ESP_LOGW(TAG, "Protobuf decode failed (len=%u)", (unsigned) len);
    return;
  }

  // Merge into latest_: only overwrite fields that were actually present
  // in this notification (per Spec §2.2.4.3).
  if (snapshot.speed_present)              { latest_.speed_present = true;              latest_.speed_raw = snapshot.speed_raw; }
  if (snapshot.cadence_present)            { latest_.cadence_present = true;            latest_.cadence = snapshot.cadence; }
  if (snapshot.rider_power_present)        { latest_.rider_power_present = true;        latest_.rider_power = snapshot.rider_power; }
  if (snapshot.ambient_brightness_present) { latest_.ambient_brightness_present = true; latest_.ambient_brightness_raw = snapshot.ambient_brightness_raw; }
  if (snapshot.battery_soc_present)        { latest_.battery_soc_present = true;        latest_.battery_soc = snapshot.battery_soc; }
  if (snapshot.time_present)               { latest_.time_present = true;               latest_.time = snapshot.time; }
  if (snapshot.odometer_present)           { latest_.odometer_present = true;           latest_.odometer = snapshot.odometer; }
  if (snapshot.bike_light_present)         { latest_.bike_light_present = true;         latest_.bike_light = snapshot.bike_light; }
  if (snapshot.system_locked_present)      { latest_.system_locked_present = true;      latest_.system_locked = snapshot.system_locked; }
  if (snapshot.charger_connected_present)  { latest_.charger_connected_present = true;  latest_.charger_connected = snapshot.charger_connected; }
  if (snapshot.light_reserve_present)      { latest_.light_reserve_present = true;      latest_.light_reserve = snapshot.light_reserve; }
  if (snapshot.diagnosis_active_present)   { latest_.diagnosis_active_present = true;   latest_.diagnosis_active = snapshot.diagnosis_active; }
  if (snapshot.bike_not_driving_present)   { latest_.bike_not_driving_present = true;   latest_.bike_not_driving = snapshot.bike_not_driving; }

  this->data_dirty_ = true;
}

void BoschEbikeLdi::clear_bonding() {
  ESP_LOGW(TAG, "Clearing all bonded peers from NVS");
  ble_store_clear();
#ifdef USE_BOSCH_EBIKE_LDI_SYNC
  ESP_LOGW(TAG, "Bond sync is on: clearing the bonds here clears them on all synced bridges");
  this->sync_.note_deleted_all();
#endif
}

#ifdef USE_BOSCH_EBIKE_LDI_SHARED_IDENTITY
void BoschEbikeLdi::import_shared_bonds_() {
  if (this->shared_bonds_ == nullptr) return;
  if (ble_hs_cfg.store_read_cb == nullptr || ble_hs_cfg.store_write_cb == nullptr ||
      ble_hs_cfg.store_delete_cb == nullptr) {
    ESP_LOGE(TAG, "Shared identity: bond store not initialized, nothing imported");
    return;
  }
  std::vector<SharedBond> bonds;
  if (!parse_shared_bonds(this->shared_bonds_, bonds, false)) {
    ESP_LOGE(TAG, "Shared identity: bonds not imported (fix the string, e.g. re-export it)");
    return;
  }
  // Remember which blob was imported last. A new blob (new export deployed) wins
  // over local records; the same blob as last boot only fills in what is
  // missing, so a later local re-pairing is not silently undone at every boot.
  const uint32_t blob_hash = fnv1_hash(std::string(this->shared_bonds_));
  this->bonds_hash_pref_ = global_preferences->make_preference<uint32_t>(
      fnv1_hash(std::string("PREFKEY_shared_bonds_hash")));
  uint32_t last_hash = 0;
  const bool same_blob = this->bonds_hash_pref_.load(&last_hash) && last_hash == blob_hash;
  const bool yaml_wins = !same_blob;
  int imported = 0, written = 0;
  bool retry = false;
  for (const SharedBond &b : bonds) {
    const ImportResult r = import_one_bond(b, yaml_wins);
    if (r == IMPORT_NO_ROOM || r == IMPORT_FAILED) {
      if (r == IMPORT_FAILED) retry = true;
      continue;
    }
    if (r == IMPORT_WRITTEN) written++;
    imported++;
    // No slot handling here: this bridge serves one bike at a time. A blob
    // exported from a two-bike bridge is imported in full (the bond store holds
    // several); the slot number is only carried for the dual component.
  }
  // A new blob that could not be written is new again at the next boot, so it is
  // retried with "YAML wins". A full store is not a reason to do that: the bond
  // may never fit, and treating the blob as new at every boot would undo each
  // later local re-pairing. The same-blob boot adds the missing bond by itself
  // once there is room.
  if (!retry && !same_blob) this->bonds_hash_pref_.save(&blob_hash);
  ESP_LOGI(TAG, "Shared identity: imported %d bond(s), %d written", imported, written);
}

void BoschEbikeLdi::export_bonds() {
  if (!g_ble_synced) {
    ESP_LOGW(TAG, "Export bonds: Bluetooth host not ready yet, try again in a moment");
    return;
  }
  struct Ctx {
    std::string text;
    int count;
  } ctx{"v1", 0};
  ble_store_iterate(
      BLE_STORE_OBJ_TYPE_PEER_SEC,
      [](int, union ble_store_value *val, void *cookie) -> int {
        Ctx *c = static_cast<Ctx *>(cookie);
        const struct ble_store_value_sec &peer = val->sec;
        // This component has a single bike, so every bond is slot 0 (the
        // slot only matters when the blob is imported by the dual component).
        const int slot = 0;
        union ble_store_key key;
        union ble_store_value our;
        std::memset(&key, 0, sizeof key);
        std::memset(&our, 0, sizeof our);
        key.sec.peer_addr = peer.peer_addr;
        if (ble_store_read_our_sec(&key.sec, &our.sec) != 0) {
          ESP_LOGW(TAG, "Export bonds: a bond has no own-key record, skipping");
          return 0;
        }
        uint8_t blob[SEC_BLOB_LEN];
        c->text += ';';
        c->text += (char) ('0' + slot);
        c->text += ':';
        sec_to_blob(peer, blob);
        hex_encode(blob, SEC_BLOB_LEN, c->text);
        c->text += ':';
        sec_to_blob(our.sec, blob);
        hex_encode(blob, SEC_BLOB_LEN, c->text);
        c->count++;
        return 0;
      },
      &ctx);
  if (ctx.count == 0) {
    ESP_LOGW(TAG, "Export bonds: no bond to export (pair a bike on this bridge first)");
    return;
  }
  // Both lines are WARN so `logger: level: WARN` still shows the export.
  ESP_LOGW(TAG, "The next line contains the bond keys of %d bike(s): treat it like a password, "
                "do not post it. If it is cut off, set logger: tx_buffer_size: %u or more.",
           ctx.count, (unsigned) (ctx.text.size() + 128));
  ESP_LOGW(TAG, "SHARED_BONDS: %s", ctx.text.c_str());
}

#ifdef USE_BOSCH_EBIKE_LDI_SYNC
void BoschEbikeLdi::add_sync_seeds_() {
  std::vector<SharedBond> bonds;
  if (this->shared_bonds_ == nullptr || !parse_shared_bonds(this->shared_bonds_, bonds, false)) return;
  for (const SharedBond &b : bonds) {
    uint8_t peer[SEC_BLOB_LEN], our[SEC_BLOB_LEN];
    sec_to_blob(b.peer, peer);
    sec_to_blob(b.our, our);
    this->sync_.add_seed(peer, our);
  }
}
#endif

#endif  // USE_BOSCH_EBIKE_LDI_SHARED_IDENTITY

#ifdef USE_BOSCH_EBIKE_LDI_SYNC
// ---- Bond sync: the store side ----------------------------------------------
// Everything below runs on the ESPHome main loop task, from BondSync::loop().
//
// Thread safety against the NimBLE host task: the public store API
// (ble_store_read/write/delete, ble_store_iterate, ble_store_util_count,
// ble_store_util_delete_peer, ble_gap_conn_find_by_addr) takes ble_hs_lock()
// itself, so it can be called from any task, and clear_bonding() above already
// does. Writing a peer record and deleting a peer also update the controller's
// resolving list; with controller-based privacy (the default here,
// CONFIG_BT_NIMBLE_HOST_BASED_PRIVACY off) that preempts advertising and
// scanning (ble_gap_preempt) and waits for the controller's HCI answer. That
// blocks the calling task until the host task has processed the answer, which
// is why these calls must never run in a NimBLE callback but are fine here.
// Nothing below touches the store except through that API (the raw store
// callbacks used by the boot import are not used here: the host task runs now).

bool BoschEbikeLdi::sync_ready() { return g_ble_synced; }

bool BoschEbikeLdi::collect_bonds_(std::vector<bond_sync::LocalBike> &out) {
  out.clear();
  int rc = ble_store_iterate(
      BLE_STORE_OBJ_TYPE_PEER_SEC,
      [](int, union ble_store_value *val, void *cookie) -> int {
        auto *list = static_cast<std::vector<bond_sync::LocalBike> *>(cookie);
        const struct ble_store_value_sec &peer = val->sec;
        union ble_store_key key;
        union ble_store_value our;
        std::memset(&key, 0, sizeof key);
        std::memset(&our, 0, sizeof our);
        key.sec.peer_addr = peer.peer_addr;
        if (ble_store_read_our_sec(&key.sec, &our.sec) != 0) return 0;
        bond_sync::LocalBike b;
        // One bike per bridge here: every bond is slot 0, as in export_bonds().
        b.slot = 0;
        sec_to_blob(peer, b.peer);
        sec_to_blob(our.sec, b.our);
        std::memcpy(b.addr, b.peer, bond_sync::ADDR_LEN);
        list->push_back(b);
        return 0;
      },
      &out);
  return rc == 0;
}

bool BoschEbikeLdi::sync_collect(std::vector<bond_sync::LocalBike> &out) {
  if (!g_ble_synced) return false;
  return this->collect_bonds_(out);
}

static ble_addr_t wire_addr(const uint8_t *addr7) {
  ble_addr_t a;
  a.type = addr7[0];
  std::memcpy(a.val, addr7 + 1, 6);
  return a;
}

// Is the bike connected right now? NimBLE knows the link by the bike's address
// (ble_gap_conn_find_by_addr resolves an identity address to the connection);
// g_conn covers a link that is still being set up.
bool BoschEbikeLdi::bike_connected_(const uint8_t *addr7) {
  ble_addr_t a = wire_addr(addr7);
  struct ble_gap_conn_desc desc;
  return ble_gap_conn_find_by_addr(&a, &desc) == 0 || g_conn.conn_handle != BLE_HS_CONN_HANDLE_NONE;
}

static bool sync_entry(const bond_sync::Entry &e, SharedBond &b);

// Can this entry be written? Everything that may say no is decided here, before
// the bond sync saves its marker and touches the store (see sync_write()).
//
// A bike that is connected right now keeps its bond until it disconnects:
// rewriting or deleting a bond under a live encrypted link would drop it
// mid-ride. Only that bike waits; the others are merged at once.
bond_sync::ApplyResult BoschEbikeLdi::sync_check_write(const bond_sync::Entry &e) {
  using bond_sync::ApplyResult;
  if (!g_ble_synced) return ApplyResult::DEFERRED;
  SharedBond b;
  if (!sync_entry(e, b)) return ApplyResult::INVALID;
  const SecState our_state = store_sec_state(BLE_STORE_OBJ_TYPE_OUR_SEC, b.our, true);
  const SecState peer_state = store_sec_state(BLE_STORE_OBJ_TYPE_PEER_SEC, b.peer, true);
  if (our_state == SEC_EQUAL && peer_state == SEC_EQUAL) return ApplyResult::APPLIED;
  if (this->bike_connected_(e.meta.addr)) return ApplyResult::DEFERRED;
  // Never let NimBLE make room by itself. A write into a full store runs the
  // overflow handler, whose default (ble_store_util_status_rr) deletes the
  // OLDEST bond, and that can be a bike that works fine. So the counts are
  // checked first (our_sec and peer_sec each have their own limit), and the
  // overflow handler refuses while this task is writing (see
  // sync_store_status_cb). An eviction the stack does on its own during a
  // pairing is not a deletion: that bond stays on the other bridges, and is not
  // written back here while the store is full.
#if MYNEWT_VAL(BLE_STORE_MAX_BONDS) > 0
  int n_our = 0, n_peer = 0;
  if (ble_store_util_count(BLE_STORE_OBJ_TYPE_OUR_SEC, &n_our) != 0 ||
      ble_store_util_count(BLE_STORE_OBJ_TYPE_PEER_SEC, &n_peer) != 0)
    return ApplyResult::FAILED;
  if ((our_state == SEC_MISSING && n_our >= MYNEWT_VAL(BLE_STORE_MAX_BONDS)) ||
      (peer_state == SEC_MISSING && n_peer >= MYNEWT_VAL(BLE_STORE_MAX_BONDS))) {
    return ApplyResult::STORE_FULL;  // the core says so, at most once a minute
  }
#endif
  return ApplyResult::WRITE;
}

// Parses and checks the records of an entry like the boot import does
// (blob_to_sec).
static bool sync_entry(const bond_sync::Entry &e, SharedBond &b) {
  b.slot = e.meta.slot;
  return blob_to_sec(e.peer, b.peer) && blob_to_sec(e.our, b.our) && ble_addr_cmp(&b.peer.peer_addr, &b.our.peer_addr) == 0 &&
         std::memcmp(e.meta.addr, e.peer, bond_sync::ADDR_LEN) == 0;
}

// Writes the records of an entry that sync_check_write() let through.
bond_sync::ApplyResult BoschEbikeLdi::sync_write(const bond_sync::Entry &e) {
  using bond_sync::ApplyResult;
  SharedBond b;
  if (!g_ble_synced || !sync_entry(e, b)) return ApplyResult::FAILED;
  const SecState our_state = store_sec_state(BLE_STORE_OBJ_TYPE_OUR_SEC, b.our, true);
  const SecState peer_state = store_sec_state(BLE_STORE_OBJ_TYPE_PEER_SEC, b.peer, true);
  // our_sec first, as in the boot import. The public write functions also put
  // the peer's IRK into the controller's resolving list (the controller is up
  // now), which the boot import has to leave to the host's own restore.
  // The previous own record, to put back if the peer record cannot be written:
  // an own record of the new keys next to a peer record of the old ones would be
  // a bond that never works.
  struct ble_store_value_sec prev_our;
  bool have_prev = false;
  if (our_state == SEC_DIFFERS) {
    struct ble_store_key_sec k;
    std::memset(&k, 0, sizeof k);
    k.peer_addr = b.our.peer_addr;
    have_prev = ble_store_read_our_sec(&k, &prev_our) == 0;
  }
  g_sync_write_task = xTaskGetCurrentTaskHandle();
  int rc = 0;
  bool wrote_our = false;
  if (our_state != SEC_EQUAL) {
    rc = ble_store_write_our_sec(&b.our);
    wrote_our = rc == 0;
  }
  if (rc == 0 && peer_state != SEC_EQUAL) rc = ble_store_write_peer_sec(&b.peer);
  g_sync_write_task = nullptr;
  if (rc != 0) {
    ESP_LOGW(TAG, "Bond sync: writing a bond failed rc=%d", rc);
    // No half bond: an our_sec this call created, without its peer_sec, would
    // use up a store entry and be seen as a bond of its own; one it replaced
    // goes back to what it was.
    if (wrote_our && our_state == SEC_MISSING) {
      union ble_store_key key;
      std::memset(&key, 0, sizeof key);
      key.sec.peer_addr = b.our.peer_addr;
      ble_store_delete(BLE_STORE_OBJ_TYPE_OUR_SEC, &key);
    } else if (wrote_our && have_prev) {
      if (ble_store_write_our_sec(&prev_our) != 0)
        ESP_LOGW(TAG, "Bond sync: could not restore the previous own record after a failed write");
    }
    return ApplyResult::FAILED;
  }
  this->sync_changed_ = true;
  return ApplyResult::APPLIED;
}

bond_sync::ApplyResult BoschEbikeLdi::sync_remove(const uint8_t *addr7) {
  using bond_sync::ApplyResult;
  if (!g_ble_synced) return ApplyResult::DEFERRED;
  ble_addr_t addr = wire_addr(addr7);
  struct ble_store_value_sec probe;
  std::memset(&probe, 0, sizeof probe);
  probe.peer_addr = addr;
  if (store_sec_state(BLE_STORE_OBJ_TYPE_OUR_SEC, probe, true) != SEC_MISSING ||
      store_sec_state(BLE_STORE_OBJ_TYPE_PEER_SEC, probe, true) != SEC_MISSING) {
    if (this->bike_connected_(addr7)) return ApplyResult::DEFERRED;
    int rc = ble_store_util_delete_peer(&addr);
    if (rc != 0) {
      ESP_LOGW(TAG, "Bond sync: deleting a bond failed rc=%d", rc);
      return ApplyResult::FAILED;
    }
    this->sync_changed_ = true;
  }
  return ApplyResult::APPLIED;
}

int BoschEbikeLdi::sync_slots() { return 1; }

bond_sync::ApplyResult BoschEbikeLdi::sync_assign_slots(const std::vector<bond_sync::SlotAssign> &) {
  return bond_sync::ApplyResult::APPLIED;  // one bike, no slots
}

bool BoschEbikeLdi::sync_pairing_in_progress() {
  return g_conn.conn_handle != BLE_HS_CONN_HANDLE_NONE && !g_conn.encrypted;
}

void BoschEbikeLdi::sync_done() {
  if (!this->sync_changed_) return;
  this->sync_changed_ = false;
  ESP_LOGI(TAG, "Bond sync: bond store updated");
  // The whitelist is built from the store when advertising starts, so
  // advertising has to restart for the new set to take effect. Not while the
  // bike is connected: nothing is advertising, and the next disconnect starts
  // it again with the new whitelist. A pairing window stays as it is,
  // start_advertising() reads it.
  if (!this->last_published_connected_) {
    ble_gap_adv_stop();
    start_advertising();
  }
}
#endif  // USE_BOSCH_EBIKE_LDI_SYNC

void BoschEbikeLdi::start_pairing() {
  g_pairing_until_ms = millis() + PAIRING_WINDOW_MS;
  ESP_LOGI(TAG, "Pairing window opened for %u min - discoverable for Flow app",
           (unsigned) (PAIRING_WINDOW_MS / 60000));
  // Re-advertise in pairing mode now (drop any private advertising first).
  // Only touch GAP once the stack is up; before sync on_stack_sync() handles it.
  if (g_ble_synced) {
    ble_gap_adv_stop();
    start_advertising();
  }
}

bool BoschEbikeLdi::is_pairing() { return pairing_window_open(); }

void BoschEbikeLdi::set_advertising_enabled(bool enabled) {
  g_adv_enabled = enabled;
  ESP_LOGI(TAG, "Advertising master switch -> %s", enabled ? "ON" : "OFF");
  // Re-evaluate immediately (no effect while connected; advertising is off
  // during a connection and the new state applies on the next disconnect).
  // Guard on g_ble_synced: the HA switch restores its persisted state during
  // early boot, before the NimBLE stack is up — calling GAP/the bond store then
  // crashes (Issue #41). on_stack_sync() applies the current g_adv_enabled.
  if (g_ble_synced && !this->last_published_connected_) {
    ble_gap_adv_stop();
    start_advertising();
  }
}

bool BoschEbikeLdi::advertising_enabled() { return g_adv_enabled; }

}  // namespace bosch_ebike_ldi
}  // namespace esphome

#endif  // USE_ESP32
