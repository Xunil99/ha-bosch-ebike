# Several bridges, one accessory: shared Bluetooth identity

This describes the optional **shared identity** setup for people who park their
eBike in more than one place (garage, cellar, office, holiday home) and want a
bridge at each spot. It is an addition to the standard bridge setup
([`example-bridge.yaml`](example-bridge.yaml) or
[`factory-dual.yaml`](factory-dual.yaml)), not a replacement. Without a
`shared_identity:` block nothing changes.

Config keys: `shared_identity: bt_address` and `shared_identity: bonds` on
`bosch_ebike_ldi` (one bike) and `bosch_ebike_ldi_dual` (two bikes). Both
components use the same keys and the same export format, so a bond exported
from one can be imported into the other.

---

## The problem

The bike is the Bluetooth *central*: it connects to the bridge, not the other
way round. After pairing, the bike remembers **one** bridge: its Bluetooth
address plus the bond keys. It only ever reconnects to that device. A second
bridge in another room has a different address and no keys, so the bike ignores
it, and pairing it there would make the bike forget the first one.

## How it works

All bridges present the **same Bluetooth address and the same bond records**.
To the bike they are one single accessory that happens to exist in several
places. Whichever bridge is in range answers when the bike reconnects.

- `bt_address` makes a bridge use a fixed Bluetooth address instead of the one
  derived from its own chip.
- `bonds` copies the bond records (the keys the bike and the bridge agreed on
  while pairing) into a bridge's bond store at boot.

You pair **once**, on one bridge, then export its bond and import it on the
others.

## Step by step

1. **Pair the bike with the first bridge** as usual (Flow app, pairing window).
   If it is already paired, skip this.
2. **Find the bridge's Bluetooth address** in its log, printed once after the
   BLE stack starts:

   ```
   [I][bosch_ebike_ldi:...]: Bluetooth address: 0a:eb:1c:00:00:01
   ```

   It is also shown in the device's config dump at the start of the log.

   The feature is compiled in only when the YAML has a `shared_identity:` key,
   so a bridge without it does not print this line (and its firmware is the same
   size as before this feature). To get the line, add an empty
   `shared_identity:` to the bridge for one flash (ESPHome warns that it does
   nothing else).

   Take the address from this log line only. Your router shows the bridge's
   **Wi-Fi** address, which is a different one: with that as `bt_address` the
   bridge becomes a stranger to the bike and the existing bond is lost.
3. **Set `bt_address` on all bridges**, including the first, to that value
   (`0A:EB:1C:00:00:01` below is only an example, use the address from your log).
   Using the first bridge's *current* address means the existing bond stays
   valid and nothing has to be re-paired:

   ```yaml
   bosch_ebike_ldi_dual:
     id: ebike_dual_bridge
     shared_identity:
       bt_address: "0A:EB:1C:00:00:01"
   ```

   Flash the first bridge with this change. Its address does not change, so the
   bike still connects.
4. **Close the log to others first.** The export in the next step writes the
   bond keys into the device log in clear text, and the log does not only go to
   you (see [Who can read the export line](#who-can-read-the-export-line)):
   - `web_server:` shows the log to everyone on the network. Set `auth:` or
     remove `web_server:` for the export. `example-bridge.yaml` has it on
     **without** a password.
   - `mqtt:` publishes the log to the broker, **retained**, unless you turn it
     off. Set `log_topic: null`.
5. **Add an export button** to the bridge that holds the bonds (see the
   commented example in `example-bridge.yaml` / `factory-dual.yaml`):

   ```yaml
   button:
     - platform: template
       name: "Export Bonding"
       on_press:
         then:
           - lambda: 'id(ebike_dual_bridge).export_bonds();'
   ```

   `export_bonds()` is only implemented in a build that has a `shared_identity:`
   block (it is configured on that bridge anyway, see step 3). Called without it,
   the lambda still compiles but only logs a warning.

   Raise the logger buffer so the line is not cut off. One bond is about 300
   characters, two bikes about 600, and the default is 512:

   ```yaml
   logger:
     tx_buffer_size: 1024
   ```
6. **Press the button** and read the log (ESPHome dashboard, `esphome logs`).
   It prints a warning and then one line, both at WARN level so they also show
   with `logger: level: WARN`:

   ```
   [W][bosch_ebike_ldi_dual:...]: SHARED_BONDS: v1;0:3f9a...:b21c...;1:...
   ```
7. **Put everything after `SHARED_BONDS: `** (starting with `v1;`) into your
   `secrets.yaml`:

   ```yaml
   ebike_shared_bonds: "v1;0:3f9a...:b21c...;1:..."
   ```
8. **Use it on every bridge, the first one included, and take the export button
   out again** (it would let anybody who can press it in Home Assistant or on the
   web page print the keys again). The first bridge already
   holds the bond, but it needs the same `bonds` value so that later changes
   reach all bridges the same way (see "Re-pairing" below):

   ```yaml
   bosch_ebike_ldi_dual:
     id: ebike_dual_bridge
     shared_identity:
       bt_address: "0A:EB:1C:00:00:01"
       bonds: !secret ebike_shared_bonds
   ```

   Flash them. At boot each bridge logs
   `Shared identity: imported N bond(s), M written`. It writes to flash only
   what is missing or different, so boots with an unchanged list write nothing.

A malformed or truncated `bonds` string is rejected when you run
`esphome config`/`compile`: the format, the record contents (address type, key
size, flag bits, at least one key, peer and own record for the same address)
and duplicates are checked the same way the firmware checks them at boot, so a
bad paste cannot get as far as a bridge.

### What happens to bonds already on the bridge

The bridge remembers a hash of the `bonds` string it imported last.

- **New string** (you deployed a fresh export): the YAML wins. Records that
  differ from the local ones are replaced, each logged as a warning
  (`local bond for ... differs from configured bonds, replacing`).
  On the two-bike component the new string can push a bike out of its eBike
  slot. Its bond stays in the store and takes one of the places there (3 by
  default). While both slots belong to other bikes, the bridge drops it when it
  connects; as soon as a slot is free, it takes that one. Clearing the bond of
  a single slot does not remove the leftover bond; clearing all bonds
  (`clear_bonding()` without a slot) does.
- **Same string as on the last boot**: only *missing* bonds are written. A
  local bond that differs is kept (the bike was re-paired on this bridge
  since), with the warning `local bond for ... is newer than configured bonds,
  keeping it; re-export and update all bridges`. On the two-bike component a
  missing bond is written only if its eBike slot is free: a bike you paired to
  that slot in the meantime keeps it, and the bridge logs `not importing the
  bond for ..., eBike N is a different bike now`.

If writing a bond from a new string fails, the string counts as new again on the
next boot, which retries it. A full bond store is the exception: that bond is left out (error in
the log) and added on a later boot once there is room, without touching the
other bonds. `bonds` with more bonds than the bridge can store
(`CONFIG_BT_NIMBLE_MAX_BONDS`, 3 by default) is already rejected by
`esphome config`.

The hash preference is written with ESPHome's normal flash write interval (not
immediately). If a bike is re-paired on a bridge within the first minute after
a new blob was deployed and the power is lost before the hash reaches flash,
the next boot sees a "new" blob and overwrites that re-pairing once more.

### Re-pairing and revoking

Bonds exist once per pairing. After **any** re-pairing, `clear_bonding` or
suspected leak: re-export on the bridge that has the new bond, put the new line
into `secrets.yaml` and flash **every** bridge. A leaked key is only gone once
all bridges carry the new blob; as long as one bridge still imports the old
keys, they remain usable against it.

`clear_bonding` on a bridge that imports `bonds` removes the imported bonds
too. After a reboot they come back, because the same blob re-adds every record
that is *missing* (only differing local records are kept, and on the two-bike
component a slot that another bike has taken since). To get rid of a bond
for good, take it out of `bonds` (or remove `bonds`) on that bridge as well.

Both keys are optional and independent. `bt_address` alone is what the bridge
needs *before* the export (steps 3 to 6). `bonds` without `bt_address` only
works if the bridge already uses the address the bonds were made for, and the
config check warns about it.

## Firmware size

Everything in this document is compiled in only when it is configured. A
bridge without `shared_identity:` builds to the same image as before this
feature (measured: identical flash and static RAM on ESP32, +2 bytes flash on
ESP32-C3). Measured with ESPHome 2026.12.2 (ESP-IDF 6.1.1), the same YAML with
only these options changed, differences against a build without the feature:

| Configured | Dual, ESP32 | Single, ESP32 | Dual, ESP32-C3 |
|---|---|---|---|
| nothing | 0 | 0 | +2 B flash |
| `shared_identity` (`bt_address`, `bonds`) | +4.7 KiB flash, +32 B RAM | +4.5 KiB flash, +40 B RAM | +5.2 KiB flash, +32 B RAM |

RAM is static RAM as reported by the build; 1 KiB = 1024 bytes.

## Who can read the export line

`export_bonds()` logs the long-term key (LTK), the identity key (IRK) and, if
present, the signing key (CSRK) of every bond in clear text, at WARN level. The
line goes wherever the device's log goes:

- **`web_server:`** has a log view. Without `auth:` everyone on the network can
  read it. `example-bridge.yaml` switches `web_server:` on without `auth:`.

  ```yaml
  web_server:
    port: 80
    auth:
      username: admin
      password: !secret web_password
  ```
- **`mqtt:`** publishes the log to `<topic_prefix>/debug` by default, and the
  message is **retained**: the broker keeps the last line and hands it to every
  later subscriber. Turn the log topic off on every bridge you export from:

  ```yaml
  mqtt:
    log_topic: null
  ```

  If you exported with the log topic on, delete the retained message on the
  broker (publish an empty retained message to that topic).
- Anything else that collects logs: the ESPHome dashboard, `syslog:`, a log you
  copy into a bug report.

Set this up before you press the button, and **remove the button again** once you
have the line. If the keys may have been seen, re-pair the bike and
export again (see "Re-pairing and revoking").

## Things to know

- **The export line is a secret.** It contains the bond keys; anybody with it
  and a Bluetooth adapter near your bike could impersonate your bridge. Treat
  it like a password. The `bonds` value is also compiled into the
  firmware as a plain string, so it is present in the generated `main.cpp`, in
  the firmware `.bin`, in OTA images, in the build cache and in the
  dashboard's firmware download. Do not share any of those, and keep the value
  in `secrets.yaml`, not in YAML you share. With `!secret`,
  `esphome config` prints only the name of the secret. A value written directly
  into the YAML is at best concealed on the screen (newer ESPHome versions) and
  is still there when you copy the output, and it is printed in full when the
  config check fails, so never post that. If it leaked, see "Re-pairing and
  revoking" above.
- **Pair on one bridge only.** Never pair the bike separately on a second
  bridge: that creates different keys, and the bridges would no longer match.
- **Switch the other bridges off while you pair.** Every bridge opens a pairing
  window for a few minutes after it starts, and with a shared address the bike
  cannot tell them apart: it might pair with the wrong one.
- **Bridges that import do not delete.** A bridge keeps local bonds that are
  not in the list. A bridge that was paired by itself before still holds that
  old bond; clear it (`clear_bonding`) if you want it to carry the shared
  identity only.
- **The slot is part of the bond** on the two-bike component: an exported bond
  records whether it is eBike 1 or 2, so the same bike keeps the same entities
  on every bridge. The two-bike component rejects a blob that uses a slot
  twice and, on import, moves a slot's address assignment to the imported bike
  (it releases the other slot if that held the same address, and warns when it
  overwrites a different one).
- **Single-bike and two-bike blobs are interchangeable with one limit.** A
  single-bike bridge imports all bonds of a blob (the bond store holds several)
  but only ever connects one bike at a time. A blob exported from a single-bike
  bridge works on a two-bike one only with exactly one bond (a single-bike
  export marks every bond as slot 0).
- **Other stored data is not copied.** NimBLE also stores notification
  subscriptions (CCCD records). They are not part of the blob; this bridge
  re-enables the notifications on every connection anyway, so nothing is lost.
- **Two bridges in range at the same time** both advertise under the same
  address, and the bike connects to either of them; you cannot choose which. In
  a hardware test (two two-bike bridges, two bikes) the bikes reconnected each
  time without pairing again. Expect a short detour if the bridge already serves
  the other bike: the two-bike component drops a second bike whose connection
  setup takes longer than 2.5 seconds, and the bike then tries again, there or
  at the other bridge.
- **A bridge with a shared address can no longer be a `bluetooth_proxy`**, as
  before for this component: it owns the Bluetooth radio.
- **Choose the address carefully.** Each ESP32 has its own factory address; the
  shared one has to be unique among *your* devices and must have the lowest bit
  of the first octet cleared (unicast). Reusing the address of the first bridge
  is the safe choice.

## Home Assistant: one device per bridge

Each bridge is a separate ESPHome device, so each reports its own sensors. The
bike is connected to exactly one of them at a time (or none). To get a single
set of sensors, combine them with a trigger-based template sensor (Home
Assistant 2024.10 or newer syntax). It restores its last value after a restart,
updates when a bridge reports a new battery value or when a bridge's connected
sensor turns on, and takes the value only from a bridge that currently has the
bike connected, so it keeps its last value while the bike is out of range of
every bridge. The entity ids are examples; use your own:

```yaml
template:
  - triggers:
      - trigger: state
        entity_id: sensor.bridge_garage_ebike_battery_soc
        id: garage
      - trigger: state
        entity_id: binary_sensor.bridge_garage_ebike_connected
        to: "on"
        id: garage
      - trigger: state
        entity_id: sensor.bridge_cellar_ebike_battery_soc
        id: cellar
      - trigger: state
        entity_id: binary_sensor.bridge_cellar_ebike_connected
        to: "on"
        id: cellar
    sensor:
      - name: "eBike battery"
        unique_id: ebike_battery_combined
        unit_of_measurement: "%"
        device_class: battery
        state_class: measurement
        state: >
          {% set bridges = {
            'garage': ['binary_sensor.bridge_garage_ebike_connected',
                       'sensor.bridge_garage_ebike_battery_soc'],
            'cellar': ['binary_sensor.bridge_cellar_ebike_connected',
                       'sensor.bridge_cellar_ebike_battery_soc'],
          } %}
          {% set conn, soc = bridges[trigger.id] %}
          {% if is_state(conn, 'on') and states(soc) | is_number %}
            {{ states(soc) }}
          {% else %}
            {{ this.state if this.state | is_number else none }}
          {% endif %}
```

The same pattern works for the other sensors (odometer, charger connected, ...)
and for the connected state itself (`on` if any bridge reports `on`).
