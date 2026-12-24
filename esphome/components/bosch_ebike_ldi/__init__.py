"""Bosch eBike Live Data Interface (LDI) BLE Bridge - ESPHome External Component."""
import logging
import re

from esphome import core
import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import time as time_
from esphome.components.esp32 import add_idf_sdkconfig_option
from esphome.const import CONF_FRAMEWORK, CONF_ID, CONF_PORT, CONF_TIME_ID
import esphome.final_validate as fv

try:
    # ESPHome >= 2026.9.0 excludes the ESP-IDF "bt" component from the build
    # by default (compile-time optimization) unless something asks for it
    # back via this call - without it, esp_bt.h is no longer on the include
    # path at all and the build fails with "esp_bt.h: No such file or
    # directory" (issue #81), even though every CONFIG_BT_* sdkconfig option
    # below is still set correctly; sdkconfig options and which component
    # directories get compiled are now two separate mechanisms. Older
    # ESPHome versions never excluded "bt" in the first place, so this
    # import fails there and the call is simply skipped.
    from esphome.components.esp32 import request_bluetooth
except ImportError:
    request_bluetooth = None

_LOGGER = logging.getLogger(__name__)

CODEOWNERS = ["@Xunil99"]
DEPENDENCIES = ["esp32"]


def AUTO_LOAD(config=None):
    """socket + network only for the optional bond sync (shared_identity: sync).

    The sync runs on ESPHome's own socket layer. A call without a config (the
    tools that list what a component may load) gets the full set.
    """
    load = ["binary_sensor", "sensor"]
    if config is None or CONF_SYNC in (config.get(CONF_SHARED_IDENTITY) or {}):
        load += ["socket", "network"]
    return load


MULTI_CONF = False

bosch_ebike_ldi_ns = cg.esphome_ns.namespace("bosch_ebike_ldi")
BoschEbikeLdi = bosch_ebike_ldi_ns.class_("BoschEbikeLdi", cg.Component)

CONF_DEVICE_NAME = "device_name"
CONF_SHARED_IDENTITY = "shared_identity"
CONF_BT_ADDRESS = "bt_address"
CONF_BONDS = "bonds"
CONF_SYNC = "sync"
CONF_KEY = "key"
CONF_PEERS = "peers"
CONF_INTERVAL = "interval"
DEFAULT_SYNC_PORT = 18600
MAX_SYNC_PEERS = 8  # bond_sync_proto.h sizes nothing by this; it just keeps the YAML sane

DEFAULT_MAX_BONDS = 3  # ESP-IDF's default for CONFIG_BT_NIMBLE_MAX_BONDS

# Marks the value as sensitive for `esphome config` and frontends. The console
# output only conceals a literal value with terminal codes, so SHARED_IDENTITY.md
# tells users to use !secret (then only the name is printed). Older ESPHome
# versions lack cv.sensitive.
_sensitive = getattr(cv, "sensitive", lambda validator: validator)

# Export format v1 (see SHARED_IDENTITY.md): "v1;" + bonds joined by ";", each
# "<slot 0|1>:<peer record hex>:<own record hex>", a record being exactly 71
# bytes = 142 lowercase hex digits. Checking this at config time turns a
# truncated paste into a clear error instead of a silent no-op at boot.
_BOND = r"[01]:[0-9a-f]{142}:[0-9a-f]{142}"
_BONDS_RE = re.compile(rf"^v1;{_BOND}(;{_BOND})*$")


def _bt_address(value):
    mac = cv.mac_address(value)
    # A Bluetooth public address is an IEEE address, so the multicast bit must
    # be clear. (ESP-IDF itself only enforces this for the base MAC, but a
    # multicast address would be rejected or ignored by peers.)
    if mac.parts[0] & 0x01:
        raise cv.Invalid(
            f"{mac} is a multicast address (lowest bit of the first octet is set); "
            "use the bridge's own Bluetooth address from its log"
        )
    return mac


def _check_record(rec, idx, what):
    """Same acceptance rules as blob_to_sec() in the firmware."""
    flags = rec[70]
    if rec[0] > 1:
        raise cv.Invalid(f"bond {idx}: {what} record has an invalid address type")
    if rec[7] > 16:
        raise cv.Invalid(f"bond {idx}: {what} record has an invalid key size")
    if flags & 0xE0:
        raise cv.Invalid(f"bond {idx}: {what} record has unknown flag bits")
    if not flags & 0x07:
        raise cv.Invalid(f"bond {idx}: {what} record contains no key")


def _bonds(value):
    value = cv.string_strict(value).strip()
    if not _BONDS_RE.match(value):
        raise cv.Invalid(
            "bonds must be the 'v1;...' text after 'SHARED_BONDS: ' from the export "
            "log line (is it truncated? raise logger: tx_buffer_size)"
        )
    # The format matches; now repeat the checks the firmware does at boot, so
    # `esphome config` rejects everything the firmware would refuse to import.
    peers = set()
    for idx, bond in enumerate(value[3:].split(";")):
        slot, peer_hex, our_hex = bond.split(":")
        peer, our = bytes.fromhex(peer_hex), bytes.fromhex(our_hex)
        _check_record(peer, idx, "peer")
        _check_record(our, idx, "own")
        if peer[:7] != our[:7]:
            raise cv.Invalid(
                f"bond {idx}: peer and own record belong to different addresses"
            )
        if peer[:7] in peers:
            raise cv.Invalid(f"bond {idx} repeats an earlier peer address")
        peers.add(peer[:7])
    return value


_SYNC_KEY_RE = re.compile(r"^[0-9a-fA-F]{64}$")
# A DNS or mDNS name or an IPv4 literal; no IPv6 (the resolver behind it is
# IPv4 only) and nothing that could be taken for a URL or a host:port pair.
_SYNC_PEER_RE = re.compile(r"^[A-Za-z0-9]([A-Za-z0-9._-]{0,251}[A-Za-z0-9])?$")


def _sync_key(value):
    value = cv.string_strict(value).strip()
    # The value itself is never echoed: it is a secret.
    if not _SYNC_KEY_RE.match(value):
        raise cv.Invalid(
            "sync key must be exactly 64 hex digits (an AES-256 key, the same on "
            "all bridges); make one with: openssl rand -hex 32"
        )
    return value


def _sync_peer(value):
    value = cv.string_strict(value).strip()
    if not _SYNC_PEER_RE.match(value):
        raise cv.Invalid(
            f"'{value}' is not an IPv4 address, DNS name or mDNS name (name.local)"
        )
    return value


def _sync_peers(value):
    peers = cv.All(cv.ensure_list(_sync_peer), cv.Length(min=1, max=MAX_SYNC_PEERS))(
        value
    )
    if len({p.lower() for p in peers}) != len(peers):
        raise cv.Invalid("sync peers contains the same entry twice")
    return peers


SYNC_SCHEMA = cv.Schema(
    {
        cv.Required(CONF_KEY): _sensitive(_sync_key),
        cv.Required(CONF_PEERS): _sync_peers,
        cv.Optional(CONF_PORT, default=DEFAULT_SYNC_PORT): cv.port,
        # Without it, generations are plain counters (causal order only); with
        # it they follow the wall clock (see SHARED_IDENTITY.md).
        cv.Optional(CONF_TIME_ID): cv.use_id(time_.RealTimeClock),
        cv.Optional(CONF_INTERVAL, default="60s"): cv.All(
            cv.positive_time_period_milliseconds,
            cv.Range(min=core.TimePeriod(seconds=5), max=core.TimePeriod(hours=1)),
        ),
    }
)


def _shared_identity(value):
    value = SHARED_IDENTITY_SCHEMA(value or {})
    if not value:
        _LOGGER.warning(
            "shared_identity is empty: it only makes the bridge log its Bluetooth address; set bt_address and/or bonds"
        )
    elif CONF_SYNC in value and CONF_BT_ADDRESS not in value:
        # Syncing bonds between bridges only makes sense when they present the
        # same Bluetooth address; with the chip's own address the bike would
        # not accept the synced bonds anyway.
        raise cv.Invalid(
            "shared_identity: sync needs bt_address (all bridges must present "
            "the same Bluetooth address)"
        )
    elif CONF_BONDS in value and CONF_BT_ADDRESS not in value:
        _LOGGER.warning(
            "shared_identity has bonds but no bt_address: the imported bonds only "
            "work if this bridge already uses the address they were made for"
        )
    return value


SHARED_IDENTITY_SCHEMA = cv.Schema(
    {
        cv.Optional(CONF_BT_ADDRESS): _bt_address,
        cv.Optional(CONF_BONDS): _sensitive(_bonds),
        cv.Optional(CONF_SYNC): SYNC_SCHEMA,
    }
)


def _sync_requirements(config):
    """Version check, network and socket accounting for the optional bond sync."""
    if CONF_SYNC not in config.get(CONF_SHARED_IDENTITY, {}):
        return config
    from esphome.components import network, socket

    # First, so that an older ESPHome gets this message and not an AttributeError.
    if not hasattr(network, "require_ipv4") or not hasattr(socket, "require_ipv4_resolve"):
        raise cv.Invalid(
            "shared_identity: sync needs ESPHome 2026.12 or newer (asynchronous "
            "name lookup in the socket component)"
        )
    network.require_ipv4("bosch_ebike_ldi: shared_identity: sync")(config)
    socket.consume_sockets(1, "bosch_ebike_ldi", socket.SocketType.UDP)(config)
    return config


def _final_validate(config):
    """Refuse more bonds than the bridge can store."""
    full = fv.full_config.get()
    if CONF_SYNC in config.get(CONF_SHARED_IDENTITY, {}) and "wifi" not in full and "ethernet" not in full:
        raise cv.Invalid("shared_identity: sync needs wifi or ethernet")
    bonds = config.get(CONF_SHARED_IDENTITY, {}).get(CONF_BONDS)
    if bonds is None:
        return config
    count = bonds.count(";")
    options = (
        fv.full_config.get()
        .get("esp32", {})
        .get(CONF_FRAMEWORK, {})
        .get("sdkconfig_options", {})
    )
    try:
        room = int(options.get("CONFIG_BT_NIMBLE_MAX_BONDS", DEFAULT_MAX_BONDS))
    except (TypeError, ValueError):
        return config  # not a plain number: the ESP-IDF build reports it
    if count > room:
        raise cv.Invalid(
            f"bonds holds {count} bonds but the bridge can store only {room}; raise "
            "CONFIG_BT_NIMBLE_MAX_BONDS in the esp32 framework's sdkconfig_options",
            path=[CONF_SHARED_IDENTITY, CONF_BONDS],
        )
    return config


CONFIG_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(BoschEbikeLdi),
            cv.Optional(CONF_DEVICE_NAME, default="HA eBike Bridge"): cv.string,
            cv.Optional(CONF_SHARED_IDENTITY): _shared_identity,
        }
    ).extend(cv.COMPONENT_SCHEMA),
    _sync_requirements,
)

FINAL_VALIDATE_SCHEMA = _final_validate


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    cg.add(var.set_device_name(config[CONF_DEVICE_NAME]))

    if CONF_SHARED_IDENTITY in config:
        shared = config[CONF_SHARED_IDENTITY]
        # Everything of the feature is compiled only behind this define.
        cg.add_define("USE_BOSCH_EBIKE_LDI_SHARED_IDENTITY")
        if CONF_BT_ADDRESS in shared:
            cg.add(var.set_shared_bt_address(*shared[CONF_BT_ADDRESS].parts))
        if CONF_BONDS in shared:
            cg.add(var.set_shared_bonds(shared[CONF_BONDS]))
        if CONF_SYNC in shared:
            from esphome.components import socket

            sync = shared[CONF_SYNC]
            cg.add_define("USE_BOSCH_EBIKE_LDI_SYNC")
            # Compiles ESPHome's asynchronous IPv4 lookup (name or literal).
            socket.require_ipv4_resolve()
            cg.add(var.set_sync_key(sync[CONF_KEY]))
            for peer in sync[CONF_PEERS]:
                cg.add(var.add_sync_peer(peer))
            cg.add(var.set_sync_port(sync[CONF_PORT]))
            cg.add(var.set_sync_interval_ms(sync[CONF_INTERVAL].total_milliseconds))
            if CONF_TIME_ID in sync:
                cg.add_define("USE_BOSCH_EBIKE_LDI_SYNC_TIME")
                cg.add(var.set_sync_time(await cg.get_variable(sync[CONF_TIME_ID])))

    # ESP-IDF only - NimBLE is the host stack we depend on
    cg.add_build_flag("-DBOSCH_EBIKE_LDI_NIMBLE")

    # Issue #81: keep the ESP-IDF "bt" component in the build on ESPHome
    # versions that exclude it by default. No-op on older ESPHome.
    if request_bluetooth is not None:
        request_bluetooth()

    # NimBLE sdkconfig requirements (issue #59): declare these ourselves so
    # the bridge builds and runs correctly out of the box, instead of users
    # having to discover and copy this exact block into their own YAML by
    # trial and error - core components like esp32_ble_tracker do the same.
    # Matches the block every example/factory YAML in this repo already
    # sets manually. The three CONFIG_BTDM_CTRL_MODE_* options are
    # deliberately left out here: they only exist on dual-mode (BT Classic +
    # BLE) chips like the classic ESP32, not on BLE-only ones (C3/C6/S3),
    # so those stay in each YAML's own esp32: block instead.
    add_idf_sdkconfig_option("CONFIG_BT_ENABLED", True)
    add_idf_sdkconfig_option("CONFIG_BT_NIMBLE_ENABLED", True)
    add_idf_sdkconfig_option("CONFIG_BT_BLUEDROID_ENABLED", False)
    add_idf_sdkconfig_option("CONFIG_BT_CONTROLLER_ENABLED", True)
    add_idf_sdkconfig_option("CONFIG_BT_NIMBLE_MAX_CONNECTIONS", 1)
    add_idf_sdkconfig_option("CONFIG_BT_NIMBLE_ROLE_PERIPHERAL", True)
    add_idf_sdkconfig_option("CONFIG_BT_NIMBLE_ROLE_BROADCASTER", True)
    add_idf_sdkconfig_option("CONFIG_BT_NIMBLE_ROLE_CENTRAL", True)
    add_idf_sdkconfig_option("CONFIG_BT_NIMBLE_ROLE_OBSERVER", True)
    add_idf_sdkconfig_option("CONFIG_BT_NIMBLE_SM_LEGACY", False)
    add_idf_sdkconfig_option("CONFIG_BT_NIMBLE_SM_SC", True)
    add_idf_sdkconfig_option("CONFIG_BT_NIMBLE_NVS_PERSIST", True)
    add_idf_sdkconfig_option("CONFIG_BT_NIMBLE_ATT_PREFERRED_MTU", 247)
