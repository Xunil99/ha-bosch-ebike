#ifdef USE_ESP32

#include "bosch_ebike_ldi_dual.h"
#if defined(USE_BOSCH_EBIKE_LDI_DUAL_SYNC) && !defined(USE_BOSCH_EBIKE_LDI_DUAL_SHARED_IDENTITY)
// codegen emits _SYNC only together with _SHARED_IDENTITY; the sync code uses its helpers.
#error "USE_BOSCH_EBIKE_LDI_DUAL_SYNC needs USE_BOSCH_EBIKE_LDI_DUAL_SHARED_IDENTITY"
#endif
#include "esphome/core/log.h"
#include "esphome/core/helpers.h"
#include "esphome/core/application.h"
#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SHARED_IDENTITY
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#endif

extern "C" {
#include "esp_bt.h"
#include "esp_log.h"
#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SHARED_IDENTITY
#include "esp_mac.h"
#endif
#include "nvs_flash.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SYNC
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
namespace bosch_ebike_ldi_dual {

static const char *const TAG = "bosch_ebike_ldi_dual";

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
static BoschEbikeLdiDual *g_instance_dual = nullptr;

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

// Per-connection / per-bike state (ConnectionContext, LiveData latest_[]) lives
// on the single component instance (see header). The static C-callbacks below
// reach it through g_instance_dual and always operate on a slot routed from the
// event's conn_handle — never on a single shared struct.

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
extern std::string g_device_name_cache_dual;

// Pairing window. While > 0 and not yet elapsed, advertise discoverable with
// the LDI solicitation (Flow app can add the bridge). Otherwise advertise
// privately so other users' Flow apps never see it. Set by start_pairing()
// and, on first boot without a bond, by on_stack_sync().
static constexpr uint32_t PAIRING_WINDOW_MS = 5 * 60 * 1000;  // 5 minutes
static uint32_t g_pairing_until_ms_dual = 0;
// Slot the currently-open pairing window targets (-1 = none). A NEW (unbonded)
// bike that connects during the window is assigned to THIS slot, so the user
// picks eBike 1 vs eBike 2 via the per-bike pairing switch. A reconnecting
// already-bonded bike always routes by its persisted MAC and ignores this.
static int g_pairing_target_slot_dual = -1;

// Master advertising toggle (HA switch). Default on. When off, the bridge only
// advertises inside a pairing window (boot / button); otherwise it stays fully
// silent (no background reconnect). The boot window always overrides this.
static bool g_adv_enabled_dual = true;

// True once the NimBLE host has synced (on_stack_sync ran). Until then NO GAP
// or bond-store call is safe. The 'eBike Advertising' switch restores its
// persisted state during early boot (RESTORE_DEFAULT_ON) and would otherwise
// call ble_gap_*/the bond store before the stack is ready -> boot crash on the
// 2nd boot once the NVS store is populated (Issue #41).
static bool g_ble_synced_dual = false;

// Limits for the connect -> encrypt -> discover -> live-data chain of one slot
// (issues #61, #79, #114). No step in that chain has a timeout of its own that
// is short enough to help (NimBLE's ATT timeout is 30 s), so without a limit a
// stalled setup would sit "connected" with no live data.
//
// What counts is the time since the last completed step (ConnectionContext::
// setup_progress_ms), not since the connect. A slow setup is not a stalled one:
// with a weak signal a chain that worked took 8.1 s with a gap of 3.25 s, and
// another one completed a step after a gap of 5.2 s (#114).
static constexpr uint32_t SETUP_STALL_TIMEOUT_MS = 6000;  // 6 s

// The same while the other bike is connected (issue #79, round 6): that bike
// shares the radio, and a fresh reconnect has better chances than a dead link.
// From round 6 on this was 2.5 s since the connect, which is less than many
// healthy setups need: it cut 19 of 20 connections of a second bike, 12 of
// them while the chain was moving, with gaps of up to 2.7 s between two steps
// - possibly more, the cutoff itself hid longer ones (#114). A link that is
// really dead ends with the bike's own supervision timeout (4 s) at about the
// same time.
static constexpr uint32_t SETUP_STALL_CONTENDED_MS = 4000;  // 4 s

// Before the link is encrypted no step is noted, and a first pairing can take
// longer than the reconnect of a bonded bike. How long with a weak signal is
// not known, so this phase gets the 8 s that applied to a single bike before,
// now also while the other bike is connected.
static constexpr uint32_t SETUP_ENCRYPTION_TIMEOUT_MS = 8000;  // 8 s

// Upper limit for the whole chain, however steadily it moves, including the
// time spent waiting for the other slot's chain.
static constexpr uint32_t SETUP_TOTAL_TIMEOUT_MS = 20000;  // 20 s

// How often loop() retries start_advertising() as a self-healing safety net
// while a slot is free (issue #79, round 3). A round 2 tester log showed
// ble_gap_adv_start can fail (observed: BLE_HS_ENOMEM) right after a failed
// reconnect attempt, and nothing was ever asking NimBLE to try again - the
// bridge then stayed silently unreachable on that slot until the OTHER bike
// happened to disconnect and trigger a DISCONNECT-handler re-advertise, up
// to an hour in the original report. Calling start_advertising() again
// while already advertising just fails harmlessly with BLE_HS_EALREADY, so
// retrying unconditionally on a plain interval needs no "are we already
// advertising" state of our own to stay correct.
static constexpr uint32_t ADV_RETRY_INTERVAL_MS = 5000;  // 5 s

// Grace period before the ghost hunt (see loop()) actually fires a
// terminate, instead of acting on the very first ENOMEM it sees (issue
// #79, round 8). A tester's log caught round 7's version doing exactly
// that and killing a perfectly healthy, freshly reconnecting bike: the
// controller allocates a connection context (hence ENOMEM) before this
// bridge's own event handling ever sees CONNECT/ENC_CHANGE for it - the
// same 0.6-1.7s lag documented throughout this investigation - and the 5s
// retry tick can land inside that window purely by chance, at which point
// the "only one slot known, ENOMEM present" ghost signature is briefly
// indistinguishable from an actual ghost. Comfortably longer than that
// lag so a real reconnect has time to become visible and take
// connected_count to 2 (clearing the suspicion, see below) before this
// elapses.
//
// 3 s was still too short with a weak signal, where that lag reaches 7 s and
// more: a log caught the terminate 0.3 s before a bike's CONNECT with
// status=0, and the bridge dropped that bike 0.8 s later (#114). Waiting costs
// little: there is no clear evidence that the terminate ends a real ghost
// early, the long ones lasted about 40 s despite it.
static constexpr uint32_t GHOST_GRACE_MS = 15000;  // 15 s

static bool pairing_window_open() {
  return g_pairing_until_ms_dual != 0 && (int32_t) (g_pairing_until_ms_dual - millis()) > 0;
}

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
  if (!pairing && (!g_adv_enabled_dual || bonded_peer_count() == 0)) {
    ESP_LOGI(TAG, "Idle (advertising %s, pairing window closed). Press 'Pairing starten' to add a bike.",
             g_adv_enabled_dual ? "on but no bond" : "disabled");
    return 0;
  }

  uint8_t adv_buf[31];
  size_t adv_len = 0;
  if (build_adv_payload(adv_buf, sizeof(adv_buf), &adv_len, g_device_name_cache_dual, pairing) != 0) {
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
    ESP_LOGI(TAG, "Advertising started (%s), name='%s'",
             pairing ? "PAIRING: discoverable + solicitation eb20"
                     : "private reconnect: non-discoverable, whitelist, no solicitation",
             g_device_name_cache_dual.c_str());
  }
  return rc;
}

// round 4 (issue #79) tried requesting a longer supervision timeout right
// after connecting, on the theory that giving a young connection more slack
// would help it survive whatever radio contention was killing it 4-5s in.
// A tester's log conclusively closed that off: the bike (the real Link
// Layer Central here - this bridge only ever advertises) rejects it outright
// every time with HCI 0x3B "Unacceptable Connection Parameters", not a
// timing fluke. The same log did reveal something more useful though: the
// bike negotiates a supervision_timeout of exactly 400 (4.0s) by default -
// which is exactly the 4-5s window every drop across every run has died
// in - and offered a theory worth checking: two Bosch centrals each pick
// their own connection interval/anchor point, and when a young link's
// anchor collides with the other's on the single radio, the controller
// drops it once that 4.0s runs out with no served event. If true, the
// negotiated intervals on both links should match. So: log what actually
// gets negotiated on every connect, rather than trying to change it -
// round 5's diagnostic, not another fix attempt.
static void log_negotiated_conn_params(uint16_t conn_handle) {
  struct ble_gap_conn_desc desc;
  if (ble_gap_conn_find(conn_handle, &desc) != 0) {
    ESP_LOGW(TAG, "conn_find failed for param log (handle=%u)", conn_handle);
    return;
  }
  ESP_LOGI(TAG, "Negotiated params handle=%u itvl=%u latency=%u supervision_timeout=%u",
           conn_handle, desc.conn_itvl, desc.conn_latency, desc.supervision_timeout);
}

// Definition of the cache declared above.
std::string g_device_name_cache_dual;

#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SHARED_IDENTITY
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
#endif  // USE_BOSCH_EBIKE_LDI_DUAL_SHARED_IDENTITY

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
#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SHARED_IDENTITY
  // Log our identity address once so users can copy it into `bt_address`
  // (shared identity). Public address = what the bike bonded with.
  uint8_t own_addr[6];
  if (ble_hs_id_copy_addr(BLE_ADDR_PUBLIC, own_addr, nullptr) == 0) {
    format_addr(own_addr, g_own_addr_str);
    ESP_LOGI(TAG, "Bluetooth address: %s", g_own_addr_str);
  }
#endif
  ble_svc_gap_device_name_set(g_device_name_cache_dual.c_str());
  ble_svc_gap_device_appearance_set(LDI_APPEARANCE_CYCLING);
  // Open the pairing window for ~5 min after EVERY boot (not only when no bond
  // exists). This lets the user (re-)pair or add a bike right after power-up
  // without needing the HA button. When it elapses, loop() switches the bridge
  // to private (non-discoverable, whitelist) advertising so it is no longer
  // visible to other users' Flow apps. A successful connect closes it early.
  g_pairing_until_ms_dual = millis() + PAIRING_WINDOW_MS;
  ESP_LOGI(TAG, "Boot pairing window open for %u min",
           (unsigned) (PAIRING_WINDOW_MS / 60000));
  g_ble_synced_dual = true;  // host is up now; switch/button BLE calls are safe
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
        uint16_t handle = event->connect.conn_handle;
        int slot = -1;
        if (g_instance_dual) {
          // If ENC_CHANGE already routed this handle (it can arrive before
          // CONNECT on bond-resume), reuse that slot instead of routing again.
          slot = g_instance_dual->slot_for_conn(handle);
          if (slot < 0) {
            // Route this peer to a stable slot by its identity address (matching
            // a persisted MAC, or claiming the next free slot). Falling back to
            // the OTA address keeps us working before identity is resolved.
            struct ble_gap_conn_desc desc;
            if (ble_gap_conn_find(handle, &desc) == 0) {
              const ble_addr_t &id = desc.peer_id_addr;
              const ble_addr_t &ota = desc.peer_ota_addr;
              // An all-zero identity address is NimBLE's canonical "not yet
              // resolved" marker; a (practically nonexistent) legitimately
              // all-zero public address would be misclassified as unresolved.
              const ble_addr_t &use =
                  (id.type == 0 && id.val[0] == 0 && id.val[1] == 0 && id.val[2] == 0 &&
                   id.val[3] == 0 && id.val[4] == 0 && id.val[5] == 0)
                      ? ota
                      : id;
              slot = g_instance_dual->free_or_matching_slot(use.type, use.val);
            } else {
              ESP_LOGW(TAG, "conn_find failed for handle=%u", handle);
            }
          }
        }
        if (slot < 0) {
          ESP_LOGW(TAG, "No free slot for connecting peer (both bikes occupied) – dropping");
          ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
          return 0;
        }

        ConnectionContext &peer = g_instance_dual->peer(slot);
        if (peer.conn_handle != handle) {
          // Newly assigned slot: start discovery from a clean context.
          // (ConnectionContext{} already default-initialises encrypted to
          // false, so nothing else to reset here.) When this handle is
          // ALREADY the slot's context - the bond-resume ordering where
          // NimBLE delivered ENC_CHANGE before this CONNECT event - leave it
          // untouched instead: forcing encrypted back to false here used to
          // be harmless because nothing read it, but try_start_discovery()
          // now gates on it, so clobbering an already-true value would
          // silently strand that slot's discovery chain.
          peer = ConnectionContext{};
          peer.conn_handle = handle;
        }
        ESP_LOGI(TAG, "Peer assigned to slot %d (eBike %d)", slot, slot + 1);
        // Close the discoverable window ONLY when the TARGETED bike connected.
        // A reconnecting bonded bike on the OTHER slot must not close a window
        // the user opened to add the second bike (that was the bug: any connect
        // closed the window, so the unbonded second bike could never be found).
        if (pairing_window_open() && slot == g_pairing_target_slot_dual) {
          g_pairing_until_ms_dual = 0;
          g_pairing_target_slot_dual = -1;
        }
        // Whether/when to resume advertising for a possible second bike is
        // now decided inside on_connect_state_change() itself (issue #79,
        // round 2: re-advertising immediately, unconditionally, is exactly
        // what let a second bike connect while this one was still "young" -
        // see settle_hold in the header).
        g_instance_dual->on_connect_state_change(slot, true);

        // Workaround for LDI-001: bike doesn't initiate DLE. We do.
        ble_gap_set_data_len(handle, 251, 2120);

        // Diagnostic (issue #79, round 5) - see log_negotiated_conn_params()'s
        // own doc comment for what this is checking.
        log_negotiated_conn_params(handle);
      } else {
        // Connection failed – resume advertising.
        start_advertising();
      }
      return 0;
    }
    case BLE_GAP_EVENT_DISCONNECT: {
      ESP_LOGW(TAG, "GAP DISCONNECT reason=0x%02x conn_handle=%u",
               event->disconnect.reason, event->disconnect.conn.conn_handle);
      // Clear ONLY the slot owning this conn_handle, never both.
      if (g_instance_dual) {
        int slot = g_instance_dual->slot_for_conn(event->disconnect.conn.conn_handle);
        if (slot >= 0) {
          g_instance_dual->peer(slot) = ConnectionContext{};
          g_instance_dual->on_connect_state_change(slot, false);
#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SYNC
          // A link that dropped before it was encrypted may be a pairing that
          // failed half way; see note_pairing_activity().
          if (!event->disconnect.conn.sec_state.encrypted) g_instance_dual->note_pairing_activity();
#endif
        } else {
          ESP_LOGW(TAG, "DISCONNECT for unknown conn_handle=%u (no slot)",
                   event->disconnect.conn.conn_handle);
        }
      }
      start_advertising();
      return 0;
    }
    case BLE_GAP_EVENT_ENC_CHANGE: {
      ESP_LOGI(TAG, "Encryption changed status=%d conn_handle=%u",
               event->enc_change.status, event->enc_change.conn_handle);
      if (event->enc_change.status == 0 && g_instance_dual) {
#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SYNC
        // A pairing (or a bond-resume) just completed. Only flags the bond sync
        // to look at the store later: no store access from this callback.
        g_instance_dual->note_bonds_changed();
#endif
        // IMPORTANT: use the conn_handle from the event itself. On bond-resume
        // reconnects NimBLE may deliver ENC_CHANGE before BLE_GAP_EVENT_CONNECT
        // to user-space, so the slot may not be assigned yet — resolve it from
        // the peer's identity address in that case (same routing as CONNECT).
        uint16_t handle = event->enc_change.conn_handle;
        // Resolve the peer's identity address now: after a successful pairing
        // the bike has distributed its IRK/identity, so peer_id_addr is the
        // stable address all future reconnects will route by.
        struct ble_gap_conn_desc desc;
        bool have_desc = ble_gap_conn_find(handle, &desc) == 0;
        // An all-zero identity address is NimBLE's canonical "not yet resolved"
        // marker; a (practically nonexistent) legitimately all-zero public
        // address would be misclassified as unresolved.
        bool id_resolved =
            have_desc &&
            !(desc.peer_id_addr.type == 0 && desc.peer_id_addr.val[0] == 0 &&
              desc.peer_id_addr.val[1] == 0 && desc.peer_id_addr.val[2] == 0 &&
              desc.peer_id_addr.val[3] == 0 && desc.peer_id_addr.val[4] == 0 &&
              desc.peer_id_addr.val[5] == 0);

        int slot = g_instance_dual->slot_for_conn(handle);
        if (slot < 0) {
          if (have_desc) {
            const ble_addr_t &use = id_resolved ? desc.peer_id_addr : desc.peer_ota_addr;
            slot = g_instance_dual->free_or_matching_slot(use.type, use.val);
          }
          if (slot >= 0) {
            ConnectionContext &peer = g_instance_dual->peer(slot);
            peer = ConnectionContext{};
            peer.conn_handle = handle;
            g_instance_dual->on_connect_state_change(slot, true);
            ESP_LOGI(TAG, "ENC_CHANGE assigned peer to slot %d (eBike %d)", slot, slot + 1);
          }
        }
        if (slot < 0) {
          ESP_LOGW(TAG, "ENC_CHANGE for unroutable conn_handle=%u – ignoring", handle);
          return 0;
        }
        // First-bond MAC convergence: a brand-new bike is initially claimed/
        // persisted under its OTA/random address (identity not yet resolved at
        // CONNECT time). Now that the identity address is known, overwrite the
        // routed slot's persisted MAC with it and re-persist, so future
        // reconnects — which match by the IDENTITY MAC — route to THIS slot
        // instead of grabbing the other free slot (which would leave the bike
        // occupying both slots over its first bond lifecycle).
        if (id_resolved) {
          const ble_addr_t &id = desc.peer_id_addr;
          if (!g_instance_dual->slot_mac_equals(slot, id.type, id.val)) {
            g_instance_dual->set_slot_mac(slot, id.type, id.val);
            ESP_LOGI(TAG, "Slot %d (eBike %d) MAC converged to identity "
                          "%02x:%02x:%02x:%02x:%02x:%02x (type %u)",
                     slot, slot + 1, id.val[5], id.val[4], id.val[3], id.val[2],
                     id.val[1], id.val[0], id.type);
          }
        }
        g_instance_dual->peer(slot).conn_handle = handle;
        // The time first: loop() applies a shorter limit once this is encrypted.
        g_instance_dual->peer(slot).setup_progress_ms = millis();
        g_instance_dual->peer(slot).encrypted = true;
        // Workaround for LDI-001/003: initiate MTU ourselves. try_start_
        // discovery() defers this if the OTHER slot's own chain is still in
        // flight (issue #79) - loop() retries it on a later tick either way.
        g_instance_dual->try_start_discovery(slot);
      } else if (event->enc_change.status != 0) {
        ESP_LOGE(TAG, "Pairing failed; consider clearing bonding on both sides.");
        // Proactively end this connection now rather than leaving it for
        // whatever passive cleanup otherwise follows (issue #79, round 5:
        // a tester's log showed roughly 10s between this event and the
        // eventual GAP DISCONNECT/failed reconnect that frees the slot).
        // The encryption procedure has already definitively failed -
        // NimBLE's own hardcoded 30s pairing timeout (BLE_SM_TIMEOUT_MS,
        // not something this bridge can shorten - it is what produced this
        // very event) already spent that long waiting, so there is nothing
        // left worth keeping the link open for. event->enc_change.
        // conn_handle is populated on failure the same as on success, no
        // slot routing needed for this.
        //
        // A round 6 tester log showed no observable effect from this call
        // (advertising kept failing with ENOMEM for the same ~10s as
        // before it existed) - logging the return code rather than
        // assuming success, since round 5 didn't and that gap was
        // rightly called out. Plausible explanation: this connection may
        // still be in a pending, not-yet-host-confirmed state at the LL
        // level (no GAP_CONNECT was ever seen for it either - see the
        // ConnectionContext comment), which ble_gap_terminate's own doc
        // comment does not clearly cover one way or the other.
        // Round 7: log on success too, not just failure - a tester's two
        // logs showed rc=0 here with no observable effect (the eventual
        // disconnect still carried the link layer's own supervision-
        // timeout reason, not this termination's), so "the call returned
        // 0" alone does not prove it actually did anything to a
        // not-yet-host-confirmed connection.
        int terminate_rc = ble_gap_terminate(event->enc_change.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        ESP_LOGI(TAG, "ble_gap_terminate after pairing failure: rc=%d (handle=%u)",
                 terminate_rc, event->enc_change.conn_handle);
      }
      return 0;
    }
    case BLE_GAP_EVENT_MTU: {
      ESP_LOGI(TAG, "MTU updated channel=%u mtu=%u",
               event->mtu.channel_id, event->mtu.value);
      return 0;
    }
    case BLE_GAP_EVENT_NOTIFY_RX: {
      // The eBike is GATT server – it sends notifications on eb21. Route the
      // payload to the slot that owns this connection so the two bikes' live
      // data never gets merged together.
      uint16_t handle = event->notify_rx.attr_handle;
      uint16_t len = OS_MBUF_PKTLEN(event->notify_rx.om);
      uint8_t buf[256];
      uint16_t copy_len = len < sizeof(buf) ? len : sizeof(buf);
      os_mbuf_copydata(event->notify_rx.om, 0, copy_len, buf);
      log_hex("NOTIFY_RX raw", buf, copy_len);
      // DEBUG, not INFO: with two bikes connected this fires roughly twice a
      // second and drowned out the connect/discovery messages that actually
      // matter for diagnosing issue #79 in a tester's INFO-level log.
      ESP_LOGD(TAG, "NOTIFY conn_handle=%u attr=0x%04x len=%u indication=%d",
               event->notify_rx.conn_handle, handle, len, event->notify_rx.indication);
      if (g_instance_dual) {
        int slot = g_instance_dual->slot_for_conn(event->notify_rx.conn_handle);
        if (slot >= 0) {
          g_instance_dual->on_live_data_notify(slot, buf, copy_len);
        } else {
          ESP_LOGW(TAG, "NOTIFY for unknown conn_handle=%u – dropping",
                   event->notify_rx.conn_handle);
        }
      }
      return 0;
    }
    case BLE_GAP_EVENT_REPEAT_PAIRING: {
      // Existing bond – delete and let the bike re-pair.
      struct ble_gap_conn_desc desc;
      if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) {
        ble_store_util_delete_peer(&desc.peer_id_addr);
      }
#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SYNC
      if (g_instance_dual) {
        g_instance_dual->note_bonds_changed();
        g_instance_dual->note_pairing_activity();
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
    case BLE_GAP_EVENT_CONN_UPDATE: {
      // Fires whenever the link's parameters change after the initial
      // negotiation logged by log_negotiated_conn_params() - whether from
      // the peer's (Central's) own initiative or a future update request
      // from this side. Logged explicitly (issue #79) so a tester's log
      // shows it either way, not just the connection's starting values.
      struct ble_gap_conn_desc desc;
      if (event->conn_update.status == 0 &&
          ble_gap_conn_find(event->conn_update.conn_handle, &desc) == 0) {
        ESP_LOGI(TAG, "Connection params updated conn_handle=%u itvl=%u latency=%u supervision_timeout=%u",
                 event->conn_update.conn_handle, desc.conn_itvl, desc.conn_latency,
                 desc.supervision_timeout);
      } else {
        ESP_LOGW(TAG, "Connection param update failed status=%d conn_handle=%u",
                 event->conn_update.status, event->conn_update.conn_handle);
      }
      return 0;
    }
    default:
      ESP_LOGV(TAG, "GAP event type=%d", event->type);
      return 0;
  }
}

// ---- GATT discovery callbacks ----------------------------------------------
// One step of the setup chain completed (see SETUP_STALL_TIMEOUT_MS).
static void note_setup_progress(uint16_t conn_handle) {
  int slot = g_instance_dual ? g_instance_dual->slot_for_conn(conn_handle) : -1;
  if (slot >= 0) g_instance_dual->peer(slot).setup_progress_ms = millis();
}

static int on_mtu_exchange(uint16_t conn_handle, const struct ble_gatt_error *error,
                           uint16_t mtu, void *arg) {
  if (error != nullptr && error->status != 0) {
    ESP_LOGE(TAG, "MTU exchange failed status=0x%x", error->status);
    return 0;
  }
  ESP_LOGI(TAG, "MTU exchange complete mtu=%u – starting service discovery", mtu);
  note_setup_progress(conn_handle);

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
  int slot = g_instance_dual ? g_instance_dual->slot_for_conn(conn_handle) : -1;
  if (slot < 0) {
    ESP_LOGW(TAG, "disc_svc for unknown conn_handle=%u – dropping", conn_handle);
    return 0;
  }
  ConnectionContext &peer = g_instance_dual->peer(slot);
  if (error->status == BLE_HS_EDONE) {
    if (peer.live_svc_start_handle == 0) {
      ESP_LOGE(TAG, "Service eb20 NOT found on peer (slot %d). Is the eBike v19+?", slot);
      return 0;
    }
    peer.setup_progress_ms = millis();
    // Service found – discover its characteristics.
    ble_uuid128_t chr_uuid;
    chr_uuid.u.type = BLE_UUID_TYPE_128;
    memcpy(chr_uuid.value, LDI_LIVE_DATA_CHR_UUID128, 16);
    int rc = ble_gattc_disc_chrs_by_uuid(conn_handle,
                                         peer.live_svc_start_handle,
                                         peer.live_svc_end_handle,
                                         &chr_uuid.u, on_disc_chr, nullptr);
    if (rc != 0) ESP_LOGE(TAG, "disc_chrs_by_uuid failed: %d", rc);
    return 0;
  }
  if (error->status != 0) {
    ESP_LOGE(TAG, "disc_svc error 0x%x", error->status);
    return 0;
  }
  if (svc != nullptr) {
    peer.setup_progress_ms = millis();
    peer.live_svc_start_handle = svc->start_handle;
    peer.live_svc_end_handle = svc->end_handle;
    ESP_LOGI(TAG, "Service eb20 found (slot %d), handles 0x%04x-0x%04x",
             slot, svc->start_handle, svc->end_handle);
  }
  return 0;
}

static int on_disc_chr(uint16_t conn_handle, const struct ble_gatt_error *error,
                       const struct ble_gatt_chr *chr, void *arg) {
  if (error == nullptr) return 0;
  int slot = g_instance_dual ? g_instance_dual->slot_for_conn(conn_handle) : -1;
  if (slot < 0) {
    ESP_LOGW(TAG, "disc_chr for unknown conn_handle=%u – dropping", conn_handle);
    return 0;
  }
  ConnectionContext &peer = g_instance_dual->peer(slot);
  if (error->status == BLE_HS_EDONE) {
    if (peer.live_chr_val_handle == 0) {
      ESP_LOGE(TAG, "Characteristic eb21 NOT found on peer (slot %d).", slot);
      return 0;
    }
    peer.setup_progress_ms = millis();
    // Find the CCCD via descriptor discovery.
    int rc = ble_gattc_disc_all_dscs(conn_handle,
                                     peer.live_chr_val_handle,
                                     peer.live_chr_end_handle,
                                     on_disc_dsc, nullptr);
    if (rc != 0) ESP_LOGE(TAG, "disc_all_dscs failed: %d", rc);
    return 0;
  }
  if (error->status != 0) {
    ESP_LOGE(TAG, "disc_chr error 0x%x", error->status);
    return 0;
  }
  if (chr != nullptr) {
    peer.setup_progress_ms = millis();
    peer.live_chr_val_handle = chr->val_handle;
    peer.live_chr_end_handle = peer.live_svc_end_handle;
    ESP_LOGI(TAG, "Char eb21 found (slot %d) val_handle=0x%04x props=0x%02x",
             slot, chr->val_handle, chr->properties);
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
    note_setup_progress(conn_handle);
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
  note_setup_progress(conn_handle);

  int slot = g_instance_dual ? g_instance_dual->slot_for_conn(conn_handle) : -1;
  if (slot < 0) {
    ESP_LOGW(TAG, "on_cccd_write for unknown conn_handle=%u – dropping", conn_handle);
    return 0;
  }
  ConnectionContext &peer = g_instance_dual->peer(slot);

  // Per Spec §2.2.3.2 a Read returns the latest values of ALL available
  // LiveData fields. Notifications only carry changed fields, so without
  // this read we'd never see steady-state values like battery_soc or speed=0.
  if (peer.live_chr_val_handle != 0) {
    int rc = ble_gattc_read(conn_handle, peer.live_chr_val_handle,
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
  if (g_instance_dual) {
    int slot = g_instance_dual->slot_for_conn(conn_handle);
    if (slot >= 0) {
      // The initial read transaction succeeding is the one true "this
      // slot's setup chain is done" signal - see on_discovery_complete()'s
      // own doc comment for why this must NOT be inferred from an ordinary
      // notify instead (issue #79, round 3).
      g_instance_dual->on_discovery_complete(slot);
      g_instance_dual->on_live_data_notify(slot, buf, copy_len);
    } else {
      ESP_LOGW(TAG, "Initial read for unknown conn_handle=%u – dropping", conn_handle);
    }
  }
  return 0;
}

// ---- ESPHome Component lifecycle -------------------------------------------
#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SYNC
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

void BoschEbikeLdiDual::setup() {
  g_instance_dual = this;
  g_device_name_cache_dual = this->device_name_;

  // Restore the persisted bike->slot (MAC) assignment so "eBike 1"/"eBike 2"
  // stay stable across reboots.
  this->load_slot_macs_();

  ESP_LOGI(TAG, "Initializing Bosch eBike LDI Dual (2-bike) bridge (dual v0.1)");

#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SHARED_IDENTITY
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
#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SYNC
  ble_hs_cfg.store_status_cb = sync_store_status_cb;
#else
  ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
#endif

  ble_svc_gap_init();
  ble_svc_gatt_init();
  ble_store_config_init();  // NVS-backed bond store

#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SHARED_IDENTITY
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
#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SYNC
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
#endif  // USE_BOSCH_EBIKE_LDI_DUAL_SHARED_IDENTITY

  nimble_port_freertos_init(ble_host_task);
}

void BoschEbikeLdiDual::loop() {
#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SYNC
  this->sync_.loop();
#endif
  // Process both slots' connection-state changes. Each slot tracks its own
  // last_published_connected_ and drives its own per-bike connected_sensor_[s],
  // so eBike 1 and eBike 2 report connectivity independently.
  for (int s = 0; s < NUM_SLOTS; s++) {
    if (this->connection_dirty_[s]) {
      this->connection_dirty_[s] = false;
      bool connected = this->pending_connected_state_[s];
      if (connected != this->last_published_connected_[s]) {
        this->last_published_connected_[s] = connected;
        if (this->connected_sensor_[s] != nullptr) {
          this->connected_sensor_[s]->publish_state(connected);
        }
        ESP_LOGI(TAG, "Connection state slot %d (eBike %d) -> %s",
                 s, s + 1, connected ? "connected" : "disconnected");
      }
    }
    if (this->data_dirty_[s]) {
      this->data_dirty_[s] = false;
      this->publish_decoded_(s);
    }
  }

  // Discovery watchdog + staggered kickoff retry (issue #61 / #79). A slot
  // that is encrypted but has not started its own GATT discovery chain yet -
  // deferred while the OTHER slot's chain was still in flight, see
  // try_start_discovery() - gets a fresh chance to start here every tick;
  // this rarely has anything to do in practice since on_connect_state_
  // change()'s settle_hold is what actually keeps a second bike from
  // connecting this early now (issue #79, round 2) - though not at boot,
  // when both bikes can connect off the very first advertisement before
  // either slot exists yet to hold anything back (round 6). A slot whose setup
  // stalls or exceeds its upper limit (see SETUP_STALL_TIMEOUT_MS and the
  // constants below it) gets force-disconnected: the DISCONNECT handler's own
  // re-advertising then gives it a clean retry with freshly rolled connection
  // timing.
  for (int s = 0; s < NUM_SLOTS; s++) {
    ConnectionContext &peer = this->peer_[s];
    if (peer.conn_handle == CONN_HANDLE_NONE) continue;

    if (peer.encrypted && !peer.discovery_started) {
      this->try_start_discovery(s);
    }

    if (peer.discovery_deadline_ms != 0) {
      const ConnectionContext &other = this->peer_[s == 0 ? 1 : 0];
      const bool contended = other.conn_handle != CONN_HANDLE_NONE;
      // Waiting for the other slot's chain (see try_start_discovery()) is not a
      // stall, only the total limit applies to it.
      const bool deferred = peer.encrypted && !peer.discovery_started && other.discovery_started &&
                            other.discovery_deadline_ms != 0;
      if (deferred) peer.setup_progress_ms = millis();
      // Read before setup_progress_ms: the host task notes the time first and
      // sets encrypted after it.
      const uint32_t stall_limit_ms = !peer.encrypted ? SETUP_ENCRYPTION_TIMEOUT_MS
                                      : contended     ? SETUP_STALL_CONTENDED_MS
                                                      : SETUP_STALL_TIMEOUT_MS;
      const bool total_timeout = (int32_t) (peer.discovery_deadline_ms - millis()) <= 0;
      // Signed difference: the host task may note a step just after millis()
      // was read here.
      const int32_t idle_ms = (int32_t) (millis() - peer.setup_progress_ms);
      const bool stalled = idle_ms >= (int32_t) stall_limit_ms;
      if (total_timeout || stalled) {
        ESP_LOGW(TAG, "Slot %d (eBike %d) setup %s (last step %d ms ago%s) - forcing reconnect", s, s + 1,
                 stalled ? "stalled" : "took too long", (int) idle_ms,
                 contended ? ", other bike connected" : "");
        peer.discovery_deadline_ms = 0;  // don't refire while terminate() is pending
        // Round 7: log the rc here too (previously silent) - a tester's
        // log showed this specific call return 0 while the connection was
        // already dying to the link layer's own timeout at essentially the
        // same moment (GAP DISCONNECT reason ended up 0x208, the link
        // layer's own reason, not 0x216 = locally terminated), so success
        // here does not by itself mean this call is what ended the link.
        int terminate_rc = ble_gap_terminate(peer.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        ESP_LOGI(TAG, "ble_gap_terminate after setup stall: rc=%d (handle=%u)",
                 terminate_rc, peer.conn_handle);
      }
    }
  }

  // Self-healing periodic re-advertise (issue #79, round 3) - see
  // ADV_RETRY_INTERVAL_MS. g_ble_synced_dual guard: loop() runs from boot,
  // before on_stack_sync() every GAP/bond-store call is unsafe (Issue #41).
  //
  // Two bugs a round 4 tester log caught in the first version of this:
  // (a) it never checked settle_hold, so it happily re-armed advertising
  // for a second bike while a slot was still deliberately withholding it
  // (see on_connect_state_change()) - undoing that mechanism's whole point
  // on a 5s cycle; (b) it never checked whether advertising was already
  // running, so on an idle bridge with a free slot it logged a harmless but
  // noisy ble_gap_adv_start failure (BLE_HS_EALREADY) every single tick.
  // ble_gap_adv_active() asks NimBLE directly rather than this bridge
  // tracking its own possibly-stale copy of that state.
  if (g_ble_synced_dual) {
    bool free_slot = false;
    bool holding = false;
    int connected_count = 0;
    uint16_t connected_handle = CONN_HANDLE_NONE;  // meaningful only if connected_count == 1
    for (int s = 0; s < NUM_SLOTS; s++) {
      if (this->peer_[s].conn_handle == CONN_HANDLE_NONE) {
        free_slot = true;
      } else {
        connected_count++;
        connected_handle = this->peer_[s].conn_handle;
      }
      if (this->peer_[s].settle_hold) holding = true;
    }
    // Ghost-connection hunt (issue #79, round 7 - PEPITO82's own detection
    // idea, not mine; round 8 added the grace period below after a tester's
    // log caught the round 7 version killing a perfectly healthy,
    // freshly-reconnecting bike). Two tester logs showed 40+ of a ~50-60s
    // recovery spent on a connection this bridge never sees a GAP_CONNECT
    // for at all - the controller has already allocated it a connection
    // context (that is exactly what ENOMEM here means: no free context left
    // for a new advertisement to potentially need), but it stays invisible
    // to application code until NimBLE's own hardcoded 30s pairing timeout
    // eventually gives up on it. Detecting it without ever seeing its own
    // event: if advertising fails with ENOMEM while EXACTLY ONE of our two
    // slots is actually connected, the controller's OTHER connection
    // context must be the ghost - PROVIDED that state has held for
    // GHOST_GRACE_MS, since a genuinely healthy reconnect looks identical
    // for the first ~0.6-1.7s, 7s and more with a weak signal (the
    // controller allocates it before this bridge's own CONNECT/ENC_CHANGE
    // handling ever sees it either - same lag, same ambiguity).
    // ghost_suspected_since_ms resets the instant
    // that ambiguity resolves either way: connected_count leaving 1 means
    // the suspect turned out to be a real second bike now fully connected;
    // advertising no longer failing with ENOMEM means whatever the
    // contention was, it is gone.
    //
    // This hardware's CONFIG_BT_NIMBLE_MAX_CONNECTIONS=2 means only handles
    // 0 and 1 are ever in play - confirmed by every log across this whole
    // investigation - so trying both candidates other than our own known
    // handle is exhaustive, not a guess. ble_gap_terminate() on a handle
    // with no live connection just returns BLE_HS_ENOTCONN harmlessly.
    // Whether this can actually END a true ghost this way at all remains
    // unverified as of round 8 (a tester's log showed rc=0 once then
    // rc=2/EALREADY repeatedly with no observable effect on a confirmed
    // ghost - consistent with the host having accepted the disconnect
    // request but the controller never completing it) - kept anyway since
    // the logged rc is itself the ongoing diagnostic. It is harmless only
    // after a long enough grace period, see GHOST_GRACE_MS.
    static uint32_t ghost_suspected_since_ms = 0;
    // Advertising again: whatever held the context is gone, the next link gets
    // the full grace period.
    if (connected_count != 1 || ble_gap_adv_active()) {
      ghost_suspected_since_ms = 0;
    }
    static uint32_t last_adv_retry_ms = 0;
    if (free_slot && !holding && !ble_gap_adv_active() &&
        (int32_t) (millis() - last_adv_retry_ms) >= (int32_t) ADV_RETRY_INTERVAL_MS) {
      last_adv_retry_ms = millis();
      int adv_rc = start_advertising();
      if (adv_rc != BLE_HS_ENOMEM) {
        ghost_suspected_since_ms = 0;
      } else if (connected_count == 1) {
        if (ghost_suspected_since_ms == 0) {
          ghost_suspected_since_ms = millis();
        } else if ((int32_t) (millis() - ghost_suspected_since_ms) >= (int32_t) GHOST_GRACE_MS) {
          for (uint16_t candidate = 0; candidate < 2; candidate++) {
            if (candidate == connected_handle) continue;
            int term_rc = ble_gap_terminate(candidate, BLE_ERR_REM_USER_CONN_TERM);
            ESP_LOGI(TAG, "Ghost hunt: terminate handle=%u rc=%d", candidate, term_rc);
          }
        }
      }
    }
  }

  // Pairing window auto-expiry: once it lapses and NO bike is connected, drop
  // back to private (non-discoverable, whitelist) advertising so the bridge
  // stops being visible to other users' Flow apps. If a bike IS connected we
  // keep the window closed but advertising is governed by the connect/
  // disconnect flow (so a second bike can still be added).
  if (g_pairing_until_ms_dual != 0 && (int32_t) (g_pairing_until_ms_dual - millis()) <= 0) {
    g_pairing_until_ms_dual = 0;
    if (!this->any_connected()) {
      ESP_LOGI(TAG, "Pairing window expired -> private reconnect advertising");
      ble_gap_adv_stop();
      start_advertising();
    }
  }
}

void BoschEbikeLdiDual::publish_decoded_(int slot) {
  const LiveData &latest = this->latest_[slot];

  // Publish this slot's decoded snapshot to this slot's own entity set. Every
  // pointer is indexed by `slot`, so eBike 1's data only ever reaches eBike 1's
  // entities and eBike 2's only eBike 2's – no cross-slot writes.
  //
  // Convert raw scales into HA-friendly units. Each sensor publishes
  // unconditionally (ESPHome itself dedupes on equal values).
  if (latest.speed_present && this->speed_sensor_[slot]) {
    this->speed_sensor_[slot]->publish_state(latest.speed_raw / 100.0f);
  }
  if (latest.cadence_present && this->cadence_sensor_[slot]) {
    this->cadence_sensor_[slot]->publish_state(latest.cadence);
  }
  if (latest.rider_power_present && this->rider_power_sensor_[slot]) {
    this->rider_power_sensor_[slot]->publish_state(latest.rider_power);
  }
  if (latest.ambient_brightness_present && this->ambient_brightness_sensor_[slot]) {
    this->ambient_brightness_sensor_[slot]->publish_state(latest.ambient_brightness_raw / 1000.0f);
  }
  if (latest.battery_soc_present && this->battery_soc_sensor_[slot]) {
    this->battery_soc_sensor_[slot]->publish_state(latest.battery_soc);
  }
  if (latest.odometer_present && this->odometer_sensor_[slot]) {
    // publish in km (one decimal will be obvious in HA)
    this->odometer_sensor_[slot]->publish_state(latest.odometer / 1000.0f);
  }

  if (latest.bike_light_present && this->light_sensor_[slot]) {
    // 1 = OFF, 2 = ON, 0 = INVALID -> treat invalid as off
    this->light_sensor_[slot]->publish_state(latest.bike_light == 2);
  }
  if (latest.system_locked_present && this->system_locked_sensor_[slot]) {
    // HA device_class=lock: ON=unlocked, OFF=locked. We invert here so
    // the user sees "Abgeschlossen" when the bike is actually locked.
    this->system_locked_sensor_[slot]->publish_state(!latest.system_locked);
  }
  if (latest.charger_connected_present && this->charger_connected_sensor_[slot]) {
    this->charger_connected_sensor_[slot]->publish_state(latest.charger_connected);
  }
  if (latest.light_reserve_present && this->light_reserve_sensor_[slot]) {
    this->light_reserve_sensor_[slot]->publish_state(latest.light_reserve);
  }
  if (latest.diagnosis_active_present && this->diagnosis_active_sensor_[slot]) {
    this->diagnosis_active_sensor_[slot]->publish_state(latest.diagnosis_active);
  }
  if (latest.bike_not_driving_present && this->bike_in_motion_sensor_[slot]) {
    // Spec field is "bike_not_driving" – we expose the inverse, "in motion"
    this->bike_in_motion_sensor_[slot]->publish_state(!latest.bike_not_driving);
  }
}

void BoschEbikeLdiDual::dump_config() {
  ESP_LOGCONFIG(TAG, "Bosch eBike LDI Dual (2-bike) Bridge:");
  ESP_LOGCONFIG(TAG, "  Device name: %s", this->device_name_.c_str());
  ESP_LOGCONFIG(TAG, "  Slots: 2 (eBike 1 + eBike 2)");
  ESP_LOGCONFIG(TAG, "  Service UUID: 0000eb20-eaa2-11e9-81b4-2a2ae2dbcce4");
  ESP_LOGCONFIG(TAG, "  Live Data Char: 0000eb21-eaa2-11e9-81b4-2a2ae2dbcce4");
  ESP_LOGCONFIG(TAG, "  Appearance: 0x0480 (Cycling)");
#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SHARED_IDENTITY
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
  ESP_LOGCONFIG(TAG, "  Status: dual v0.1 – per-peer slot routing + private advertising + manual pairing window");
#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SYNC
  this->sync_.dump_config();
#endif
}

float BoschEbikeLdiDual::get_setup_priority() const {
  return setup_priority::AFTER_WIFI;
}

void BoschEbikeLdiDual::on_connect_state_change(int slot, bool connected) {
  this->pending_connected_state_[slot] = connected;
  this->connection_dirty_[slot] = true;
  if (connected) {
    // Arm the discovery watchdog (see loop()) for the WHOLE chain from here
    // to live data, not just from encryption onward - a stall during
    // pairing itself (before ENC_CHANGE ever fires) would otherwise never
    // be noticed either. Called exactly once per fresh connection instance,
    // from whichever of GAP CONNECT / ENC_CHANGE resolves this slot first.
    this->peer_[slot].setup_progress_ms = millis();
    this->peer_[slot].discovery_deadline_ms = this->peer_[slot].setup_progress_ms + SETUP_TOTAL_TIMEOUT_MS;

    // Advertising decision (issue #79, round 2 - see the long comment on
    // ConnectionContext in the header for the log evidence behind this).
    // The previous fix re-advertised for a second bike immediately on every
    // connect; a tester's precisely timed two-bike log showed that is
    // exactly what let a second, genuinely idle connection form while this
    // one was still "young" - and the link layer's own supervision timeout
    // killed it 4-5s later regardless of GATT activity on either side.
    //
    // So: if this is the ONLY connected slot right now, hold off
    // re-advertising for a second bike until THIS slot settles (see
    // on_live_data_notify()) or its own watchdog above times out (see
    // loop()) - both paths already resume advertising themselves (directly,
    // or via the DISCONNECT that follows a forced/organic drop). If the
    // OTHER slot is already connected, both slots are occupied and there is
    // nothing to advertise for regardless.
    const ConnectionContext &other = this->peer_[slot == 0 ? 1 : 0];
    if (other.conn_handle == CONN_HANDLE_NONE) {
      this->peer_[slot].settle_hold = true;
    }
  } else {
    // Reset "present" flags so stale values don't get re-published on reconnect.
    this->latest_[slot] = LiveData{};
  }
}

void BoschEbikeLdiDual::try_start_discovery(int slot) {
  ConnectionContext &peer = this->peer_[slot];
  if (!peer.encrypted || peer.discovery_started || peer.conn_handle == CONN_HANDLE_NONE) return;

  const ConnectionContext &other = this->peer_[slot == 0 ? 1 : 0];
  // Defer while the OTHER slot's own chain is actively in flight, so the
  // single radio never has to service two fresh multi-step GATT procedures
  // at once. In practice on_connect_state_change()'s settle_hold already
  // keeps a second bike from connecting at all until the first has settled,
  // so this should rarely have anything to defer against by the time it
  // runs - kept as a second, harmless layer of defence (issue #79). loop()
  // retries this every tick; this slot's OWN watchdog (armed in
  // on_connect_state_change(), not here) still bounds the total wait even
  // if it never gets a clear turn.
  if (other.discovery_started && other.discovery_deadline_ms != 0) return;

  peer.discovery_started = true;
  ESP_LOGI(TAG, "Starting MTU/discovery for slot %d (eBike %d)", slot, slot + 1);
  // Workaround for LDI-001/003: initiate MTU ourselves, the bike does not.
  int rc = ble_gattc_exchange_mtu(peer.conn_handle, on_mtu_exchange, nullptr);
  if (rc != 0) {
    ESP_LOGE(TAG, "exchange_mtu start failed: %d (slot %d)", rc, slot);
    peer.discovery_started = false;  // let loop() retry on a later tick
  } else {
    // Waiting for the other slot's chain was not a stall. Only on success: a
    // request that keeps failing must still run into the cutoff.
    peer.setup_progress_ms = millis();
  }
}

void BoschEbikeLdiDual::on_discovery_complete(int slot) {
  // The initial read transaction itself succeeding - regardless of whether
  // its payload later decodes cleanly in on_live_data_notify() - is what
  // "this slot's setup chain is genuinely done" actually means. Issue #79's
  // round 2 tester log caught the previous version inferring this from an
  // ordinary notify instead: a bonded bike may send one from its own
  // retained CCC descriptor state the moment it is connected and
  // encrypted, before this bridge has even written its own CCCD - up to
  // 0.8s before the chain this bridge itself ran was actually finished.
  ConnectionContext &peer = this->peer_[slot];
  peer.discovery_deadline_ms = 0;  // disarm the watchdog (see loop())
  if (peer.settle_hold) {
    // This slot just genuinely settled: safe to let a second, not-yet-
    // connected bike be found now (see on_connect_state_change()). No-op if
    // settle_hold was never set for this slot (e.g. it was the second bike
    // to connect).
    peer.settle_hold = false;
    start_advertising();
  }
}

void BoschEbikeLdiDual::on_live_data_notify(int slot, const uint8_t *data, size_t len) {
  LiveData snapshot;
  if (!decode_live_data(data, len, snapshot)) {
    ESP_LOGW(TAG, "Protobuf decode failed (slot %d, len=%u)", slot, (unsigned) len);
    return;
  }

  LiveData &latest = this->latest_[slot];

  // Merge into latest_[slot]: only overwrite fields that were actually present
  // in this notification (per Spec §2.2.4.3).
  if (snapshot.speed_present)              { latest.speed_present = true;              latest.speed_raw = snapshot.speed_raw; }
  if (snapshot.cadence_present)            { latest.cadence_present = true;            latest.cadence = snapshot.cadence; }
  if (snapshot.rider_power_present)        { latest.rider_power_present = true;        latest.rider_power = snapshot.rider_power; }
  if (snapshot.ambient_brightness_present) { latest.ambient_brightness_present = true; latest.ambient_brightness_raw = snapshot.ambient_brightness_raw; }
  if (snapshot.battery_soc_present)        { latest.battery_soc_present = true;        latest.battery_soc = snapshot.battery_soc; }
  if (snapshot.time_present)               { latest.time_present = true;               latest.time = snapshot.time; }
  if (snapshot.odometer_present)           { latest.odometer_present = true;           latest.odometer = snapshot.odometer; }
  if (snapshot.bike_light_present)         { latest.bike_light_present = true;         latest.bike_light = snapshot.bike_light; }
  if (snapshot.system_locked_present)      { latest.system_locked_present = true;      latest.system_locked = snapshot.system_locked; }
  if (snapshot.charger_connected_present)  { latest.charger_connected_present = true;  latest.charger_connected = snapshot.charger_connected; }
  if (snapshot.light_reserve_present)      { latest.light_reserve_present = true;      latest.light_reserve = snapshot.light_reserve; }
  if (snapshot.diagnosis_active_present)   { latest.diagnosis_active_present = true;   latest.diagnosis_active = snapshot.diagnosis_active; }
  if (snapshot.bike_not_driving_present)   { latest.bike_not_driving_present = true;   latest.bike_not_driving = snapshot.bike_not_driving; }

  this->data_dirty_[slot] = true;
}

// ---- Slot routing + bike->slot persistence ---------------------------------
int BoschEbikeLdiDual::slot_for_conn(uint16_t conn_handle) const {
  if (conn_handle == CONN_HANDLE_NONE) return -1;
  for (int i = 0; i < NUM_SLOTS; i++) {
    if (this->peer_[i].conn_handle == conn_handle) return i;
  }
  return -1;
}

bool BoschEbikeLdiDual::any_connected() const {
  for (int i = 0; i < NUM_SLOTS; i++) {
    if (this->peer_[i].conn_handle != CONN_HANDLE_NONE) return true;
  }
  return false;
}

int BoschEbikeLdiDual::free_or_matching_slot(uint8_t addr_type, const uint8_t *addr) {
  // 1) Slot whose persisted MAC matches this peer -> always reuse it. This is
  //    THE stable bike->slot binding; it wins even if the slot still holds a
  //    stale handle (reconnect before the old DISCONNECT was seen), so the same
  //    bike never lands in two slots.
  for (int i = 0; i < NUM_SLOTS; i++) {
    if (this->slot_mac_[i].equals(addr_type, addr)) return i;
  }
  // 2) No persisted match: this is a NEW bike. If a pairing window targets a
  //    specific, currently-free slot, claim THAT (the user picked eBike 1 vs 2
  //    via its pairing switch); otherwise fall back to the lowest free slot.
  {
    int target = g_pairing_target_slot_dual;
    if (pairing_window_open() && target >= 0 && target < NUM_SLOTS &&
        this->peer_[target].conn_handle == CONN_HANDLE_NONE && !this->slot_mac_[target].valid) {
      this->slot_mac_[target].valid = true;
      this->slot_mac_[target].type = addr_type;
      std::memcpy(this->slot_mac_[target].addr, addr, 6);
      this->persist_slot_mac_(target);
      ESP_LOGI(TAG, "Claimed target slot %d (eBike %d) for new peer "
                    "%02x:%02x:%02x:%02x:%02x:%02x (type %u)",
               target, target + 1, addr[5], addr[4], addr[3], addr[2], addr[1], addr[0], addr_type);
      return target;
    }
  }
  for (int i = 0; i < NUM_SLOTS; i++) {
    if (this->peer_[i].conn_handle == CONN_HANDLE_NONE && !this->slot_mac_[i].valid) {
      this->slot_mac_[i].valid = true;
      this->slot_mac_[i].type = addr_type;
      std::memcpy(this->slot_mac_[i].addr, addr, 6);
      this->persist_slot_mac_(i);
      ESP_LOGI(TAG, "Claimed slot %d (eBike %d) for new peer "
                    "%02x:%02x:%02x:%02x:%02x:%02x (type %u)",
               i, i + 1, addr[5], addr[4], addr[3], addr[2], addr[1], addr[0], addr_type);
      return i;
    }
  }
  // 3) Both slots are owned by other bikes and not free.
  return -1;
}

void BoschEbikeLdiDual::load_slot_macs_() {
  for (int i = 0; i < NUM_SLOTS; i++) {
    // Stable, distinct preference key per slot.
    uint32_t key = fnv1_hash(std::string("bosch_ebike_ldi_dual_slot_mac_") +
                             std::to_string(i));
    this->slot_mac_pref_[i] = global_preferences->make_preference<PeerMac>(key);
    PeerMac stored;
    if (this->slot_mac_pref_[i].load(&stored)) {
      this->slot_mac_[i] = stored;
      if (stored.valid) {
        ESP_LOGI(TAG, "Restored slot %d (eBike %d) MAC "
                      "%02x:%02x:%02x:%02x:%02x:%02x (type %u)",
                 i, i + 1, stored.addr[5], stored.addr[4], stored.addr[3],
                 stored.addr[2], stored.addr[1], stored.addr[0], stored.type);
      }
    }
  }
}

void BoschEbikeLdiDual::persist_slot_mac_(int slot) {
  if (!this->slot_mac_pref_[slot].save(&this->slot_mac_[slot])) {
    ESP_LOGW(TAG, "Failed to persist slot %d MAC", slot);
  }
}

void BoschEbikeLdiDual::clear_bonding() {
  ESP_LOGW(TAG, "Clearing all bonded peers from NVS and slot->MAC mapping");
  ble_store_clear();
  // Wipe the persisted bike->slot assignment too, so re-pairing starts fresh
  // and a re-added bike can take slot 0 again (otherwise a stale slot_mac_
  // would force it into the previously assigned slot or reject it).
  for (int i = 0; i < NUM_SLOTS; i++) {
    this->slot_mac_[i] = PeerMac{};
    this->persist_slot_mac_(i);
  }
#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SYNC
  // After the wipe: recording the deletion resolves the slots again.
  ESP_LOGW(TAG, "Bond sync is on: clearing the bonds here clears them on all synced bridges");
  this->sync_.note_deleted_all();
#endif
}

void BoschEbikeLdiDual::clear_bonding(int slot) {
  if (slot < 0 || slot >= NUM_SLOTS) return;
  ESP_LOGW(TAG, "Clearing bond + slot->MAC mapping for slot %d (eBike %d)", slot, slot + 1);
  // Delete ONLY this slot's bonded peer from the NVS store, by its persisted MAC.
  if (this->slot_mac_[slot].valid) {
    ble_addr_t addr;
    addr.type = this->slot_mac_[slot].type;
    std::memcpy(addr.val, this->slot_mac_[slot].addr, 6);
    int rc = ble_store_util_delete_peer(&addr);
    if (rc != 0)
      ESP_LOGW(TAG, "ble_store_util_delete_peer slot %d rc=%d", slot, rc);
  }
#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SYNC
  ESP_LOGW(TAG, "Bond sync is on: clearing this bond clears it on all synced bridges");
  // The bike's address, for the deletion record below: also when the bond is
  // already gone from the store, the deletion is what counts.
  const bool sync_del = this->slot_mac_[slot].valid;
  uint8_t sync_addr[bond_sync::ADDR_LEN];
  sync_addr[0] = this->slot_mac_[slot].type;
  std::memcpy(sync_addr + 1, this->slot_mac_[slot].addr, 6);
#endif
  // Disconnect the bike if it is currently connected on this slot.
  if (this->peer_[slot].conn_handle != CONN_HANDLE_NONE && g_ble_synced_dual) {
    ble_gap_terminate(this->peer_[slot].conn_handle, BLE_ERR_REM_USER_CONN_TERM);
  }
  // Wipe the persisted assignment so re-pairing this slot starts fresh.
  this->slot_mac_[slot] = PeerMac{};
  this->persist_slot_mac_(slot);
#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SYNC
  // After the wipe: recording the deletion resolves the slots again, and the
  // other bike may take this slot, which must not be wiped afterwards.
  if (sync_del) this->sync_.note_deleted(sync_addr);
#endif
  // Refresh advertising/whitelist so the removed peer is no longer allowed.
  if (g_ble_synced_dual) {
    ble_gap_adv_stop();
    start_advertising();
  }
}

#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SHARED_IDENTITY
void BoschEbikeLdiDual::import_shared_bonds_() {
  if (this->shared_bonds_ == nullptr) return;
  if (ble_hs_cfg.store_read_cb == nullptr || ble_hs_cfg.store_write_cb == nullptr ||
      ble_hs_cfg.store_delete_cb == nullptr) {
    ESP_LOGE(TAG, "Shared identity: bond store not initialized, nothing imported");
    return;
  }
  std::vector<SharedBond> bonds;
  if (!parse_shared_bonds(this->shared_bonds_, bonds, true)) {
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
    const uint8_t *addr = b.peer.peer_addr.val;
    const uint8_t type = b.peer.peer_addr.type;
    int cur = -1;
    for (int j = 0; j < NUM_SLOTS; j++) {
      if (this->slot_mac_[j].equals(type, addr)) cur = j;
    }
    // Unchanged blob, the bike has no slot (its bond was cleared here) and its
    // slot belongs to another bike by now: that bike was paired after the blob
    // was made and keeps the slot. The bond is not imported either, a bond
    // without a slot could not connect.
    if (!yaml_wins && cur < 0 && this->slot_mac_[b.slot].valid) {
      char a_str[18];
      format_addr(addr, a_str);
      ESP_LOGW(TAG, "Shared identity: not importing the bond for %s, eBike %d is a different bike now; "
                    "re-export and update all bridges", a_str, b.slot + 1);
      continue;
    }
    const ImportResult r = import_one_bond(b, yaml_wins);
    if (r == IMPORT_NO_ROOM || r == IMPORT_FAILED) {
      if (r == IMPORT_FAILED) retry = true;
      continue;
    }
    if (r == IMPORT_WRITTEN) written++;
    imported++;
    // The slot a bike belongs to is part of the bond: without it this bridge
    // would hand the bike's reconnect to whichever slot is free instead. A
    // same-blob boot only places a bike that has no slot yet, and only in a free
    // slot (checked above); a bike already in another slot keeps it (the local
    // assignment may be newer than the blob).
    if (cur != b.slot) {
      if (yaml_wins || cur < 0) {
        if (cur >= 0) {
          ESP_LOGW(TAG, "Shared identity: bike was in slot %d, moving it to slot %d", cur, b.slot);
          this->slot_mac_[cur] = PeerMac{};
          this->persist_slot_mac_(cur);
        }
        if (this->slot_mac_[b.slot].valid) {
          ESP_LOGW(TAG, "Shared identity: slot %d held a different bike, overwriting", b.slot);
        }
        this->set_slot_mac(b.slot, type, addr);
      } else {
        char a_str[18];
        format_addr(addr, a_str);
        ESP_LOGW(TAG, "Shared identity: bike %s is in slot %d locally, configured bonds say %d; "
                      "keeping local slot", a_str, cur, b.slot);
      }
    }
  }
  // A new blob that could not be written is new again at the next boot, so it is
  // retried with "YAML wins". A full store is not a reason to do that: the bond
  // may never fit, and treating the blob as new at every boot would undo each
  // later local re-pairing. The same-blob boot adds the missing bond by itself
  // once there is room.
  if (!retry && !same_blob) this->bonds_hash_pref_.save(&blob_hash);
  ESP_LOGI(TAG, "Shared identity: imported %d bond(s), %d written", imported, written);
}

void BoschEbikeLdiDual::export_bonds() {
  if (!g_ble_synced_dual) {
    ESP_LOGW(TAG, "Export bonds: Bluetooth host not ready yet, try again in a moment");
    return;
  }
  struct Ctx {
    BoschEbikeLdiDual *self;
    std::string text;
    int count;
  } ctx{this, "v1", 0};
  ble_store_iterate(
      BLE_STORE_OBJ_TYPE_PEER_SEC,
      [](int, union ble_store_value *val, void *cookie) -> int {
        Ctx *c = static_cast<Ctx *>(cookie);
        const struct ble_store_value_sec &peer = val->sec;
        int slot = -1;
        for (int i = 0; i < NUM_SLOTS; i++) {
          if (c->self->slot_mac_equals(i, peer.peer_addr.type, peer.peer_addr.val)) slot = i;
        }
        // Without a slot the other bridge could not route this bike to a
        // sensor set, so exporting it would only create a bond it cannot use.
        if (slot < 0) {
          ESP_LOGW(TAG, "Export bonds: skipping a bond that belongs to no eBike slot");
          return 0;
        }
        union ble_store_key key;
        union ble_store_value our;
        std::memset(&key, 0, sizeof key);
        std::memset(&our, 0, sizeof our);
        key.sec.peer_addr = peer.peer_addr;
        if (ble_store_read_our_sec(&key.sec, &our.sec) != 0) {
          ESP_LOGW(TAG, "Export bonds: eBike %d has no own-key record, skipping", slot + 1);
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

#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SYNC
void BoschEbikeLdiDual::add_sync_seeds_() {
  std::vector<SharedBond> bonds;
  if (this->shared_bonds_ == nullptr || !parse_shared_bonds(this->shared_bonds_, bonds, true)) return;
  for (const SharedBond &b : bonds) {
    uint8_t peer[SEC_BLOB_LEN], our[SEC_BLOB_LEN];
    sec_to_blob(b.peer, peer);
    sec_to_blob(b.our, our);
    this->sync_.add_seed(peer, our);
  }
}
#endif

#endif  // USE_BOSCH_EBIKE_LDI_DUAL_SHARED_IDENTITY

#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SYNC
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

bool BoschEbikeLdiDual::sync_ready() { return g_ble_synced_dual; }

bool BoschEbikeLdiDual::collect_bonds_(std::vector<bond_sync::LocalBike> &out) {
  struct Ctx {
    BoschEbikeLdiDual *self;
    std::vector<bond_sync::LocalBike> *out;
  } ctx{this, &out};
  out.clear();
  int rc = ble_store_iterate(
      BLE_STORE_OBJ_TYPE_PEER_SEC,
      [](int, union ble_store_value *val, void *cookie) -> int {
        Ctx *c = static_cast<Ctx *>(cookie);
        const struct ble_store_value_sec &peer = val->sec;
        int slot = -1;
        for (int i = 0; i < NUM_SLOTS; i++) {
          if (c->self->slot_mac_equals(i, peer.peer_addr.type, peer.peer_addr.val)) slot = i;
        }
        union ble_store_key key;
        union ble_store_value our;
        std::memset(&key, 0, sizeof key);
        std::memset(&our, 0, sizeof our);
        key.sec.peer_addr = peer.peer_addr;
        if (ble_store_read_our_sec(&key.sec, &our.sec) != 0) return 0;
        bond_sync::LocalBike b;
        // A bond without a slot is listed too (NO_SLOT); the sync only takes
        // it up if it already knows the bike (see bond_sync::differs).
        b.slot = slot < 0 ? bond_sync::NO_SLOT : (uint8_t) slot;
        sec_to_blob(peer, b.peer);
        sec_to_blob(our.sec, b.our);
        std::memcpy(b.addr, b.peer, bond_sync::ADDR_LEN);
        c->out->push_back(b);
        return 0;
      },
      &ctx);
  return rc == 0;
}

bool BoschEbikeLdiDual::sync_collect(std::vector<bond_sync::LocalBike> &out) {
  if (!g_ble_synced_dual) return false;
  return this->collect_bonds_(out);
}

static ble_addr_t wire_addr(const uint8_t *addr7) {
  ble_addr_t a;
  a.type = addr7[0];
  std::memcpy(a.val, addr7 + 1, 6);
  return a;
}

// Is this bike connected right now? NimBLE knows the link by the bike's address
// (ble_gap_conn_find_by_addr resolves an identity address to the connection),
// and the slot table knows which slot's link carries it: a slot that holds a
// connection and is assigned to this bike counts too, as the first look can miss
// a link that is still being set up.
bool BoschEbikeLdiDual::bike_connected_(const uint8_t *addr7) {
  ble_addr_t a = wire_addr(addr7);
  struct ble_gap_conn_desc desc;
  if (ble_gap_conn_find_by_addr(&a, &desc) == 0) return true;
  for (int j = 0; j < NUM_SLOTS; j++) {
    if (this->peer_[j].conn_handle != CONN_HANDLE_NONE && this->slot_mac_[j].equals(addr7[0], addr7 + 1)) return true;
  }
  return false;
}

static bool sync_entry(const bond_sync::Entry &e, SharedBond &b);

// Can this entry be written? Everything that may say no is decided here, before
// the bond sync saves its marker and touches the store (see sync_write()).
//
// A bike that is connected right now keeps its bond until it disconnects:
// rewriting or deleting a bond under a live encrypted link would drop it
// mid-ride. Only that bike waits; the others are merged at once.
bond_sync::ApplyResult BoschEbikeLdiDual::sync_check_write(const bond_sync::Entry &e) {
  using bond_sync::ApplyResult;
  if (!g_ble_synced_dual) return ApplyResult::DEFERRED;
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
         std::memcmp(e.meta.addr, e.peer, bond_sync::ADDR_LEN) == 0 &&
         !(e.meta.slot != bond_sync::NO_SLOT && e.meta.slot >= NUM_SLOTS);
}

// Writes the records of an entry that sync_check_write() let through.
bond_sync::ApplyResult BoschEbikeLdiDual::sync_write(const bond_sync::Entry &e) {
  using bond_sync::ApplyResult;
  SharedBond b;
  if (!g_ble_synced_dual || !sync_entry(e, b)) return ApplyResult::FAILED;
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

bond_sync::ApplyResult BoschEbikeLdiDual::sync_remove(const uint8_t *addr7) {
  using bond_sync::ApplyResult;
  if (!g_ble_synced_dual) return ApplyResult::DEFERRED;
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
  for (int j = 0; j < NUM_SLOTS; j++) {
    if (this->slot_mac_[j].equals(addr.type, addr.val)) {
      this->slot_mac_[j] = PeerMac{};
      this->persist_slot_mac_(j);
    }
  }
  return ApplyResult::APPLIED;
}

int BoschEbikeLdiDual::sync_slots() { return NUM_SLOTS; }

// Puts the bikes into the slots resolved from the version table. Every bridge
// computes the same assignment from the same table, so nothing is sent for it
// and no version changes. A bike that is connected is not moved (and neither
// is a slot taken from a connected one): that waits for the next try.
bond_sync::ApplyResult BoschEbikeLdiDual::sync_assign_slots(const std::vector<bond_sync::SlotAssign> &assign) {
  using bond_sync::ApplyResult;
  // For the log only: taking a slot overwrites its entry, so a bike that is
  // pushed out has no slot any more when its own turn comes.
  PeerMac before[NUM_SLOTS];
  for (int j = 0; j < NUM_SLOTS; j++) before[j] = this->slot_mac_[j];
  int without_slot = 0;
  for (const bond_sync::SlotAssign &a : assign) {
    const uint8_t type = a.addr[0];
    const uint8_t *mac = a.addr + 1;
    const int target = a.slot == bond_sync::NO_SLOT ? -1 : (int) a.slot;
    int cur = -1, was = -1;
    for (int j = 0; j < NUM_SLOTS; j++) {
      if (this->slot_mac_[j].equals(type, mac)) cur = j;
      if (before[j].equals(type, mac)) was = j;
    }
    if (cur != target) {
      if (cur >= 0 && this->peer_[cur].conn_handle != CONN_HANDLE_NONE) return ApplyResult::DEFERRED;
      if (target >= 0 && this->peer_[target].conn_handle != CONN_HANDLE_NONE) return ApplyResult::DEFERRED;
      if (target >= 0 && was >= 0) {
        ESP_LOGI(TAG, "Bond sync: a bike moves from slot %d (eBike %d) to slot %d (eBike %d), as the synced entries say",
                 was, was + 1, target, target + 1);
      } else if (target >= 0) {
        ESP_LOGI(TAG, "Bond sync: a bike takes slot %d (eBike %d)", target, target + 1);
      }
      if (cur >= 0) {
        this->slot_mac_[cur] = PeerMac{};
        this->persist_slot_mac_(cur);
      }
      if (target >= 0) {
        this->set_slot_mac(target, type, mac);
        this->sync_changed_ = true;
      }
    }
    if (target < 0) without_slot++;
  }
  // More bikes than slots: they stay bonded but cannot connect until a slot is
  // free. Only logged here, so a deferred try does not repeat it.
  if (without_slot > 0) {
    ESP_LOGW(TAG, "Bond sync: no free eBike slot for %d synced bike(s), bonded but without a slot", without_slot);
  }
  return ApplyResult::APPLIED;
}

bool BoschEbikeLdiDual::sync_pairing_in_progress() {
  for (int j = 0; j < NUM_SLOTS; j++) {
    if (this->peer_[j].conn_handle != CONN_HANDLE_NONE && !this->peer_[j].encrypted) return true;
  }
  return false;
}

void BoschEbikeLdiDual::sync_done() {
  if (!this->sync_changed_) return;
  this->sync_changed_ = false;
  ESP_LOGI(TAG, "Bond sync: bond store updated");
  // The whitelist is built from the store when advertising starts, so
  // advertising has to restart for the new set to take effect. Not while a slot
  // is in settle_hold (the second bike is kept away on purpose until the first
  // has settled, issue #79): the end of the hold starts advertising itself and
  // picks up the new whitelist then. Not when both bikes are connected: nothing
  // is advertising. A pairing window stays as it is, start_advertising() reads
  // it.
  bool holding = false, full = true;
  for (int s = 0; s < NUM_SLOTS; s++) {
    if (this->peer_[s].settle_hold) holding = true;
    if (this->peer_[s].conn_handle == CONN_HANDLE_NONE) full = false;
  }
  if (!holding && !full) {
    ble_gap_adv_stop();
    start_advertising();
  }
}
#endif  // USE_BOSCH_EBIKE_LDI_DUAL_SYNC

void BoschEbikeLdiDual::start_pairing(int slot) {
  if (slot < 0 || slot >= NUM_SLOTS) return;
  g_pairing_target_slot_dual = slot;
  g_pairing_until_ms_dual = millis() + PAIRING_WINDOW_MS;
  ESP_LOGI(TAG, "Pairing window opened for eBike %d for %u min - discoverable for Flow app",
           slot + 1, (unsigned) (PAIRING_WINDOW_MS / 60000));
  // Re-advertise in pairing mode now (drop any private advertising first).
  // Only touch GAP once the stack is up; before sync on_stack_sync() handles it.
  if (g_ble_synced_dual) {
    ble_gap_adv_stop();
    start_advertising();
  }
}

void BoschEbikeLdiDual::stop_pairing(int slot) {
  // Only the slot that currently owns the window may close it.
  if (g_pairing_target_slot_dual != slot) return;
  g_pairing_until_ms_dual = 0;
  g_pairing_target_slot_dual = -1;
  ESP_LOGI(TAG, "Pairing window for eBike %d closed by user", slot + 1);
  if (g_ble_synced_dual) {
    ble_gap_adv_stop();
    start_advertising();  // drops to private reconnect advertising
  }
}

bool BoschEbikeLdiDual::is_pairing(int slot) {
  return pairing_window_open() && g_pairing_target_slot_dual == slot;
}

void BoschEbikeLdiDual::set_advertising_enabled(bool enabled) {
  g_adv_enabled_dual = enabled;
  ESP_LOGI(TAG, "Advertising master switch -> %s", enabled ? "ON" : "OFF");
  // Re-evaluate immediately (no effect while connected; advertising is off
  // during a connection and the new state applies on the next disconnect).
  // Guard on g_ble_synced_dual: the HA switch restores its persisted state during
  // early boot, before the NimBLE stack is up — calling GAP/the bond store then
  // crashes (Issue #41). on_stack_sync() applies the current g_adv_enabled_dual.
  if (g_ble_synced_dual && !this->any_connected()) {
    ble_gap_adv_stop();
    start_advertising();
  }
}

bool BoschEbikeLdiDual::advertising_enabled() { return g_adv_enabled_dual; }

}  // namespace bosch_ebike_ldi_dual
}  // namespace esphome

#endif  // USE_ESP32
