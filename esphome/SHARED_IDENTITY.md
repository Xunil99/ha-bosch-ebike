# Several bridges, one accessory: shared Bluetooth identity

This describes the optional **shared identity** setup for people who park their
eBike in more than one place (garage, cellar, office, holiday home) and want a
bridge at each spot. It is an addition to the standard bridge setup
([`example-bridge.yaml`](example-bridge.yaml) or
[`factory-dual.yaml`](factory-dual.yaml)), not a replacement. Without a
`shared_identity:` block nothing changes.

Config keys: `shared_identity: bt_address`, `shared_identity: bonds` and
`shared_identity: sync` on `bosch_ebike_ldi` (one bike) and
`bosch_ebike_ldi_dual` (two bikes). Both components use the same keys and the
same export format, so a bond exported from one can be imported into the other.
`bonds` moves the keys by hand (export, `secrets.yaml`, reflash);
[`sync`](#automatic-sync-between-bridges) lets the bridges do that themselves
at runtime. Both ways can be combined.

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

To pair a bike again that the bridge already knows, keep this order:

1. **Clear the bike's bond on the bridge.** On the two-bike component this is the
   per-bike button ("eBike N Bond löschen"). On the one-bike component "eBike
   Clear Bonding" clears all bonds the bridge has stored.
   - With `sync:` this clears the bond on all bridges (on one that is off or has
     the bike connected, later).
   - Without `sync:` the other bridges keep the old bond: switch them off while
     you pair, then flash them with the new `bonds` (see below). Do not restart the bridge you cleared before the new
     pairing is done if it imports `bonds`, because the import brings the old
     bond back.
2. Remove the accessory in the Flow app.
3. Open the pairing window on the bridge (two-bike component: the pairing switch
   of the same eBike) and add the accessory in the Flow app again. Open it last:
   the window closes as soon as the bike connects.

If the bond is removed only in the Flow app, the bridge still has the old one.
In a test the bike then connected and dropped the link again every few seconds,
and no pairing took place until the bond was cleared on the bridge too.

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

With [automatic sync](#automatic-sync-between-bridges) switched on, the
bridges pass a re-pairing on by themselves and none of the above needs a reflash.

The keys `bt_address` and `bonds` are optional and independent. `bt_address` alone is what the bridge
needs *before* the export (steps 3 to 6). `bonds` without `bt_address` only
works if the bridge already uses the address the bonds were made for, and the
config check warns about it.

## Automatic sync between bridges

The manual path above (export, `secrets.yaml`, reflash every bridge) is needed
again after every re-pairing. With `sync:` the bridges on the same network pass
their bonds to each other at runtime instead: after a (re-)pairing on any
bridge, the others normally have the new keys a few seconds later (see "How
long it takes" below), without reflash or reboot. Without a `sync:` block
nothing changes and none of this code is compiled in. The same holds for the
rest of the feature: without a `shared_identity:` key nothing of it is in the
firmware (`USE_BOSCH_EBIKE_LDI[_DUAL]_SHARED_IDENTITY`, which `sync:` implies).

```yaml
time:                            # optional but recommended, see "Generations"
  - platform: sntp
    id: sntp_time

bosch_ebike_ldi_dual:            # or bosch_ebike_ldi
  shared_identity:
    bt_address: "0A:EB:1C:00:00:01"       # the address of your first bridge (see its log)
    bonds: !secret ebike_shared_bonds     # optional seed, see "Sync and the bonds option"
    sync:
      key: !secret ebike_sync_key         # 64 hex digits = AES-256 key, same on all bridges (use !secret)
      peers:                              # the OTHER bridges
        - ebike-bridge-2.local
        - 192.168.1.21
      port: 18600                         # optional, default 18600, same on all bridges
      interval: 60s                       # optional, how often the entries are sent again
      time_id: sntp_time                  # optional, see "Generations"
```

- `key`: make one with `openssl rand -hex 32` and put it in `secrets.yaml`
  (`!secret`, as for `bonds`; then `esphome config` prints only the name of the
  secret). All bridges need the same key.
- `peers`: the other bridges, as IPv4 address, DNS name or mDNS name
  (`name.local`). At least one. Each bridge lists the others (it may list
  itself; it recognises and drops its own datagrams). A bridge also accepts
  datagrams from a bridge that is not in its list, as long as the key matches,
  so a one-way list works, but then only one direction is pushed.
- `time_id`: a `time:` component (SNTP, Home Assistant, ...). Optional, but
  recommended on all bridges (see "Generations").
- `sync` requires `bt_address` (it is an error without): bridges that present
  different Bluetooth addresses cannot share a bond.
- It needs ESPHome 2026.12 or newer (the asynchronous name lookup of the
  `socket` component; older versions stop with an error that says so) and wifi
  or ethernet. It carries at most 4 bonds, so
  `CONFIG_BT_NIMBLE_MAX_BONDS` must not be set higher than 4 (the default is 3;
  the build stops with an error otherwise).
- Do not mix the one-bike and the two-bike component in one sync group: the
  slots mean different things. The datagram says which component it comes from,
  and a bridge ignores (and logs, at most once a minute) datagrams of the other
  kind.

### How it works

The bridges merge **per bike**; nobody replaces the whole set of another bridge.
Each bonded bike (identified by its Bluetooth identity address) has a small
version record next to it:

- `gen`: the generation, a number (see "Generations"). A local change of a
  bike's bond (a new pairing, a re-pairing, any change of its keys) gives that
  bike a new, greater `gen`.
- `origin`: the Wi-Fi MAC of the bridge where the change happened.
- a **tombstone** flag: the user deleted the bike's bond (`clear_bonding`), see
  "What counts as a deletion". A deletion is a change like any other: it gets a
  new `gen` and the deleting bridge as origin, and the bridge keeps a tombstone
  entry for that bike.

Every `interval`, and right after a local change, a bridge sends its entries
(the bonds with their keys, and the tombstones) in one UDP datagram to each
peer: about 180 bytes per bike. A bridge that receives it compares each entry
with its own, bike by bike:

| Received entry for a bike | Action |
|---------------------------|--------|
| greater version than ours (`gen`, then `origin`), or we have none | **wins**: a record is written to the bond store, a tombstone deletes the bond and frees its slot |
| the same version | nothing |
| lower | ignored; the sender gets our state in reply, see below |
| the same or a greater version, for a bike that is in our table but whose bond is **missing** from our store | **restored**: the bond is written back, see "What counts as a deletion" |

Only where `gen` and `origin` are both equal can two different contents share
one version (a tombstone then beats a record, otherwise the greater hash of the
records wins). That only happens at `gen 0`, see "Sync and the `bonds` option",
where a different local bond is never overwritten.

So two bikes paired on two bridges at the same time both end up on both bridges.
If the same bike is re-paired on two bridges at about the same time, the greater
version wins everywhere. A deletion beats an older record and loses to a newer
re-pairing (the bike is back). A bridge that never knew the bike just stores a
tombstone, and only if it is newer than the ones it keeps.

A bike only counts as changed when the bridge sees the new bond in its store, a
few seconds after the Bluetooth stack reported the pairing (it writes its
records over a second or so), and then only if the same new state is seen
twice about 1.5 s apart, so a half-written bond is never sent. Only the bikes
that actually changed get a new `gen`: a re-pairing of one bike leaves the other
bike's entry as it was. An entry that is received while a local change is
waiting to be recorded waits too, and is compared after the local change has its
version, never over it.

#### What counts as a deletion

Only an **explicit** deletion creates a tombstone: `clear_bonding` (the "eBike
Clear Bonding" button, or the per-bike clear on the two-bike component). The
bridge records it in the same call, saves it to flash at once and sends it at
once, so a reboot right after the button press cannot lose it. If the bond is
still in the store after the delete (the delete failed), nothing is recorded.

A bond that is gone for **any other reason** is not a deletion:

- the bond store is empty or lost (erased flash, a bridge that was flashed
  without `sync:` and had its bond cleared meanwhile, then flashed with `sync:`
  again: the saved sync table then meets an empty store),
- the stack evicted the oldest bond to make room for a new pairing,
- a repeat pairing failed after the old bond was removed (a foreign device in
  radio range can trigger that in the pairing window after a boot),
- the bond is not in the store after a reboot for any other reason.

Such a bike stays in the table as **missing**. It is not sent, and the other
bridges, which see in the next datagram that this bridge lacks a bike they hold,
answer at once and send the bond back; the bridge writes it again if the version
is the same or newer than its own. Nothing is propagated and nobody else loses
the bond. The bond is not written back while a pairing may be under way here
(35 seconds after a repeat-pairing request or a link that dropped before it was
encrypted, and as long as a link exists that is not encrypted yet, at most 2
minutes), nor for a bike you just deleted here, and not when the store has no
room (it is ignored; the log says so at most once a minute, and the next
datagrams try again; the bonds in the store are counted, not the missing ones).

So a bond leaves the whole group only through `clear_bonding` on a bridge that
has `sync:` on. Removing `sync:` and clearing the bond does not do it: when
`sync:` comes back, the bond is restored from the others.

The saved table has a fixed size: it keeps at most 8 tombstones, and if it would
still overflow, the missing bikes with the lowest versions are dropped (a bike
that is in the store never is).

#### Generations

- **With `time_id`** (a valid wall clock), a change gets
  `gen = max(counter + 1, unix time in seconds)`: the later change wins, as you
  would expect, even if the bridges were disconnected from each other at the
  time and even on a bridge whose counter is far behind (freshly flashed, or
  with erased flash). Two changes in the same second on different bridges are
  ordered by `origin` (the higher MAC wins). It needs the time to be right to
  within the span in which you change bonds, so use SNTP. While the time is not
  valid yet, a bridge uses the counter alone (and says so in the log, once every
  ten minutes); it never drops what it receives because of its own time.
- **Without `time_id`** the generation is a Lamport counter, saved in flash: a
  change gets `++counter`, and every datagram moves the counter up to the
  highest number in it. That gives a *causal* order only: a change made after
  the bridge had seen the other change wins, but two changes made without seeing
  each other (a bridge was off the network) are "concurrent", and then the
  higher `origin` MAC wins, not the later change.
- Bridges with and without `time_id` can be mixed: the counter follows the
  highest number any bridge has produced, so the counter-only bridges just
  continue from the wall-clock numbers. Wall-clock ordering only holds between
  bridges that all have it.
- Every key holder is trusted, and a received generation is only ever a
  maximum, so no bridge is cut off by a clock that is wrong. A **wall clock that
  is far in the future** spreads like any other number: all bridges continue
  from it, and wall-clock ordering is weakened (changes are ordered causally
  instead) until the real time catches up with the number. The log says so
  (once a minute) when a datagram carries a generation more than a day ahead of
  a valid local clock. Only a number at the very end of the range (above
  `UINT32_MAX - 2^20`) is refused, since nothing could be changed above it.

#### A new or reset bridge

A bridge that has not **joined** yet (first boot with sync, erased flash) could
otherwise pair a bike before it has heard from the others, with a generation
below the ones the others hold, and its pairing would lose everywhere. So its
**first local change waits** until it has received a datagram from an
authenticated peer that has finished joining itself (that moves its counter
above everything that peer knows) or until three `interval`s **of network time**
have passed without hearing one, and is recorded then: while there is no
network, the bridge just keeps the change to itself (the bond works locally all
the time). The same wait holds a deletion until the bridge has joined; the bond
is not taken back from the others meanwhile.

"Joined" is saved with the sync table: it is set when a settled peer was heard
or when a local change was recorded after the wait. A wait that merely timed out
is not saved. So a bridge that boots without network, is restarted and is paired
afterwards still waits, and a settled bridge does not wait again after a reboot.

The datagrams say whether the sender is still joining, so two bridges that are
both new do not release each other; if several bridges have their flash erased
at once, they only settle by the timeout, and a robust order after that needs
`time_id`. Also, a bridge that receives a datagram from a peer that holds less
than it does (older versions, entries it lacks, a lower counter) **answers at
once** with its own state (at most once every five seconds per peer), so a
bridge that has just come up or back learns what the others hold within a
moment instead of at their next resend, and sends a hello when the network comes
up for the same reason. The saved sync state is stored under a key that contains
its layout, so a firmware with another layout (or an earlier development build
of the sync) starts like a new bridge (and logs a warning if the store holds
bonds).

#### Writing to the bond store

Writing uses the NimBLE API, which also adds the bike's IRK to the controller's
resolving list (so a bike with a private address is recognised at once), and
the advertising whitelist is refreshed afterwards. If the bike whose bond would
change or be deleted is **connected** at that moment, only that bike waits
(retried every half second) until it disconnects; nothing is cut off mid-ride
and the other entries are merged at once. A bridge stores what it wrote as the
version it compares against, so it does not send it back as if it were a new
change. A bond is two records (the bike's and the bridge's own); if the power is
cut between them, or after them but before the table is saved, the store holds a
record that no pairing made. So a marker with the bike's address is saved (and
flushed to flash) **directly before the first write**, after everything that can
still say no (the bike is connected, the store is full, the entry is invalid or
already there) has been checked: entries that only wait cost no flash write. If
the marker cannot be saved, the bond is not written (the entry is tried again
later). The marker is cleared with the save after the last write.

A marker that is still set at the next boot is looked at first thing, before
anything else is applied or sent:

- the bike's bond in the store matches the table: the write was done or never
  started, the marker is cleared;
- it equals the update that was being written (the version is saved with the
  marker): the cut came after both records, only the table was missing. The
  update is finished, so the bike works even if the bridge that sent it is off;
- it does not match (typically the own record of the new bond next to the peer
  record of the old one): the hash of that record is saved **at once** as the
  *leftover*. The record is then removed from the store, and the bike counts as
  missing: it is neither recorded as a local change nor sent, and the other
  bridges send it again. If the bike is connected, the removal waits for the
  disconnect (retried every half second); the leftover and its hash stay saved
  meanwhile, and no other received bond is written until it is gone, so the
  marker is never taken over by another bike;
- a record with another hash than the saved leftover is a pairing made since
  (the user paired the bike again): the marker is cleared, the pairing is
  recorded and sent as usual, and nothing is removed. This holds across further
  reboots, because the hash was saved, not worked out again.

The marker protects only while the saved sync table survives: if the table is
lost (erased flash) while a half-written record is in the store, that record
looks like any bond the bridge already had and is taken as the starting point.

Every clearing of the marker is saved when it is made. A bond without a slot
that belongs to a bike the bridge knows as deleted is a leftover and is deleted,
not taken as a new pairing; this includes a bond that equals the `bonds:` seed
for a deleted bike (the tombstone is never replaced by a seed; if the bike is
connected, the removal is retried and the bond is not counted as a pairing
meanwhile). A connected bike also holds back received updates for it while such
a bond waits for its removal, until it disconnects.

A write that fails when it is tried (the store or the flash refuses) is undone as
far as possible and the marker is settled before any other bond is written. After
three failed tries the entry is given up for a while and tried again later: the
same version of that bike waits 1, 2, 4, ... minutes, at most an hour, whatever
datagrams arrive meanwhile (so a broken flash is not written 1200 times an
hour); a newer version of the bike, or a success, ends the wait.

The sync never lets NimBLE evict a bond to make room: when a received bond
would not fit, it is ignored and logged. Note that NimBLE itself evicts the
oldest bond when a *pairing* does not fit; that is not a deletion (see above):
the evicted bike stays on the other bridges, and is not written back here while
the store is full.

#### Slots (two-bike component)

The slot is part of an entry, a bike's claim. If, after a merge, two different
bikes claim the same slot, the entry with the greater version keeps it and the
other bike moves to the free slot (the log says so), or stays bonded **without a
slot** if none is free (warning in the log; it cannot connect until a slot is
freed, e.g. with the per-bike "clear bond"). Every bridge works this out from
the same entries and gets the same answer, so it is a local decision that
changes no `gen` and sends nothing; otherwise the bridges would keep overruling
each other. It is worked out after every change of the table (received or made
here, a local pairing or deletion too) and once after boot, so the bridges agree
on the slots also after a deletion: the bike that remains keeps one slot
everywhere. A bike that is connected is not moved; that waits for the
disconnect.

#### Tombstones are capped

At most 8 tombstones are kept. When there are more, the oldest are dropped. A
bridge that is off for so long that more than 8 deletions happened meanwhile
cannot learn of the oldest deletions any more and keeps those bonds: delete the
bond again, or clear it on that bridge. (A recorded old datagram cannot bring a
deleted bike back, see "Security".)

#### Clearing a bond clears it everywhere

With sync on, `clear_bonding` (the "eBike Clear Bonding" button, or the per-bike
clear on the two-bike component) is a deletion and is passed on: it clears the
bond **on all synced bridges**. It is no longer a way to clean up
one bridge only. To make one bridge forget the bonds for good without touching
the others, take it out of the sync group (remove `sync:` and flash). The bond
you clear while `sync:` is off stays in the group, and comes back to that bridge
when `sync:` is switched on again (the others send it).

#### How long it takes

After a pairing: about 3 s until the bridge looks at its store, 1.5 s until
it has seen the same state twice, then the datagram goes out; a peer that is
connected to the network applies it at once, or when the bike disconnects if
that bike is connected there. So typically five to ten seconds. A bridge that is
off the network, or a peer whose name cannot be resolved, gets it as soon as it
is back (it says hello, and the others answer at once) or at the latest at the
next periodic datagram.

Log lines (never key material):

```
Bond sync: local change, clock 4, sent to 2 peer(s)
Bond sync: merged 1 bike(s) from 192.168.1.20, clock 4
```

The device configuration dump shows whether sync is on, the peers, the port,
the interval, whether generations follow the wall clock, the clock and how many
bikes and deleted bikes are known.

### Sync and the `bonds` option

With sync, `bonds:` is only a **seed**:

- While the clock is 0 the bridge imports `bonds:` at boot as before. A bond in
  the store that equals a bond of the string gets `gen 0` and an all-zero
  origin: that is the starting point, not a change. It does not move the clock,
  so several fresh bridges flashed with the same seed do not fight over it, and
  **any real pairing or deletion (`gen` above 0) beats the seed** on every
  bridge.
- Other bonds that a bridge already had when sync was switched on also start
  at `gen 0`, with the bridge's own MAC as origin. After a reboot with a saved
  table, a bond that is neither in the table nor in `bonds:` is a pairing that
  was made before the reboot and not recorded yet: it is recorded as a local
  change, not taken for a seed.
- **Generation 0 never overwrites a bond the bridge already has for that bike.**
  Nothing says which of two different records (two seeds, a seed and an old
  bond, two bridges that were paired separately before) is the one the bike
  accepts, and replacing a working bond with a wrong one would break the
  bridge. Both keep theirs and the bridge that would have taken the other one
  logs `the bond for bike ... differs between bridges; re-pair the bike once to
  resolve`. A real pairing (generation above 0) on either of them then replaces
  the other bond everywhere. A bridge that has no bond for the bike takes the
  one it is offered.
- Once the clock is above 0 (the bridge has synced, or had a change of its own),
  the `bonds:` import **does not run at boot** any more
  (`Shared identity: not importing bonds, bond sync is at clock N`). Otherwise
  it would add back a bond that was deleted by a sync, or restore old keys over
  new ones. What `bonds:` holds is still read at every boot, so that the sync
  knows what is the seed.
- **A seed never beats the group, whichever way it got into the store.** A
  firmware without `sync:` imports `bonds:` at every boot (it refills a bond you
  cleared). When `sync:` comes back, a bond in the store that equals the seed is
  generation 0 again: if the group has since re-paired the bike, the group's
  bond replaces it; if the group has deleted the bike, the seed bond is removed
  from the store again and the deletion stays. It is not taken for a new pairing
  on that bridge.

**Changing the keys of the whole group** is a re-pairing: clear the bond on one
bridge (it deletes the bond on all of them) and pair the bike again there, in
the order under [Re-pairing and revoking](#re-pairing-and-revoking). The new
bond gets a generation above anything the seed has and reaches all bridges.
Changing `bonds:` and flashing does not do it, on purpose: every bridge's
`bonds:` is only a starting point and loses against what the group holds. A
bridge whose flash is erased joins as a new bridge and takes the group's state;
it does not push its `bonds:`.

You can leave `bonds:` out entirely and pair on one bridge: the others get the
keys by sync. A new bridge needs only the same `bt_address`, `key` and `peers`.

### Security

- The datagram is encrypted and authenticated with **AES-256-GCM** (a fresh
  random 96-bit nonce for each datagram). The key is in `secrets.yaml`
  (`!secret`, the config check marks it as sensitive like `bonds`), and, like
  `bonds`, it is compiled into the firmware: do not share the firmware
  image, the generated `main.cpp` or build cache. Keep it out of shared YAML.
- The plaintext header holds only the magic, the version, the kind of
  component, a flag byte (whether the sender is still joining), the sender's MAC,
  the sender's clock, the replay fields below and the nonce; it is
  authenticated (GCM additional data). The bond records, which hold the actual
  keys, are encrypted. Bridges with another protocol version (the version
  byte, currently 3) ignore each other and log that at INFO: update all bridges
  to the same release.
- **Anyone who has the key can push bonds** to your bridges (and so replace the
  identity your bike trusts), and anyone who can listen on your network
  learns that bridges sync and how often. Sync is meant for a trusted LAN. Do
  not route the port to the internet.
- A datagram with a wrong tag or another protocol version is dropped. It is
  logged at most once a minute per sender address, and at most four times a
  minute for all senders together. Datagrams that are not from a bridge at all
  (DEBUG) and those from a bridge of the other kind (single/dual) have such an
  overall limit of their own, and so has the DEBUG line about an answer, which a
  replayed recording can cause. So a flood on the port cannot fill the log, not
  even with changing sender addresses; it can hide the line about a real bridge
  with a wrong key or another version while it lasts.
- **Replays.** The key proves who made a datagram, not when, and an attacker
  needs no key to send a recorded one again. So a datagram only counts if it
  also proves it is current, with a small handshake per pair of bridges. The
  header carries a `session` (random, new at every boot of the sender), a
  `counter` (+1 per datagram of a session), a `token` (the sender's challenge to
  this receiver) and an `echo` (the receiver's challenge, as the sender last saw
  it). A receiver that hears a bridge for the first time, or a session of it
  that it has not proved yet, makes a fresh random token for that session and
  **uses nothing else from that datagram** (no entries, no clock). It uses a
  datagram only when the echo is its token for that session; from then on that
  session is the one it follows, and a datagram of it counts only if its counter
  is above the last one. The bridges answer at once when the other side lacks
  their token or their token is new to the other side, so the exchange needs a
  few round trips and ends by itself, within a second or so after a bridge comes
  up.
- **A replay cannot hold the sync up, and a lost datagram cannot stop it.** The
  session that has proved itself stays as it is until another one has proved
  itself. A datagram that proves nothing is never used, whether it is a
  recording of an older session or of the current one, or a real datagram whose
  echo is wrong because the handshake lost a datagram or the other bridge's
  address changed (with a one-way peer list the receiver cannot reach the
  sender by its own list). It only gets an answer to the address it came from:
  our token and its own token back, so that its next datagram proves itself. The
  answer changes nothing the receiver knows about the real bridge (where it
  sends to, its token, its counter), and has a limit of its own per sender
  address (one answer per 250 ms; datagrams that carry a token have their own
  limit, so that two bridges that both changed address cannot starve each
  other), so a replay from another address cannot use up what the real bridge
  needs. A session that has not proved itself uses a small slot (three per
  bridge, in RAM) that holds only our challenge for it; the answer goes to the
  address of the datagram, never to one remembered from an earlier datagram. All
  these answers together are limited to 10 a second, except those to a
  bridge we know (in our peer list, or an address a proven session came from,
  which keep only the limit per address), so
  a flood of replays from invented addresses cannot hold up the handshake of a
  real bridge that restarts; one whose address is new and not in our list (a
  one-way list after an address change) can be slowed by such a flood until it
  stops. A replayed datagram therefore at
  most causes an answer to an address that never proves itself; it never carries
  a token the receiver accepts, so a recorded old datagram can not bring a
  deleted bond back, not even after the tombstone was dropped from the table, and
  not after a reboot of either side. Someone who replays recordings of more than
  two earlier sessions of a bridge at the same time, at several datagrams per
  second, can slow the handshake of a bridge that has just restarted (until it
  stops); the bond records and what the bridges hold are not touched by that.
  The state for this is kept in RAM, per bridge that has been heard (up to 8,
  allocated when the first datagram of that bridge has decrypted correctly, so a
  sender without the key costs no memory; if the allocation fails the datagram is
  dropped and the next one tries again).
- A leaked key is only gone when it is changed on **all** bridges (flash them);
  a leaked bond is gone once the bike is re-paired on one bridge and the new
  entries have synced.

### Names, firewall

- `name.local` peers are looked up by lwIP with a one-shot multicast mDNS
  query. In ESP-IDF this is the option `CONFIG_LWIP_DNS_SUPPORT_MDNS_QUERIES`,
  which is **on by default**, and ESPHome keeps it on unless
  `esp32: advanced: enable_lwip_mdns_queries: false` is set. The peer must
  answer mDNS (ESPHome's `mdns:` component does that, and is on by default
  with the native API), and both bridges must be in the same multicast domain
  (same VLAN). A DNS name or an IP address works across VLANs.
- Names are looked up in the background (the main loop never waits for a
  lookup) and again every five minutes, so a peer whose address changes is
  found again. A peer that cannot be resolved is simply skipped until it can.
- Open **UDP port 18600** (or your `port`) between the bridges, in both
  directions. Each bridge listens on it and sends to it.

### One bridge off, or two changing at once

- A bridge that is off, out of Wi-Fi range or restarting misses datagrams. When
  it is back it says hello, the handshake runs (see "Security") and it gets the
  others' state at once (they answer a sender that holds less than they do), and
  at the latest from the next periodic datagram. It merges every entry that is
  newer than its own; the steps in between do not matter (beyond the tombstone
  cap above).
- Two bridges changing the same bike at the same time do not lose data silently:
  the greater version wins for that bike only (`gen`, then the higher MAC), and
  the log of the losing bridge shows the merge. With a time source the later
  change wins, without one "later" means "made after seeing the other". Pairing
  one bike at a time on one bridge avoids it altogether.

The manual export path stays available as a fallback (for example for a bridge
that is on another network): `export_bonds()` and the `bonds:` seed work as
described above.

## Firmware size

Everything in this document is compiled in only when it is configured. A
bridge without `shared_identity:` builds to the same image as before this
feature (measured: identical flash and static RAM on ESP32, +2 bytes flash on
ESP32-C3). Measured with ESPHome 2026.12.2 (ESP-IDF 6.1.1), the same YAML with
only these options changed, differences against a build without the feature:

| Configured | Dual, ESP32 | Single, ESP32 | Dual, ESP32-C3 |
|---|---|---|---|
| nothing | 0 | 0 | +2 B flash |
| `shared_identity` (`bt_address`, `bonds`) | +4.7 KiB flash, +32 B RAM | +4.4 KiB flash, +40 B RAM | +5.2 KiB flash, +32 B RAM |
| + `sync` with `time_id` | +36.4 KiB flash, +1.1 KiB RAM | +34.8 KiB flash, +1.1 KiB RAM | +40.3 KiB flash, +1.2 KiB RAM |

RAM is static RAM as reported by the build; 1 KiB = 1024 bytes. The `sync` row is
measured against a build that has the same `time:` component (SNTP), so that
component is not counted. With `sync`, the bridge also allocates heap: once
about 2.5 KiB for its send and receive buffers, and about 250 bytes for each
bridge it has heard from (up to 8, and only after a datagram of it has
decrypted correctly). Most of the sync size is AES-GCM (PSA crypto) and the
UDP socket layer; a firmware that already uses them elsewhere pays less.

The numbers need the same logger buffer in both builds: to read the export line
(see step 5 of the export) the logger needs `tx_buffer_size: 1024`, which costs 512 bytes of
RAM against the default and is not part of the feature, so it is not counted in
the table (the build "without the feature" has it too).

Compare builds with the same `name:` in the YAML: the device name is part of the
image, so two YAML files that differ in the name (for example one with a
`base-` prefix for the comparison build) differ by a few bytes of flash even
with identical code (16 bytes were seen that way; with identical names the
builds without the feature were the same size before and after this feature:
896438 B for the two-bike and 892422 B for the one-bike component, in the YAML
used for the table).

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
  setup makes no progress for 4 seconds (8 seconds before the link is encrypted),
  and the bike then tries again, there or at the other bridge.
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
