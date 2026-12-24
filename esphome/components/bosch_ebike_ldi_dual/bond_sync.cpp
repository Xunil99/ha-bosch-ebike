#include "bond_sync.h"

#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SYNC

#include "esphome/core/log.h"
#include "esphome/core/hal.h"
#include "esphome/core/helpers.h"
#include "esphome/components/network/util.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <new>

extern "C" {
#include "esp_mac.h"
#include "esp_random.h"
}

namespace esphome {
namespace bosch_ebike_ldi_dual {
namespace bond_sync {

static const char *const TAG = "bosch_ebike_ldi_dual.sync";

// Why this uses ESPHome's socket layer and not the `udp` component: `udp` takes
// IP literals at config time (cv.ip_address), so it cannot follow a peer whose
// address changes with DHCP or that is only known by name. The socket
// component is what `udp` itself sits on; it gives a non-blocking UDP socket
// that wakes the main loop, and Ipv4Resolve, an asynchronous lookup (lwIP DNS)
// that never blocks loop(). ESP-IDF's lwIP resolves "<name>.local" with a
// one-shot mDNS query when CONFIG_LWIP_DNS_SUPPORT_MDNS_QUERIES is on; that is
// the default in IDF 6.1 and ESPHome keeps it on unless
// `esp32: advanced: enable_lwip_mdns_queries: false` is set. The peer needs an
// mDNS responder for that to work (ESPHome's `mdns:` component has one).

// A resolved address is looked up again after this long. The old address keeps
// being used while the new lookup runs, and when it fails.
static constexpr uint32_t RESOLVE_TTL_MS = 5 * 60 * 1000;
static constexpr uint32_t SOCK_RETRY_MS = 10000;
static constexpr uint32_t RESOLVE_RETRY_MS = 30 * 1000;
static constexpr int MAX_RX_PER_LOOP = 4;

void BondSync::add_peer(const char *host) {
  std::unique_ptr<Peer> p(new Peer());
  p->host = host;
  this->peers_.push_back(std::move(p));
}

bool BondSync::begin() {
  uint8_t key[KEY_LEN];
  if (!parse_key_hex(this->key_hex_, key)) {
    ESP_LOGE(TAG, "Bond sync disabled: key is not 64 hex digits");
    return false;
  }
  if (psa_crypto_init() != PSA_SUCCESS) {
    ESP_LOGE(TAG, "Bond sync disabled: crypto init failed");
    return false;
  }
  this->rx_.reset(new (std::nothrow) uint8_t[MAX_DATAGRAM + 1]);
  if (!this->rx_) {
    ESP_LOGE(TAG, "Bond sync disabled: out of memory");
    return false;
  }
  // The station MAC is the "origin" of a change and breaks ties between two
  // bridges that change the same bike at once; it is the chip's own, not the
  // shared Bluetooth address that all bridges present.
  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  this->core_.set_identity(mac);
  this->core_.set_key(key);
  this->core_.set_interval_ms(this->interval_ms_);

  // The layout id and the size of the stored struct are part of the key: a
  // firmware with another layout then finds nothing (and says so, see
  // Core::ensure_baseline) instead of reading the old bytes as the new struct.
  const std::string pref_key = "bond_sync_table_v3/" + std::to_string(sizeof(Stored));
  this->pref_ = global_preferences->make_preference<Stored>(fnv1_hash(pref_key));
  Stored st;
  std::memset(&st, 0, sizeof st);
  Table t;
  bool loaded = false;
  if (this->pref_.load(&st) && st.count <= MAX_ENTRIES) {
    loaded = true;
    t.clock = st.clock;
    t.joined = st.joined != 0;
    t.applying = st.applying != 0;
    std::memcpy(t.apply_addr, st.apply_addr, ADDR_LEN);
    t.left_set = st.left_set != 0;
    t.left_hash = st.left_hash;
    t.apply_meta = st.apply_meta;
    for (uint32_t i = 0; i < st.count; i++) t.e.push_back(st.e[i]);
  }
  this->core_.load(t, loaded);
  this->enabled_ = true;
  return true;
}

void BondSync::dump_config() {
  ESP_LOGCONFIG(TAG, "  Bond sync: %s", this->enabled_ ? "on" : "off (see error above)");
  if (!this->enabled_) return;
  size_t tombs = 0;
  for (const Meta &m : this->core_.table().e) tombs += m.tomb;
  ESP_LOGCONFIG(TAG, "    Port: %u, resend every %us, clock %u, %u bike(s), %u deleted", (unsigned) this->port_,
                (unsigned) (this->interval_ms_ / 1000), (unsigned) this->core_.clock(),
                (unsigned) (this->core_.table().e.size() - tombs), (unsigned) tombs);
  ESP_LOGCONFIG(TAG, "    Generations: %s", this->sync_has_time_source() ? "wall clock (time_id)" : "counter only");
  for (const auto &p : this->peers_) ESP_LOGCONFIG(TAG, "    Peer: %s", p->host.c_str());
}

uint32_t BondSync::sync_unix_time() {
#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SYNC_TIME
  if (this->time_ != nullptr) {
    ESPTime t = this->time_->now();
    // Before the first SNTP answer the RTC holds some default date; it must not
    // be taken for the real time.
    if (t.is_valid() && t.timestamp > 0) return (uint32_t) t.timestamp;
  }
#endif
  return 0;
}

bool BondSync::sync_has_time_source() {
#ifdef USE_BOSCH_EBIKE_LDI_DUAL_SYNC_TIME
  return this->time_ != nullptr;
#else
  return false;
#endif
}

void BondSync::sync_random(uint8_t *out, size_t len) { esp_fill_random(out, len); }

bool BondSync::sync_send(uint32_t ip, const uint8_t *data, size_t len) {
  if (!this->sock_) return false;
  struct sockaddr_in sa {};
  sa.sin_family = AF_INET;
  sa.sin_port = htons(this->port_);
  sa.sin_addr.s_addr = ip;
  ssize_t w = this->sock_->sendto(data, len, 0, reinterpret_cast<struct sockaddr *>(&sa), sizeof sa);
  if (w != (ssize_t) len && this->send_log_.allow(millis(), 60 * 1000)) ESP_LOGD(TAG, "Send failed (errno %d)", errno);
  return w == (ssize_t) len;
}

bool BondSync::sync_save(const Table &t, bool flush) {
  Stored st;
  std::memset(&st, 0, sizeof st);
  st.clock = t.clock;
  st.joined = t.joined ? 1 : 0;
  st.applying = t.applying ? 1 : 0;
  std::memcpy(st.apply_addr, t.apply_addr, ADDR_LEN);
  st.left_set = t.left_set ? 1 : 0;
  st.left_hash = t.left_hash;
  st.apply_meta = t.apply_meta;
  if (t.e.size() > MAX_ENTRIES) ESP_LOGW(TAG, "Bond sync state has %u entries, only %u are saved", (unsigned) t.e.size(), (unsigned) MAX_ENTRIES);
  st.count = (uint32_t) std::min(t.e.size(), MAX_ENTRIES);
  for (uint32_t i = 0; i < st.count; i++) st.e[i] = t.e[i];
  const bool ok = this->pref_.save(&st);
  if (!ok) ESP_LOGW(TAG, "Could not save the sync state");
  // Pairings are rare, and a clock lost to a power cut would make the next
  // change lose against what the other bridges already hold: write it to flash
  // now instead of at the next ESPHome flash write interval.
  return ok && (!flush || global_preferences->sync());
}

void BondSync::sync_log(Level level, const char *msg) {
  switch (level) {
    case Level::DEBUG:
      ESP_LOGD(TAG, "%s", msg);
      break;
    case Level::INFO:
      ESP_LOGI(TAG, "%s", msg);
      break;
    case Level::WARN:
      ESP_LOGW(TAG, "%s", msg);
      break;
    case Level::ERROR:
      ESP_LOGE(TAG, "%s", msg);
      break;
  }
}

// ---- Socket and peers -------------------------------------------------------

bool BondSync::open_socket_(uint32_t now) {
  if (this->sock_) return true;
  if (!network::is_connected()) return false;
  if (this->sock_retry_pending_ && now - this->sock_tried_at_ < SOCK_RETRY_MS) return false;
  this->sock_retry_pending_ = true;
  this->sock_tried_at_ = now;
  // Registered with the main loop's select(), so incoming datagrams wake loop().
  auto sock = socket::socket_udp_loop_monitored(AF_INET, IPPROTO_IP);
  if (!sock) {
    ESP_LOGW(TAG, "Could not create the UDP socket (errno %d), retrying", errno);
    return false;
  }
  sock->setblocking(false);
  struct sockaddr_in sa {};
  sa.sin_family = AF_INET;
  sa.sin_port = htons(this->port_);
  sa.sin_addr.s_addr = htonl(INADDR_ANY);
  if (sock->bind(reinterpret_cast<struct sockaddr *>(&sa), sizeof sa) != 0) {
    ESP_LOGW(TAG, "Could not bind UDP port %u (errno %d), retrying", (unsigned) this->port_, errno);
    return false;
  }
  this->sock_ = std::move(sock);
  this->sock_retry_pending_ = false;
  ESP_LOGI(TAG, "Bond sync listening on UDP port %u", (unsigned) this->port_);
  return true;
}

void BondSync::service_peers_(uint32_t now) {
  if (!network::is_connected()) return;
  for (auto &up : this->peers_) {
    Peer &p = *up;
    if (!p.started && (!p.retry_pending || now - p.waits_since >= p.wait_ms)) {
      p.retry_pending = false;
      p.resolve.start(p.host.c_str(), this->port_, TAG);
      p.started = true;
    }
    if (p.resolve.ready()) {
      struct sockaddr_storage ss;
      socklen_t n = p.resolve.to_sockaddr(reinterpret_cast<struct sockaddr *>(&ss), sizeof ss, this->port_);
      if (n == sizeof(struct sockaddr_in)) {
        uint32_t a = reinterpret_cast<struct sockaddr_in *>(&ss)->sin_addr.s_addr;
        if (!p.have_addr || a != p.addr) {
          char ip[socket::SOCKADDR_STR_LEN];
          socket::format_sockaddr_to(reinterpret_cast<struct sockaddr *>(&ss), n,
                                     std::span<char, socket::SOCKADDR_STR_LEN>(ip));
          ESP_LOGI(TAG, "Peer %s is %s", p.host.c_str(), ip);
        }
        p.addr = a;
        p.have_addr = true;
      }
      // Look it up again later; the stored address stays in use meanwhile.
      p.resolve.forget();
      p.started = false;
      p.retry_pending = true;
      p.waits_since = now;
      p.wait_ms = RESOLVE_TTL_MS;
    } else if (p.resolve.consume_failure()) {
      if (!p.have_addr) ESP_LOGW(TAG, "Could not resolve peer %s, retrying", p.host.c_str());
      p.started = false;
      p.retry_pending = true;
      p.waits_since = now;
      p.wait_ms = RESOLVE_RETRY_MS;
    }
  }
}

// ---- Receive ----------------------------------------------------------------

void BondSync::receive_(uint32_t now) {
  for (int i = 0; i < MAX_RX_PER_LOOP; i++) {
    // ready() only reports new data if the previous burst was read to the end;
    // after stopping at the cap, read again without asking.
    if (!this->rx_more_ && !this->sock_->ready()) break;
    struct sockaddr_storage from;
    socklen_t from_len = sizeof from;
    ssize_t n = this->sock_->recvfrom(this->rx_.get(), MAX_DATAGRAM + 1, reinterpret_cast<struct sockaddr *>(&from),
                                      &from_len);
    if (n < 0) {
      this->rx_more_ = false;
      break;
    }
    this->rx_more_ = true;
    uint32_t src_ip = 0;
    if (from.ss_family == AF_INET && from_len >= sizeof(struct sockaddr_in))
      src_ip = reinterpret_cast<const struct sockaddr_in *>(&from)->sin_addr.s_addr;
    char src[socket::SOCKADDR_STR_LEN];
    socket::format_sockaddr_to(reinterpret_cast<struct sockaddr *>(&from), from_len,
                               std::span<char, socket::SOCKADDR_STR_LEN>(src));
    this->core_.on_datagram(now, src_ip, src, this->rx_.get(), (size_t) n);
  }
}

// ---- Main loop --------------------------------------------------------------

void BondSync::loop() {
  if (!this->enabled_ || !this->host_->sync_ready()) return;
  const uint32_t now = millis();

  // The baseline and the change detection do not need the network: a pairing
  // right after boot must count as a change even if wifi is not up yet. Only
  // sending and receiving wait for the socket.
  this->core_.ensure_baseline(now);
  if (!this->core_.baseline_done()) return;

  this->service_peers_(now);
  const bool online = this->open_socket_(now);
  if (online) this->receive_(now);
  this->core_.loop(now, online, network::is_connected());
}

}  // namespace bond_sync
}  // namespace bosch_ebike_ldi_dual
}  // namespace esphome

#endif  // USE_BOSCH_EBIKE_LDI_DUAL_SYNC
