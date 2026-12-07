"""DataUpdateCoordinator for Bosch eBike."""

from __future__ import annotations

import asyncio
from datetime import datetime, timedelta, timezone
import logging
import time
import uuid
from typing import Any

from homeassistant.core import HomeAssistant, callback
from homeassistant.config_entries import ConfigEntry
from aiohttp import ClientResponseError
from homeassistant.helpers import issue_registry as ir
from homeassistant.helpers.event import async_call_later
from homeassistant.helpers.storage import Store
from homeassistant.helpers.update_coordinator import DataUpdateCoordinator, UpdateFailed
from homeassistant.exceptions import ConfigEntryAuthFailed
from homeassistant.util import dt as dt_util

from .api import BoschEBikeAPI, AuthError
from .const import (
    DOMAIN,
    SYSTEM_SMART,
    SYSTEM_BES2,
    SYSTEM_COBI,
    COBI_SCAN_INTERVAL,
    DEFAULT_SCAN_INTERVAL,
    DEFAULT_BATTERY_CAPACITY_WH,
    SERVICE_WARN_DAYS,
    SERVICE_WARN_KM,
    EVENT_SERVICE_DUE_SOON,
    EVENT_SERVICE_OVERDUE,
    EVENT_MAINTENANCE_DUE_SOON,
    EVENT_MAINTENANCE_OVERDUE,
    EVENT_NEW_ACTIVITY,
    CONF_LIVE_ODOMETER_ENTITY,
    CONF_LIVE_SOC_ENTITY,
    CONF_LIVE_SENSORS,
)
from .energy_cost import compute_energy_windows
from . import cobi, no_bikes
from .live_enrichment import get_state_at, parse_iso_utc
from .range_estimate import (
    compute_range_estimate,
    describe_range_estimate,
    range_estimate_log_key,
    track_distance_m,
    corrected_track_distance,
    ble_distance_implausible,
    MIN_PLAUSIBLE_WH_PER_KM,
)
from .activity_attribution import DEFAULT_TOLERANCE_M, attribute_activities
from .unassigned_activities import compute_unassigned_activities, merge_manual_overrides
from .trick_check import parse_trick_check
from .activity_event import build_new_activity_payload

_LOGGER = logging.getLogger(__name__)

# Repair issue (translation key and id prefix) while a COBI account lists
# neither a hub nor a ride.
COBI_NO_DATA_ISSUE = "no_cobi_data"
# Repair issue while Bosch refuses the COBI hub or ride list with 400 or 403
# (issue #101: a 400 on /hubs right after a good sign in).
COBI_REJECTED_ISSUE = "cobi_request_rejected"

# How long a bike's most-recently-attributed activity stays eligible to
# receive further deliveredWhOverLifetime delta (see _track_battery_consumption's
# top-up step). Bosch's cloud counter can still be catching up with a ride's
# real energy use for a while after the ride first appears - reported (issue
# #67 forum thread) after a fast recharge started right after the ride ended.
# Long enough to span several poll cycles at the default scan interval
# (DEFAULT_SCAN_INTERVAL), short enough that a genuinely separate, unrelated
# later ride is very unlikely to fall inside it and get misattributed backward.
CONSUMPTION_TOPUP_WINDOW = timedelta(hours=3)

# How far a bike's own odometer (bike["driveUnit"]["odometer"], metres) may
# drift, in TOTAL across a top-up window's whole lifetime (not per poll -
# the reference point only ever moves when the window itself opens or is
# legitimately superseded, see _track_battery_consumption), before a further
# deliveredWhOverLifetime increase is trusted as "the same watched ride
# still catching up" rather than "a genuinely separate ride that just
# hasn't synced into the activity list yet". A backend-lag top-up should
# correlate with NO meaningful new riding; real riding almost always moves
# the odometer by far more than ordinary reporting noise. Generous enough
# to tolerate a short walked/pushed distance, tight enough that an actual
# ride reliably exceeds it.
CONSUMPTION_TOPUP_ODOMETER_TOLERANCE_M = 300.0

# The largest deliveredWhOverLifetime DROP between two polls still treated
# as ordinary reporting noise (a transient backend glitch/correction) rather
# than a genuine reset. A real e-bike battery is removable - swapping in a
# second/replacement pack, or replacing the drive unit, makes the counter
# start over near zero, which looks identical to a glitch dip except for
# magnitude: a glitch is a small wobble, a swap drops nearly the WHOLE
# lifetime total at once. Small enough that no plausible glitch exceeds it,
# large enough that no plausible swap stays under it - see
# _track_battery_consumption's baseline update for why the distinction
# matters (a dip must not regress the reference point, but a genuine reset
# must, or the bike's consumption tracking stays wrongly stuck at the old
# battery's final reading until the new one's own counter climbs back past
# it - months to years of silence, not one extra poll).
MAX_PROTECTED_DELIVERED_WH_DIP = 50.0

# How many completed charge sessions to keep per bike for
# charge_rate_estimate.py's two-phase rate learning. A rolling count-based
# cap rather than a time window: self-limiting regardless of how often the
# bike is charged, and simpler than date-based pruning. Large enough that a
# single unusual session cannot dominate the average, small enough that
# genuinely outdated charging behaviour (a different charger, a battery
# swap) ages out within a reasonable number of real charges.
CHARGE_HISTORY_MAX_SESSIONS = 20

# How long a fetched BES2 trip detail stays shared between the per-ride
# activities one trip is split into (issue #88). It only exists to collapse
# the burst of near-simultaneous requests one heatmap load makes for rides of
# the same trip into a single API call; the periodic poll always fetches
# fresh.
BES2_DETAIL_SHARE_SECONDS = 120

# MIN_PLAUSIBLE_WH_PER_KM, the write gate used in _track_battery_consumption
# below, lives in range_estimate.py next to MIN_REALISTIC_WH_PER_KM, the
# stricter floor compute_range_estimate() applies when it reads entries back
# out. The two only make sense side by side (a test pins their order: the write
# gate must stay the looser one, or a ride's first partial credit is refused
# and the top-up window never opens), and that module is the HA-free one, so
# importing in this direction avoids a circular import between the two.

# How old an activity's end (or start) time may be to still count as part of
# the "recent" subset _track_battery_consumption falls back to once a whole
# batch's implied wh_per_km has already failed MIN_PLAUSIBLE_WH_PER_KM
# - NOT a blanket age filter on its own (an unconditional one wrongly
# reassigns real energy away from equally-legitimate older rides in a
# downtime-with-real-riding batch, since that batch's whole-distance split
# was already correct and never reaches this fallback at all). An activity
# excluded here still gets no consumption entry rather than a fabricated one
# - already handled gracefully everywhere consumed_wh is read
# (compute_range_estimate skips activities with no entry, same as an
# unattributed one). Matches the 48 h precedent already used for a related
# "how stale can Bosch's cloud data be before we stop chasing it" judgement
# call in _recheck_recent_activity_distances (issue #31) - though that
# function fails CLOSED on a missing timestamp (nothing to fetch a GPS
# correction against) where this one fails OPEN (nothing to judge staleness
# against, so it stays eligible rather than silently losing real data).
CONSUMPTION_BACKLOG_CUTOFF = timedelta(hours=48)

STORAGE_VERSION = 1
STORAGE_KEY_SUFFIX = "consumption_state"


def _safe_fetch_error(err: Exception) -> str:
    """Exception summary safe to write to the HA log, for the three new
    Diagnosis Field Data fetches (capacity-tester/battery/drive-unit).

    Unlike bike_pass/service_records (identified by bikeId), these three
    endpoints are identified by battery/drive-unit part+serial number in
    the request's query string (see api.py's _part_serial_query). aiohttp's
    ClientResponseError.__str__() embeds the full request URL — including
    that query string — so logging str(err)/%s-formatting err directly
    would leak the part+serial number into the HA log even when the log
    message itself only names the bike_id, not the serial. Only the HTTP
    status (if any) is safe to surface; never str(err) for these calls.
    """
    status = getattr(err, "status", None)
    if status is not None:
        return f"{type(err).__name__} (status={status})"
    return type(err).__name__


class BoschEBikeCoordinator(DataUpdateCoordinator[dict[str, Any]]):
    """Coordinator to fetch Bosch eBike data."""

    config_entry: ConfigEntry

    def __init__(
        self,
        hass: HomeAssistant,
        api: BoschEBikeAPI,
        system: str = SYSTEM_SMART,
        bes2_serial: str | None = None,
        bes2_part: str | None = None,
    ) -> None:
        super().__init__(
            hass,
            _LOGGER,
            name=DOMAIN,
            # COBI data only changes after the COBI.Bike app synced a ride.
            update_interval=timedelta(
                minutes=(
                    COBI_SCAN_INTERVAL if system == SYSTEM_COBI
                    else DEFAULT_SCAN_INTERVAL
                )
            ),
        )
        self.api = api
        # Save a refreshed token pair the moment the client has it, not only
        # at fixed points of a poll: a request after the refresh may still
        # fail, and requests outside the poll (GPS import, CSV export, the
        # track service) refresh too.
        self.api.token_listener = self._persist_refreshed_tokens
        self._system = system
        self._bes2_serial = bes2_serial
        self._bes2_part = bes2_part
        self._initial_import_done = False
        # While the activity list cannot be fetched (issue #95) these hold the
        # text of the error that began the outage and when it began, None
        # otherwise. They drive the log lines (one warning per outage, one info
        # when it ends) and the diagnostics.
        self._activities_error: str | None = None
        self._activities_error_since: datetime | None = None
        # BES2 rebuilds its activity list from scratch on every poll instead of
        # merging into _all_activities, so "have I already seen this ride?" has
        # to be tracked separately there. None means "no poll has completed
        # yet" - the first one only seeds the set, so setup never fires a burst
        # of events for rides that happened before the integration existed.
        self._bes2_seen_activity_ids: set[str] | None = None
        # The same for COBI, which also gets its whole ride list every poll.
        self._cobi_seen_activity_ids: set[str] | None = None
        # The raw COBI answers of the last successful fetches, read only by
        # the diagnostics (field names and counts, see cobi.diagnostics_summary).
        self._cobi_raw_hubs: list[dict[str, Any]] = []
        self._cobi_raw_activities: list[dict[str, Any]] | None = None
        # Outcome of the last request per COBI endpoint ("hubs",
        # "activities"): result, scrubbed reply, time. For the diagnostics.
        self._cobi_fetch_status: dict[str, dict[str, Any]] = {}
        # Per endpoint: Bosch refused the last decisive request (400/403).
        # Set by a refusal, cleared only by a success; an outage (5xx, a
        # timeout) leaves it as it is. Drives the COBI_REJECTED_ISSUE hint.
        self._cobi_rejected: dict[str, bool] = {}
        # BES2 trip detail responses, shared between the several per-ride
        # activities one trip is split into (issue #88). trip_id ->
        # (monotonic fetch time, raw detail). See _bes2_trip_detail.
        self._bes2_detail_cache: dict[str, tuple[float, dict[str, Any]]] = {}
        self._bes2_detail_locks: dict[str, asyncio.Lock] = {}
        # (activity_id, activity) pairs awaiting an EVENT_NEW_ACTIVITY. See
        # the comment at the top of _async_update_data for why this outlives
        # a single poll.
        self._pending_new_activities: list[tuple[Any, dict[str, Any]]] = []
        # Sorted newest-first; range_estimate and latest_activity rely on this.
        self._all_activities: list[dict[str, Any]] = []
        self._latest_activity_details: dict[str, Any] | None = None
        self._latest_activity_id: str | None = None
        # Per-bike latest-activity GPS details (issue #47 follow-up): reuses
        # the account-wide fetch above when a bike's own latest ride is also
        # the global latest (the common case, zero extra cost); otherwise
        # fetched separately, bounded by number of bikes.
        self._latest_activity_details_by_bike: dict[str, dict[str, Any]] = {}
        self._latest_activity_id_by_bike: dict[str, str] = {}
        # Per-bike Data Act endpoints (refreshed every poll)
        self._bike_pass: dict[str, dict[str, Any]] = {}
        self._service_records: dict[str, dict[str, Any]] = {}
        # Diagnosis Field Data API (dealer DiagnosticTool 3 / Capacity
        # Tester). Keyed by battery/drive-unit serial number (NOT bike_id —
        # a bike can have more than one battery), except drive units which
        # are one-per-bike and keyed by bike_id. See diagnosis_field_data.py.
        self._capacity_testers: dict[str, dict[str, Any]] = {}
        self._battery_field_data: dict[str, dict[str, Any]] = {}
        self._drive_unit_field_data: dict[str, dict[str, Any]] = {}
        # Battery consumption tracking (Wh delta between polls), per bike:
        # each bike has its own independent lifetime energy counter, and a
        # single shared scalar previously mixed up bikes whenever more than
        # one had a new activity in the same poll. Kept monotonically
        # non-decreasing (see _track_battery_consumption's baseline update)
        # so a cloud counter dip can never make a later activity's delta
        # look bigger than it really is.
        self._prev_delivered_wh: dict[str, float] = {}
        self._prev_activity_ids: set[str] = set()
        # bike_id -> range_estimate_log_key() of the estimate last written to
        # the log, so the INFO line below appears when the numbers change and
        # not on every poll. Not persisted: one line per bike after a restart
        # is fine, and useful.
        self._range_log_keys: dict[str, tuple[Any, ...]] = {}
        # bike_id -> activity_id of that bike's most recently attributed
        # activity, still eligible for a top-up if deliveredWhOverLifetime
        # keeps climbing on a later poll without a newer activity appearing
        # (see CONSUMPTION_TOPUP_WINDOW / _track_battery_consumption). Not
        # persisted across restarts, deliberately: like
        # _live_enrichment_cache below, this is a short-lived, self-healing
        # cache - losing an open window on restart just means that one ride
        # keeps whatever it already had, the same behaviour as before this
        # mechanism existed.
        self._consumption_topup_activity: dict[str, str] = {}
        self._consumption_topup_deadline: dict[str, datetime] = {}
        # deliveredWhOverLifetime value at the moment the top-up window was
        # opened (or last topped up) - a separate, monotonically
        # non-decreasing reference from _prev_delivered_wh, which is
        # overwritten every poll regardless of direction. Computing "extra"
        # against THIS instead means a counter dip that later recovers to
        # its old high point is never re-credited a second time.
        self._consumption_topup_baseline_wh: dict[str, float] = {}
        # The bike's own odometer (metres) at the same moment, used to
        # corroborate a later top-up: real riding almost always moves this
        # far more than CONSUMPTION_TOPUP_ODOMETER_TOLERANCE_M, so a jump
        # alongside a stationary odometer is trusted as backend catch-up on
        # the watched ride, while a jump alongside real movement is not - it
        # is far more likely to belong to a separate ride that has not
        # synced into the activity list yet, and would otherwise get
        # silently transplanted onto the wrong one.
        self._consumption_topup_odometer_m: dict[str, float] = {}
        # Per-bike battery capacity in Wh (issue #44 follow-up): a single
        # account-wide value was wrong for multi-bike accounts whose bikes
        # have different battery sizes. See battery_capacity_wh() for the
        # per-bike / legacy-flat / default fallback chain.
        self._battery_capacity_wh: dict[str, float] = {}
        self._activity_consumption: dict[str, dict[str, Any]] = {}
        # Per-activity bike attribution (activity_id -> bike_id) for multi-bike accounts
        self._activity_bike: dict[str, str] = {}
        self._unassigned_activities: list[dict[str, Any]] = []
        self._manual_activity_bike: dict[str, str] = {}
        # Per-activity track cache for the heatmap card:
        # activity_id -> (tag, [{lat,lon,...}]). The tag (see
        # _track_cache_tag in __init__.py) says what the cached track was
        # valid for; an entry with a different tag is refetched.
        self._all_tracks_cache: dict[str, tuple[tuple, list[dict[str, Any]]]] = {}
        # Highest odometer (km) ever DISPLAYED for each bike (issue #60): see
        # _floored_odometer_km() for the full rationale. Deliberately never
        # written back into the bike/activity data itself, only used to
        # floor what the "Odometer" sensor shows.
        self._odometer_floor_km: dict[str, float] = {}
        # Debounce handle + streak-start time for persisting odometer-floor
        # increases to disk (issue #60 follow-up: see
        # _schedule_odometer_floor_save()). Cancelled on config-entry
        # unload/reload in __init__.py's async_setup_entry.
        self._odometer_floor_save_unsub: Any = None
        self._odometer_floor_save_pending_since: float | None = None
        # Highest bike count ever seen in a single successful poll (issue #60
        # follow-up). A single transient/glitched get_bikes() response
        # temporarily omitting a bike must not make
        # _unambiguous_live_odometer_entity() think the account is
        # single-bike for that one poll - see its docstring.
        self._max_bikes_seen = 0
        # Maintenance state per bike
        # bike_id -> {"items": [{id,name,interval_km,interval_days,last_done_at,last_done_odometer,warned}], "service_warned": {...}}
        self._maintenance: dict[str, dict[str, Any]] = {}
        # User-editable service-due overrides per bike
        # bike_id -> {"date": "YYYY-MM-DD" | None, "odometer_km": float | None}
        self._service_overrides: dict[str, dict[str, Any]] = {}
        # Persistent storage for consumption state (survives HA restarts)
        self._store: Store = Store(
            hass, STORAGE_VERSION, f"{DOMAIN}_{STORAGE_KEY_SUFFIX}"
        )
        self._state_loaded = False
        # Per-activity flag: which fields have already been overridden with
        # live BLE values. activity_id -> {"odo": True, "soc": True}. Failed
        # attempts (no recorder data fresh enough) are NOT cached so they
        # retry on the next poll — useful when the recorder catches up.
        self._live_enrichment_cache: dict[str, dict[str, bool]] = {}
        # Rolling charge-session history per bike, feeding the two-phase
        # charge-rate learning in charge_rate_estimate.py. bike_id -> list of
        # {start_soc, end_soc, duration_min} dicts, newest last, capped at
        # CHARGE_HISTORY_MAX_SESSIONS.
        self._charge_history: dict[str, list[dict[str, Any]]] = {}
        # EBikeData live webhook (live_hub.LiveHub), set by async_setup_entry
        # while the experimental option is on, else None.
        self.live_hub: Any = None

    @property
    def is_bes2(self) -> bool:
        """True for an eBike System 2 account.

        Used by the entity platforms to skip Smart-System-only entities
        (service book, theft/bike-pass, per-mode range, component inventory,
        consumption, range estimate) that BES2 has no data for.
        """
        return self._system == SYSTEM_BES2

    @property
    def is_cobi(self) -> bool:
        """True for a COBI account (SmartphoneHub with the COBI.Bike app).

        COBI has hubs and rides only: no bike, battery, odometer or track.
        The platforms create the COBI entities in their own branch.
        """
        return self._system == SYSTEM_COBI

    @property
    def cobi_account_id(self) -> str:
        """Device id of a COBI account; also the bike_id of its ride events.

        Built from the entry id, which survives a reauth with a new
        Client-ID (issue #98), so the entities keep their unique ids.
        """
        return f"cobi_{self.config_entry.entry_id}"

    def cobi_diagnostics(self) -> dict[str, Any]:
        """Field names and counts of the last COBI answers (no values).

        Plus the outcome of the last request per endpoint, with Bosch's
        scrubbed reply and the age in minutes only.
        """
        return {
            **cobi.diagnostics_summary(
                self._cobi_raw_hubs, self._cobi_raw_activities or []
            ),
            "fetch_status": cobi.fetch_status_summary(
                self._cobi_fetch_status, dt_util.utcnow()
            ),
            # Which query variant Bosch accepted, and every try (issue #101).
            "probe": cobi.probe_summary(getattr(self.api, "cobi_probe", None)),
        }

    async def async_load_persisted_state(self) -> None:
        """Restore battery consumption state from disk (once at startup)."""
        if self._state_loaded:
            return
        data = await self._store.async_load()
        if isinstance(data, dict):
            prev_wh = data.get("prev_delivered_wh")
            if isinstance(prev_wh, dict):
                self._prev_delivered_wh = {
                    bid: float(v) for bid, v in prev_wh.items()
                    if isinstance(bid, str) and isinstance(v, (int, float))
                }
            elif isinstance(prev_wh, (int, float)):
                # Pre-migration store: one global scalar, not attributed to
                # any bike. Nothing to migrate - skipping it just means the
                # first poll after upgrading establishes a fresh per-bike
                # baseline instead of computing one (possibly bike-ambiguous)
                # delta immediately, which is the safe choice.
                pass
            prev_ids = data.get("prev_activity_ids")
            if isinstance(prev_ids, list):
                self._prev_activity_ids = {x for x in prev_ids if isinstance(x, str)}
            consumption = data.get("activity_consumption")
            if isinstance(consumption, dict):
                self._activity_consumption = {
                    k: v for k, v in consumption.items() if isinstance(v, dict)
                }
            attribution = data.get("activity_bike")
            if isinstance(attribution, dict):
                self._activity_bike = {
                    k: v for k, v in attribution.items()
                    if isinstance(k, str) and isinstance(v, str)
                }
            manual_attribution = data.get("manual_activity_bike")
            if isinstance(manual_attribution, dict):
                self._manual_activity_bike = {
                    k: v for k, v in manual_attribution.items()
                    if isinstance(k, str) and isinstance(v, str)
                }
            maintenance = data.get("maintenance")
            if isinstance(maintenance, dict):
                self._maintenance = {
                    bid: bike_data for bid, bike_data in maintenance.items()
                    if isinstance(bid, str) and isinstance(bike_data, dict)
                }
            overrides = data.get("service_overrides")
            if isinstance(overrides, dict):
                self._service_overrides = {
                    bid: ov for bid, ov in overrides.items()
                    if isinstance(bid, str) and isinstance(ov, dict)
                }
            capacity = data.get("battery_capacity_wh")
            if isinstance(capacity, dict):
                self._battery_capacity_wh = {
                    bid: float(v) for bid, v in capacity.items()
                    if isinstance(bid, str) and isinstance(v, (int, float)) and v > 0
                }
            elif isinstance(capacity, (int, float)) and capacity > 0:
                # Pre-migration store: one global scalar, not attributed to
                # any bike. Nothing to migrate into the per-bike dict here -
                # we don't know which bike it was for - the legacy flat
                # entry.data value is the fallback every bike reads until
                # explicitly overridden; see battery_capacity_wh().
                pass
            odo_floor = data.get("odometer_floor_km")
            if isinstance(odo_floor, dict):
                self._odometer_floor_km = {
                    bid: float(v) for bid, v in odo_floor.items()
                    if isinstance(bid, str) and isinstance(v, (int, float)) and v >= 0
                }
            charge_history = data.get("charge_history")
            if isinstance(charge_history, dict):
                self._charge_history = {
                    bid: [
                        e for e in entries
                        if isinstance(e, dict)
                        and isinstance(e.get("start_soc"), (int, float))
                        and isinstance(e.get("end_soc"), (int, float))
                        and isinstance(e.get("duration_min"), (int, float))
                    ][-CHARGE_HISTORY_MAX_SESSIONS:]
                    for bid, entries in charge_history.items()
                    if isinstance(bid, str) and isinstance(entries, list)
                }
            _LOGGER.debug(
                "Loaded persisted consumption state: prev_wh=%s, activities=%d",
                self._prev_delivered_wh,
                len(self._activity_consumption),
            )
        self._state_loaded = True

    async def _async_save_state(self) -> None:
        """Persist the battery consumption state to disk."""
        await self._store.async_save(
            {
                "prev_delivered_wh": dict(self._prev_delivered_wh),
                "prev_activity_ids": sorted(self._prev_activity_ids),
                "activity_consumption": self._activity_consumption,
                "activity_bike": self._activity_bike,
                "manual_activity_bike": self._manual_activity_bike,
                "maintenance": self._maintenance,
                "service_overrides": self._service_overrides,
                "battery_capacity_wh": dict(self._battery_capacity_wh),
                "odometer_floor_km": dict(self._odometer_floor_km),
                "charge_history": self._charge_history,
            }
        )

    # -- Service-due override accessors --

    def _bike_override(self, bike_id: str) -> dict[str, Any]:
        if bike_id not in self._service_overrides:
            self._service_overrides[bike_id] = {"date": None, "odometer_km": None}
        ov = self._service_overrides[bike_id]
        ov.setdefault("date", None)
        ov.setdefault("odometer_km", None)
        return ov

    def get_service_due_date(self, bike_id: str) -> str | None:
        """Return the effective service-due date as ISO string (YYYY-MM-DD), or None."""
        return self._bike_override(bike_id)["date"]

    def get_service_due_km(self, bike_id: str) -> float | None:
        """Return the effective service-due odometer in km, or None."""
        return self._bike_override(bike_id)["odometer_km"]

    def set_service_due_date(self, bike_id: str, value: str | None) -> None:
        ov = self._bike_override(bike_id)
        if ov["date"] != value:
            ov["date"] = value
            self.hass.async_create_task(self._async_save_state())

    def set_service_due_km(self, bike_id: str, value_km: float | None) -> None:
        ov = self._bike_override(bike_id)
        if ov["odometer_km"] != value_km:
            ov["odometer_km"] = value_km
            self.hass.async_create_task(self._async_save_state())

    # NOTE: there used to be a _seed_service_overrides() here that copied the
    # Bosch serviceDue values into these overrides whenever an override was
    # None. It was removed (issue #66): despite its "on first sight of a bike"
    # comment it ran on EVERY poll, so `None` effectively meant "refill me
    # from Bosch" rather than "no override" - which made clearing an override
    # impossible, since the next poll silently restored it. It also persisted
    # Bosch's own value as if the user had entered it, permanently shadowing
    # any later Bosch-side change.
    #
    # It was also redundant: every consumer of these overrides already falls
    # back to bike["serviceDue"] on its own (sensor.py's service_due_in_*
    # sensors, _check_service_and_maintenance below). Only the two editable
    # entities lacked that fallback, so they now do it at read time instead
    # (see date.py / number.py). `None` therefore now means exactly what the
    # user expects: no override, use Bosch's value, or nothing if Bosch has none.

    @staticmethod
    def attribute_activities_to_bikes(
        bikes: list[dict[str, Any]],
        activities: list[dict[str, Any]],
        tolerance_m: float = DEFAULT_TOLERANCE_M,
    ) -> dict[str, str]:
        """Attribute each activity to a bike: by Bosch's bikeId, else by odometer.

        With two or more ``bikes``, an activity whose ``bikeId`` is the id of one
        of them belongs to that bike. The others, and every activity of a
        single-bike account, are attributed as they always were. The rules and
        their reasons are in activity_attribution.attribute_activities, which has
        no Home Assistant import so the test suite can run it.

        Returns a dict ``{activity_id: bike_id}``.
        """
        return attribute_activities(bikes, activities, tolerance_m)

    def battery_capacity_wh(self, bike_id: str | None) -> float:
        """Effective battery capacity in Wh for *bike_id*.

        A per-bike override (set via that bike's Battery Capacity number
        entity) takes priority. A bike that was never overridden falls back
        to the legacy flat value on the config entry (pre-multi-bike,
        account wide), then to the hardcoded default. This mirrors the
        live-sensor fallback chain from issue #44 (see _live_sensor_entity).
        """
        if bike_id is not None and bike_id in self._battery_capacity_wh:
            return self._battery_capacity_wh[bike_id]
        legacy = self.config_entry.data.get("battery_capacity_wh") if self.config_entry else None
        if isinstance(legacy, (int, float)) and legacy > 0:
            return float(legacy)
        return DEFAULT_BATTERY_CAPACITY_WH

    def set_battery_capacity(self, bike_id: str, capacity_wh: float) -> None:
        """Set *bike_id*'s battery capacity and refresh its consumption entries.

        Older consumption records for THIS bike still hold the previous
        capacity_wh and the derived percentage in their dict. We rewrite both
        in place so existing rides immediately reflect the new capacity. The
        raw consumed_wh value stays as recorded. Other bikes' entries are
        untouched, since their capacity has not changed.
        """
        # Live-enrichment cache holds consumed_wh derived from the previous
        # capacity. Wipe it so the next poll recomputes from live SoC deltas.
        self.invalidate_live_enrichment_cache()

        if self._battery_capacity_wh.get(bike_id) == capacity_wh:
            return
        self._battery_capacity_wh[bike_id] = capacity_wh
        for aid, entry in self._activity_consumption.items():
            if self._activity_bike.get(aid) != bike_id:
                continue
            entry["capacity_wh"] = capacity_wh
            try:
                consumed = float(entry.get("consumed_wh", 0) or 0)
                entry["percentage"] = round((consumed / capacity_wh) * 100, 1) if capacity_wh > 0 else 0
            except (TypeError, ValueError):
                entry["percentage"] = 0
        self.hass.async_create_task(self._async_save_state())
        # Push the refreshed data to all subscribers (sensors + websocket clients)
        if self.data is not None:
            new_data = dict(self.data)
            new_data["activity_consumption"] = self._activity_consumption
            new_data["battery_capacity_wh"] = dict(self._battery_capacity_wh)
            self.async_set_updated_data(new_data)

    def record_charge_session(self, bike_id: str, summary: dict[str, Any]) -> None:
        """Append a just-completed charge session to this bike's rolling history.

        Called by ChargeSessionMonitor whenever ChargeSessionTracker
        publishes a new summary (a session actually completed and was worth
        reporting - see MIN_SESSION_PCT in charge_session.py). Only the
        fields charge_rate_estimate.py needs are kept.
        """
        entry = {
            "start_soc": summary.get("start_soc"),
            "end_soc": summary.get("end_soc"),
            "duration_min": summary.get("duration_min"),
        }
        history = self._charge_history.setdefault(bike_id, [])
        history.append(entry)
        del history[:-CHARGE_HISTORY_MAX_SESSIONS]
        self.hass.async_create_task(self._async_save_state())

    def charge_history(self, bike_id: str) -> list[dict[str, Any]]:
        """This bike's rolling charge-session history, oldest first.

        A deep-enough copy that a caller mutating the returned list OR its
        entry dicts cannot corrupt the coordinator's own stored state.
        """
        return [dict(entry) for entry in self._charge_history.get(bike_id, [])]

    def _track_battery_consumption(self, bikes: list[dict[str, Any]]) -> bool:
        """Track each bike's own deliveredWhOverLifetime and allocate to activities.

        Every bike has its own independent lifetime energy counter. A single
        shared delta previously mixed up bikes: if two bikes each finished a
        ride between polls, one bike's actual Wh draw could get fractionally
        attributed to the OTHER bike's activity, and that wrong share was
        then divided by that other bike's own (correct) capacity to produce a
        confidently wrong percentage. Fixed by tracking current_wh/delta_wh
        per bike, and only ever allocating a bike's delta across that SAME
        bike's own new activities.

        Requires self._activity_bike to already reflect the CURRENT
        self._all_activities (attribution must run before this - see
        _async_update_data).

        Returns True if persistent state changed and should be saved.
        """
        current_wh_by_bike: dict[str, float] = {}
        # Same pass, for the top-up odometer corroboration below - already
        # relied upon elsewhere in this file (attribute_activities_to_bikes,
        # _floored_odometer_km) as a normal, near-always-present field.
        current_odo_by_bike: dict[str, float] = {}
        for bike in bikes:
            bike_id = bike.get("id")
            if not bike_id:
                continue
            for battery in bike.get("batteries", []) or []:
                wh = battery.get("deliveredWhOverLifetime")
                if wh is not None:
                    current_wh_by_bike[bike_id] = wh
                    break
            odo = (bike.get("driveUnit") or {}).get("odometer")
            if isinstance(odo, (int, float)):
                current_odo_by_bike[bike_id] = float(odo)

        if not current_wh_by_bike:
            return False

        current_ids = {a.get("id") for a in self._all_activities if a.get("id")}
        new_ids = current_ids - self._prev_activity_ids
        new_activities = [a for a in self._all_activities if a.get("id") in new_ids]
        # For the top-up window-supersession check below: Bosch's backend can
        # sync activities out of order (see _newest_by_start_time), so
        # "discovered this poll" does NOT imply "chronologically newest" - an
        # older ride can be attributed a poll or more after a newer one. This
        # lets that check compare a newly-discovered activity's OWN
        # chronological position against whatever activity a bike's top-up
        # window is already watching, not just against its poll-mates.
        activities_by_id = {a["id"]: a for a in self._all_activities if a.get("id")}

        state_changed = False
        # Ids that stayed unresolved this poll (no bike attribution yet, or
        # that bike's delta_wh was not usable) MUST NOT be folded into
        # self._prev_activity_ids below, or they would count as "already
        # seen" forever and never get a second chance - attribution and a
        # currently-non-positive delta can both genuinely resolve on a later
        # poll (cloud data catching up, mirroring issue #31's GPS-track-lag
        # handling), so leaving them out here is what actually makes the
        # "retried next poll" behaviour true instead of just a comment.
        unresolved_ids: set[str] = set()
        # bike_id -> activities that received a delta share THIS poll. Also
        # consulted by the top-up step below (a bike that just got a fresh
        # attribution this poll must not ALSO be topped up this same poll -
        # its delta_wh already reflects the full current_wh - prev_wh gap).
        by_bike: dict[str, list[dict[str, Any]]] = {}

        if new_activities:
            # Single-bike accounts get a fallback to that one bike when an
            # activity could not (yet) be attributed - same reasoning as
            # compute_range_estimate's fallback_all - since there is no
            # ambiguity about which bike it could be. Multi-bike accounts
            # leave it unattributed rather than guess which of several bikes
            # it belongs to.
            single_bike_id = bikes[0].get("id") if len(bikes) == 1 else None

            for activity in new_activities:
                aid = activity.get("id")
                if not aid:
                    continue
                bike_id = self._activity_bike.get(aid) or single_bike_id
                if not bike_id:
                    unresolved_ids.add(aid)
                    continue
                by_bike.setdefault(bike_id, []).append(activity)

            backlog_cutoff = dt_util.utcnow() - CONSUMPTION_BACKLOG_CUTOFF

            for bike_id, bike_activities in by_bike.items():
                current_wh = current_wh_by_bike.get(bike_id)
                prev_wh = self._prev_delivered_wh.get(bike_id)
                delta_wh = (
                    current_wh - prev_wh
                    if current_wh is not None and prev_wh is not None
                    else None
                )
                if delta_wh is None or delta_wh <= 0:
                    unresolved_ids.update(
                        a.get("id") for a in bike_activities if a.get("id")
                    )
                    continue

                total_distance = sum(
                    a.get("distance", 0) or 0 for a in bike_activities
                )

                # Issue #78: a whole backlog of already-completed historical
                # activities can surface together in one poll (fresh install,
                # long HA downtime) while delta_wh reflects only the short
                # real-world gap since the previous poll. Splitting that
                # (possibly tiny) delta across the batch's FULL distance is
                # only correct when the batch's own distance genuinely
                # explains the delta - e.g. several real rides spread across
                # a long downtime, where the whole batch's implied
                # consumption is still a plausible wh_per_km, and the
                # original per-bike proportional split below is exactly
                # right, unmodified. It stops being correct once the
                # implied wh_per_km is physically implausible - no real ride
                # uses this little energy for this much distance - which is
                # exactly the fresh-install-with-old-history case. Only THEN
                # is a batch narrowed to just its recent-enough activities
                # (CONSUMPTION_BACKLOG_CUTOFF), and only if that narrower
                # split is itself plausible - unconditionally excluding
                # older activities regardless of whether they were the
                # genuine source of the delta would wrongly reassign their
                # real energy onto whichever activities happen to be recent
                # (caught in review before release: a 4-day-downtime-with-
                # real-riding case would have had its 2 oldest rides
                # silently zeroed and its 2 newest doubled). Neither
                # narrowing nor giving up adds anything to unresolved_ids:
                # _prev_delivered_wh advances unconditionally below
                # regardless of what happens here, so a later poll would
                # only ever see the same distance against a fresh, likely-
                # still-small delta - retrying is not a "not yet" that could
                # resolve, so these settle once (no consumption entry) the
                # same way a successfully-attributed activity does, rather
                # than being pointlessly re-evaluated every poll forever.
                if (
                    total_distance > 0
                    and (delta_wh / (total_distance / 1000.0)) < MIN_PLAUSIBLE_WH_PER_KM
                ):
                    recent_activities: list[dict[str, Any]] = []
                    for a in bike_activities:
                        end_time = parse_iso_utc(a.get("endTime")) or parse_iso_utc(
                            a.get("startTime")
                        )
                        # A missing end/start time fails open (stays
                        # eligible) - nothing here to judge staleness
                        # against.
                        if end_time is None or end_time >= backlog_cutoff:
                            recent_activities.append(a)
                    recent_distance = sum(
                        a.get("distance", 0) or 0 for a in recent_activities
                    )
                    recent_plausible = (
                        recent_distance > 0
                        and (delta_wh / (recent_distance / 1000.0))
                        >= MIN_PLAUSIBLE_WH_PER_KM
                    )
                    if not recent_plausible:
                        _LOGGER.info(
                            "Battery consumption for bike %s: %.1f Wh over "
                            "%.0f m (%.2f Wh/km) for the whole batch, still "
                            "%.2f Wh/km restricted to recent activities "
                            "(%.0f m) - both implausible, leaving this "
                            "poll's %d activity/activities without a "
                            "consumption entry rather than a fabricated one",
                            bike_id, delta_wh, total_distance,
                            delta_wh / (total_distance / 1000.0),
                            (delta_wh / (recent_distance / 1000.0))
                            if recent_distance > 0 else 0,
                            recent_distance,
                            len(bike_activities),
                        )
                        continue
                    bike_activities = recent_activities
                    total_distance = recent_distance

                capacity_wh = self.battery_capacity_wh(bike_id)

                for activity in bike_activities:
                    aid = activity.get("id")
                    dist = activity.get("distance", 0) or 0
                    if len(bike_activities) > 1:
                        if total_distance > 0:
                            share = delta_wh * (dist / total_distance)
                        else:
                            # None of this batch reports a usable distance
                            # yet (e.g. tracks still uploading) - split the
                            # shared delta evenly. Falling through to
                            # share = delta_wh here (the single-activity
                            # case's value) would credit the FULL delta to
                            # EVERY activity in the batch, multiplying the
                            # bike's real energy growth by the batch size.
                            share = delta_wh / len(bike_activities)
                        is_exact = False
                    else:
                        share = delta_wh
                        is_exact = True

                    self._activity_consumption[aid] = {
                        "consumed_wh": round(share, 1),
                        "capacity_wh": capacity_wh,
                        "is_exact": is_exact,
                        "percentage": round(
                            (share / capacity_wh) * 100, 1
                        ) if capacity_wh > 0 else 0,
                    }
                    state_changed = True
                    _LOGGER.info(
                        "Battery consumption for activity %s (bike %s): %.1f Wh (%.1f%%)",
                        aid, bike_id, share,
                        (share / capacity_wh) * 100
                        if capacity_wh > 0 else 0,
                    )

                # Issue #67: the cloud counter can still be catching up with
                # this bike's TRUE energy use for a while after the ride
                # first appears (see CONSUMPTION_TOPUP_WINDOW). Register the
                # chronologically latest of this poll's newly attributed
                # activities (same deterministic ordering as everywhere else
                # in this file - see _activity_sort_key) so a further
                # current_wh increase on a later poll - with no even-newer
                # activity in between - tops it up instead of silently
                # vanishing into the next baseline.
                latest_new = max(bike_activities, key=self._activity_sort_key)
                latest_aid = latest_new.get("id")
                if latest_aid:
                    # Only supersede a still-open window if this really IS
                    # newer than whatever it is currently watching - "newly
                    # discovered this poll" does not mean "chronologically
                    # newest" (backend sync can be out of order). An older
                    # activity that only just got attributed must not hijack
                    # a legitimately newer ride's still-open window: it
                    # already got its own correct delta credited above via
                    # the normal per-activity accounting, it just doesn't
                    # ALSO take over the top-up watch. An existing window
                    # whose deadline has already lapsed (but hasn't been
                    # purged yet - that only happens below, in the
                    # reconciliation loop) no longer has a legitimate claim
                    # either, so it does not block a fresh one from opening.
                    existing_aid = self._consumption_topup_activity.get(bike_id)
                    existing_activity = (
                        activities_by_id.get(existing_aid) if existing_aid else None
                    )
                    existing_deadline = self._consumption_topup_deadline.get(bike_id)
                    existing_expired = (
                        existing_deadline is not None
                        and dt_util.utcnow() >= existing_deadline
                    )
                    supersedes = (
                        existing_activity is None
                        or existing_expired
                        or self._activity_sort_key(latest_new)
                        > self._activity_sort_key(existing_activity)
                    )
                    if supersedes:
                        self._consumption_topup_activity[bike_id] = latest_aid
                        self._consumption_topup_deadline[bike_id] = (
                            dt_util.utcnow() + CONSUMPTION_TOPUP_WINDOW
                        )
                    # Both the energy AND odometer references advance
                    # together whenever this poll's delta for this bike was
                    # fully resolved above - whether by opening/refreshing
                    # the window on a genuinely newer activity, or by
                    # crediting a non-superseding older one its own separate,
                    # distance-backed delta. Advancing only the energy side
                    # here would leave the odometer side stale, so a LATER
                    # poll's corroboration would re-litigate distance that
                    # was already fully explained this poll and could wrongly
                    # close an otherwise still-legitimate window over it.
                    odo = current_odo_by_bike.get(bike_id)
                    if odo is not None:
                        self._consumption_topup_odometer_m[bike_id] = odo
                    else:
                        self._consumption_topup_odometer_m.pop(bike_id, None)
                    # This poll's ENTIRE delta_wh for this bike was just
                    # spent above (on latest_new's own batch - whether that
                    # credited the newly/still-watched activity itself when
                    # supersedes, or a DIFFERENT, non-superseding,
                    # out-of-order older ride when not). Either way the
                    # watched activity's own high-water mark must advance to
                    # current_wh regardless of which branch ran above - if
                    # it were left at its old value here (or never set at
                    # all, for a brand new window), the next poll would
                    # compute "extra" across a span that was already paid
                    # out to this poll's activity/activities, double-
                    # crediting it onto the (still or newly) watched one.
                    self._consumption_topup_baseline_wh[bike_id] = current_wh

        # Basislinien pro Bike aktualisieren
        for bike_id, current_wh in current_wh_by_bike.items():
            topup_aid = self._consumption_topup_activity.get(bike_id)
            deadline = self._consumption_topup_deadline.get(bike_id)
            if topup_aid and deadline is not None and dt_util.utcnow() >= deadline:
                # Window closed: stop watching this ride, whether or not it
                # ever got a top-up. A later increase now belongs to
                # whatever activity shows up next, handled the normal way.
                self._consumption_topup_activity.pop(bike_id, None)
                self._consumption_topup_deadline.pop(bike_id, None)
                self._consumption_topup_baseline_wh.pop(bike_id, None)
                self._consumption_topup_odometer_m.pop(bike_id, None)
                topup_aid = None
            topup_baseline = self._consumption_topup_baseline_wh.get(bike_id)
            if (
                topup_aid
                and bike_id not in by_bike  # not already handled above this poll
                and topup_baseline is not None
                and current_wh > topup_baseline
                # Re-attribution (attribute_activities_to_bikes, just above
                # in _async_update_data) can move an activity to a different
                # bike between polls; only top it up while it's still on the
                # SAME bike this counter belongs to.
                and self._activity_bike.get(topup_aid) == bike_id
            ):
                # Corroborate against the bike's own odometer before trusting
                # this growth as "still the same watched ride" rather than a
                # separate, not-yet-synced ride: real riding almost always
                # moves it far more than ordinary noise. Cannot corroborate
                # (odometer missing either reading) -> be conservative and
                # skip, same fail-safe default as a mismatch.
                captured_odo = self._consumption_topup_odometer_m.get(bike_id)
                current_odo = current_odo_by_bike.get(bike_id)
                corroborated = (
                    captured_odo is not None
                    and current_odo is not None
                    and (current_odo - captured_odo) <= CONSUMPTION_TOPUP_ODOMETER_TOLERANCE_M
                )
                if not corroborated:
                    # Likely a separate ride still syncing in, not this one
                    # still catching up - stop watching it rather than risk
                    # transplanting another ride's energy onto it. The extra
                    # Wh falls through to the baseline update below, same as
                    # before this mechanism existed (silently absorbed, not
                    # misattributed - the safe direction to fail in).
                    self._consumption_topup_activity.pop(bike_id, None)
                    self._consumption_topup_deadline.pop(bike_id, None)
                    self._consumption_topup_baseline_wh.pop(bike_id, None)
                    self._consumption_topup_odometer_m.pop(bike_id, None)
                    _LOGGER.info(
                        "Battery consumption top-up for activity %s (bike %s) "
                        "skipped: odometer moved %s while watching, likely a "
                        "separate ride still syncing in",
                        topup_aid, bike_id,
                        None if captured_odo is None or current_odo is None
                        else f"{current_odo - captured_odo:.0f} m",
                    )
                else:
                    entry = self._activity_consumption.get(topup_aid)
                    # A missing entry (manually reassigned to another bike,
                    # see async_assign_activities) or a ble_live-sourced one
                    # (already exact, cloud delta is irrelevant to it) is
                    # left alone; the extra Wh instead simply becomes part of
                    # this bike's next baseline below, same as before this
                    # mechanism existed.
                    if entry is not None and entry.get("source") != "ble_live":
                        extra = current_wh - topup_baseline
                        capacity_wh = entry.get("capacity_wh") or self.battery_capacity_wh(bike_id)
                        new_wh = float(entry.get("consumed_wh", 0) or 0) + extra
                        entry["consumed_wh"] = round(new_wh, 1)
                        entry["percentage"] = round(
                            (new_wh / capacity_wh) * 100, 1
                        ) if capacity_wh > 0 else 0
                        state_changed = True
                        # Advance the high-water mark to what was just
                        # credited: a future dip-then-recovery is measured
                        # against this new high point, never re-crediting
                        # the same energy twice. The odometer reference is
                        # deliberately NOT advanced here - it stays pinned to
                        # whatever it was when the window last opened, so the
                        # tolerance is a budget for the window's WHOLE
                        # lifetime, not a fresh one every poll. Advancing it
                        # on every top-up would let several separate short
                        # rides each individually pass under the tolerance
                        # and collectively be absorbed without ever
                        # exceeding it.
                        self._consumption_topup_baseline_wh[bike_id] = current_wh
                        _LOGGER.info(
                            "Battery consumption for activity %s (bike %s) topped "
                            "up by %.1f Wh (cloud counter still catching up): "
                            "now %.1f Wh (%.1f%%)",
                            topup_aid, bike_id, extra, new_wh, entry["percentage"],
                        )
            # Hold the line on a SMALL dip (cloud glitch / correction) so a
            # newly-DISCOVERED activity's own initial share (further up,
            # "prev_wh = self._prev_delivered_wh.get(bike_id)", which reads
            # THIS dict directly and has no protection of its own the way
            # the top-up CONTINUATION path's _consumption_topup_baseline_wh
            # does) can't double-count a dip's depth once the counter
            # recovers. But a LARGE drop is a genuine reset, not noise - a
            # removable e-bike battery swap or drive-unit replacement makes
            # the counter start over near zero, and pinning THAT would lock
            # the bike out of consumption tracking until the new battery's
            # own total organically climbs back past the old one's final
            # reading (months to years), instead of self-healing within one
            # extra poll the way the un-pinned code did before this
            # protection existed. MAX_PROTECTED_DELIVERED_WH_DIP is the
            # boundary between the two.
            existing_prev_wh = self._prev_delivered_wh.get(bike_id)
            if (
                existing_prev_wh is not None
                and 0 < existing_prev_wh - current_wh <= MAX_PROTECTED_DELIVERED_WH_DIP
            ):
                new_prev_wh = existing_prev_wh
            else:
                new_prev_wh = current_wh
            if self._prev_delivered_wh.get(bike_id) != new_prev_wh:
                self._prev_delivered_wh[bike_id] = new_prev_wh
                state_changed = True
        current_ids = current_ids - unresolved_ids
        if self._prev_activity_ids != current_ids:
            self._prev_activity_ids = current_ids
            state_changed = True

        return state_changed

    # -- Live BLE enrichment (optional) --

    def _live_sensor_entity(self, bike_id: str | None, key: str) -> str | None:
        """Configured live sensor entity_id for *bike_id*, or None.

        Per-bike config (issue #44) lives under ``options[CONF_LIVE_SENSORS]``,
        keyed by bike_id. The legacy flat ``options[key]`` value (pre-#44,
        applied to the whole account) is used ONLY as a fallback while no
        per-bike config has been saved yet — once any bike is configured via
        the per-bike options flow, an unconfigured bike gets no live sensor
        rather than silently inheriting another bike's value.
        """
        if not self.config_entry:
            return None
        options = self.config_entry.options
        per_bike = options.get(CONF_LIVE_SENSORS) or {}
        if bike_id is not None and bike_id in per_bike:
            value = per_bike[bike_id].get(key)
            return value or None
        if not per_bike:
            value = options.get(key)
            return value or None
        return None

    def live_odometer_entity(self, bike_id: str | None = None) -> str | None:
        """Configured live odometer sensor entity_id for *bike_id*, or None."""
        return self._live_sensor_entity(bike_id, CONF_LIVE_ODOMETER_ENTITY)

    def live_soc_entity(self, bike_id: str | None = None) -> str | None:
        """Configured live battery SoC sensor entity_id for *bike_id*, or None."""
        return self._live_sensor_entity(bike_id, CONF_LIVE_SOC_ENTITY)

    def invalidate_live_enrichment_cache(self) -> None:
        """Clear the per-activity enrichment cache.

        Called when the battery capacity changes (live consumption depends
        on it). Options changes reload the entry and rebuild this object.
        """
        self._live_enrichment_cache.clear()

    async def _enrich_activities_with_live_data(self) -> bool:
        """Override distance / consumption from live BLE sensors where possible.

        For each activity that has not yet been enriched, query the HA
        recorder for the sensors configured for THAT activity's bike (issue
        #44: multi-bike accounts can wire a different bridge per bike) at
        startTime and endTime. If a fresh sample exists at both points,
        derive the exact value and replace the cloud-derived one. Falls back
        transparently when no live data is available.

        A derived distance is also cross-checked against the ride's own GPS
        track before being accepted (fetched directly, once per activity,
        the first time a distance is derived for it) via
        ``ble_distance_implausible`` - a live-sensor sample can have a
        genuinely fresh timestamp while its VALUE still reflects an
        earlier, unrelated ride (issues #31, #54), which timestamp
        freshness alone cannot detect.

        Requires ``self._activity_bike`` to already reflect the CURRENT
        ``self._all_activities`` (attribution must run before this).

        Returns True if persistent state changed (consumption entries).
        """
        options = self.config_entry.options if self.config_entry else {}
        if not options.get(CONF_LIVE_SENSORS) and not options.get(
            CONF_LIVE_ODOMETER_ENTITY
        ) and not options.get(CONF_LIVE_SOC_ENTITY):
            return False

        state_changed = False
        for activity in self._all_activities:
            aid = activity.get("id")
            if not aid:
                continue
            bike_id = self._activity_bike.get(aid)
            odo_entity = self.live_odometer_entity(bike_id)
            soc_entity = self.live_soc_entity(bike_id)
            if not odo_entity and not soc_entity:
                continue
            cache = self._live_enrichment_cache.setdefault(aid, {})

            start_time = parse_iso_utc(activity.get("startTime"))
            end_time = parse_iso_utc(activity.get("endTime"))
            if start_time is None or end_time is None:
                continue
            if end_time <= start_time:
                continue

            # ---- Distance (live odometer is in km) ----
            if odo_entity and not cache.get("odo"):
                start_odo_result = await get_state_at(self.hass, odo_entity, start_time)
                end_odo_result = await get_state_at(self.hass, odo_entity, end_time)
                if start_odo_result is not None and end_odo_result is not None:
                    start_odo, start_odo_ts = start_odo_result
                    end_odo, end_odo_ts = end_odo_result
                    if end_odo >= start_odo:
                        live_distance_m = (end_odo - start_odo) * 1000.0
                        # Sanity guard: ignore obviously bogus values (sensor
                        # rollover, zero-length tour). 50 m .. 500 km per tour.
                        if 50.0 <= live_distance_m <= 500_000.0:
                            # issue #31/#54: cross-check the BLE value
                            # against this activity's OWN GPS track before
                            # accepting it. A sample can have a genuinely
                            # fresh timestamp (get_state_at()'s own check
                            # passes) while its VALUE still reflects an
                            # earlier, unrelated ride - the track is a
                            # physically-grounded, independent measurement
                            # that catches this. Fetched directly here
                            # (not via self._latest_activity_details, which
                            # only ever covers whichever single activity is
                            # the account-wide latest at this exact moment
                            # and would miss every other bike's own latest
                            # ride, or a ride that stops being "latest" the
                            # very next poll) so the check applies uniformly
                            # regardless of ride order or bike attribution.
                            # cloud_m must be a genuinely independent
                            # signal, not activity["distance"] itself -
                            # that field can already be a gps_track-
                            # derived correction (this poll's own sanity
                            # check, or an earlier poll's), which would
                            # let a track correction corroborate itself
                            # against the very track it came from.
                            # _cloud_distance_raw is stamped once, right
                            # after each fresh API fetch, before any local
                            # correction ever touches "distance", so it
                            # stays a trustworthy reference no matter how
                            # many corrections have run since.
                            raw = activity.get("_cloud_distance_raw")
                            cloud_m = float(raw) if raw else None
                            track_m = None
                            try:
                                details = await self.api.get_activity_detail(aid)
                                track_m = track_distance_m(details)
                            except Exception as err:  # noqa: BLE001
                                _LOGGER.debug(
                                    "Could not fetch GPS track to cross-check "
                                    "ble_live distance for activity %s: %s",
                                    aid, err,
                                )
                            if track_m is not None and ble_distance_implausible(
                                live_distance_m, track_m, cloud_m
                            ):
                                cloud_desc = (
                                    f"{cloud_m:.0f} m"
                                    if cloud_m is not None
                                    else "not independently verifiable"
                                )
                                _LOGGER.info(
                                    "Live distance for activity %s: rejecting "
                                    "%.0f m, disagrees with its GPS track "
                                    "(%.0f m, cloud was %s) by more than "
                                    "ordinary noise - keeping %s. "
                                    "start_odo=%.3f km @ %s (target %s), "
                                    "end_odo=%.3f km @ %s (target %s)",
                                    aid, live_distance_m, track_m, cloud_desc,
                                    activity.get("distance"),
                                    start_odo, start_odo_ts.isoformat(),
                                    start_time.isoformat(),
                                    end_odo, end_odo_ts.isoformat(),
                                    end_time.isoformat(),
                                )
                            else:
                                old = activity.get("distance")
                                activity["distance"] = round(live_distance_m, 1)
                                activity["_distance_source"] = "ble_live"
                                cache["odo"] = True
                                _LOGGER.info(
                                    "Live distance for activity %s: %.0f m (was %s). "
                                    "issue#31 forensic: start_odo=%.3f km @ %s (target %s), "
                                    "end_odo=%.3f km @ %s (target %s)",
                                    aid, live_distance_m, old,
                                    start_odo, start_odo_ts.isoformat(), start_time.isoformat(),
                                    end_odo, end_odo_ts.isoformat(), end_time.isoformat(),
                                )

            # ---- Consumption (live SoC in %) ----
            if soc_entity and not cache.get("soc"):
                start_soc_result = await get_state_at(self.hass, soc_entity, start_time)
                end_soc_result = await get_state_at(self.hass, soc_entity, end_time)
                capacity_wh = self.battery_capacity_wh(bike_id)
                if (
                    start_soc_result is not None
                    and end_soc_result is not None
                    and capacity_wh > 0
                ):
                    start_soc, _start_soc_ts = start_soc_result
                    end_soc, _end_soc_ts = end_soc_result
                    delta_pct = start_soc - end_soc
                    # Allow tiny negative drifts (regen, sensor noise).
                    if -2.0 <= delta_pct <= 100.0:
                        consumed_pct = max(0.0, delta_pct)
                        consumed_wh = (
                            consumed_pct * capacity_wh / 100.0
                        )
                        self._activity_consumption[aid] = {
                            "consumed_wh": round(consumed_wh, 1),
                            "capacity_wh": capacity_wh,
                            "is_exact": True,
                            "percentage": round(consumed_pct, 1),
                            "source": "ble_live",
                        }
                        cache["soc"] = True
                        state_changed = True
                        _LOGGER.info(
                            "Live consumption for activity %s: %.1f Wh (%.1f %%)",
                            aid, consumed_wh, consumed_pct,
                        )

        return state_changed

    def _sync_no_bikes_issue(self, bikes: list[dict[str, Any]] | None) -> None:
        """Show a repair issue while Bosch names no bike for this account.

        A login that works with the data sharing not active yet looks like an
        empty account, not like an error (issue #100). The issue says what is
        missing and clears itself once a bike shows up.
        """
        entry = self.config_entry
        if entry is None:
            return
        issue = no_bikes.issue_id(entry.entry_id)
        no_bikes.apply(
            bikes,
            create=lambda: ir.async_create_issue(
                self.hass,
                DOMAIN,
                issue,
                is_fixable=False,
                severity=ir.IssueSeverity.WARNING,
                translation_key=no_bikes.TRANSLATION_KEY,
                translation_placeholders={"account": entry.title},
            ),
            delete=lambda: ir.async_delete_issue(self.hass, DOMAIN, issue),
        )

    async def _update_bes2(self) -> dict[str, Any]:
        """Fetch + normalize eBike System 2 data into the BES3-shaped dict."""
        from . import bes2

        # Restore what was persisted: maintenance items, service-due overrides,
        # per-bike battery capacity, the odometer floor and the charge history.
        # The Smart System path does this in _async_update_data. This one used
        # to skip it, so for BES2 the store was written on every change but
        # never read back: all of it was gone after a restart, and the next
        # save replaced even what was still on disk with the empty in-memory
        # copy. Idempotent, so it costs nothing after the first poll.
        await self.async_load_persisted_state()

        try:
            raw_bikes = await self.api.get_bikes_bes2(self._bes2_serial, self._bes2_part)
        except AuthError as err:
            raise ConfigEntryAuthFailed(str(err)) from err
        except Exception as err:  # noqa: BLE001
            raise UpdateFailed(f"Error fetching BES2 bikes: {err}") from err

        bikes = [bes2.normalize_bike(b) for b in (raw_bikes or []) if isinstance(b, dict)]
        self._sync_no_bikes_issue(bikes)

        activities: list[dict[str, Any]] = []
        # Distinguishes "no rides" from "the fetch failed", which the empty
        # list alone cannot. The new-ride detection below needs that: seeding
        # its seen-set from a failed fetch would record zero known rides and
        # make the next successful poll fire an event for every ride in the
        # window at once.
        activities_fetched = False
        raw_acts: list[Any] = []
        try:
            raw_acts = await self.api.get_activities_bes2(limit=20, offset=0)
            # Bosch's "activity" is a TRIP holding one or more bike rides, and
            # an open trip keeps absorbing new rides under the SAME id. One
            # activity per ride is what makes a new ride a new id (issue #88);
            # trips with a single ride come through unchanged.
            activities = [
                ride
                for a in (raw_acts or []) if isinstance(a, dict)
                for ride in bes2.normalize_trip_activities(a)
            ]
            activities_fetched = True
        except Exception as err:  # noqa: BLE001
            _LOGGER.debug("Could not fetch BES2 activities: %s", err)

        # Newest first (the BES2 endpoint order is not guaranteed). startTime is
        # an ISO-8601 string, so a plain reverse string sort is chronological.
        # Ensures latest_activity is truly the newest and the map list order
        # matches the Smart System path.
        activities.sort(key=lambda a: str(a.get("startTime") or ""), reverse=True)

        # Summary-based pass first (see _apply_trick_check): covers every
        # activity from whatever "tricks" its own summary carries. The
        # detail-response override below then runs AFTER and overwrites
        # only when IT finds something, so a richer detail-based result
        # always wins without needing to guard against re-parsing.
        self._apply_trick_check(activities)

        latest_activity = activities[0] if activities else None
        latest_details = None
        if latest_activity is not None:
            # The detail endpoint is keyed by TRIP id; for a ride split out of
            # a multi-ride trip the activity id is not the trip id.
            raw_id = latest_activity.get("_bes2_trip_id") or latest_activity.get("id")
            if raw_id is not None:
                try:
                    detail = await self._bes2_trip_detail(str(raw_id), fresh=True)
                    latest_details, _scope = bes2.track_for_activity(detail, latest_activity)
                    if (latest_activity.get("_bes2_ride_count") or 0) < 2:
                        # Cadence, power, elevation and tricks are TRIP totals
                        # in the detail response. They describe this ride only
                        # when the trip has just the one; otherwise they would
                        # give a 0.4 km ride the totals of days of riding
                        # (issue #88), so they stay empty.
                        bes2.enrich_summary_from_detail(latest_activity, detail)
                        # Trick Check (see trick_check.py) is only confirmed on
                        # the Smart System activity summary, not (yet) BES2's -
                        # try the detail response too, best-effort, in case
                        # Bosch has it there instead.
                        trick = parse_trick_check(detail)
                        if trick is not None:
                            latest_activity["_trick_check"] = trick
                            latest_activity["_trick_hint"] = trick["has_any"]
                except Exception as err:  # noqa: BLE001
                    _LOGGER.debug("Could not fetch BES2 activity detail %s: %s", raw_id, err)

            # Debug aid for issue #88: what Bosch reports about the newest
            # trip, how it was split and, if it was not, why. Field NAMES and
            # counts only, never values.
            for trip in (raw_acts or []):
                if isinstance(trip, dict) and str(trip.get("id")) == str(raw_id):
                    n_split = sum(
                        1 for a in activities
                        if a.get("_bes2_trip_id") == str(raw_id)
                    )
                    rides_raw = trip.get("bikeRides")
                    first_ride = (
                        rides_raw[0] if isinstance(rides_raw, list) and rides_raw else None
                    )
                    _LOGGER.debug(
                        "BES2 newest trip %s: %d ride(s) in payload, "
                        "isCompleted=%s, %s, bikeRides chronological: %s, "
                        "latest ride track scope: %s, trip fields: %s, "
                        "first ride fields: %s",
                        raw_id,
                        len(rides_raw) if isinstance(rides_raw, list) else 0,
                        trip.get("isCompleted"),
                        (
                            f"split into {n_split} activities" if n_split
                            else f"NOT split: {bes2.trip_split_blocker(trip)}"
                        ),
                        latest_activity.get("_bes2_order_ok", "n/a"),
                        _scope if latest_details is not None else "none",
                        sorted(trip.keys()),
                        sorted(first_ride.keys()) if isinstance(first_ride, dict) else None,
                    )
                    break

        # Lifetime totals (Gesamt-km / Gesamt-Höhenmeter) from /statistics.
        # totalStatistics.distance feeds the existing odometer sensor (it reads
        # driveUnit.odometer in metres); elevationGain is exposed via a new
        # per-bike "Total Elevation Gain" sensor created when stats are present.
        stats: dict[str, Any] = {}
        try:
            stats = bes2.normalize_statistics(await self.api.get_statistics_bes2())
        except Exception as err:  # noqa: BLE001
            _LOGGER.debug("Could not fetch BES2 statistics: %s", err)
        if stats:
            for bike in bikes:
                if stats.get("total_distance_m") is not None:
                    bike.setdefault("driveUnit", {})["odometer"] = stats["total_distance_m"]
                bike["_bes2_statistics"] = stats

        # BES2 config entries are single-bike, so the account-wide latest
        # activity details are also this one bike's own (issue #47 follow-up
        # counterpart for the BES3 path's per-bike dict).
        latest_activity_details_by_bike: dict[str, Any] = {}
        if bikes and latest_details is not None:
            bid = bikes[0].get("id")
            if bid:
                latest_activity_details_by_bike[bid] = latest_details

        await self._fetch_capacity_testers(bikes, SYSTEM_BES2)
        await self._fetch_bes2_diagnosis_field_data(bikes)

        # New-ride events. This path rebuilds `activities` from scratch every
        # poll, so "new" means "an id no earlier poll reported". The very
        # first poll only seeds the set: it would otherwise fire one event
        # per ride in the fetched window the moment the integration is set
        # up. BES2 entries are single-bike, so every ride belongs to bikes[0].
        # Ids are kept even after they scroll out of the fetched window
        # (limit=20) rather than pruned to it, so a ride that reappears
        # because the window shifted cannot fire a second time. That grows
        # the set by one short string per ride ridden while HA is running,
        # which is nothing next to the activity list itself.
        seen_ids = {str(a.get("id")) for a in activities if a.get("id") is not None}
        if not activities_fetched:
            # Nothing was learned this poll, so nothing may be recorded as
            # seen and nothing may be reported as new.
            pass
        elif self._bes2_seen_activity_ids is None:
            self._bes2_seen_activity_ids = seen_ids
        else:
            fresh_ids = seen_ids - self._bes2_seen_activity_ids
            self._bes2_seen_activity_ids |= seen_ids
            if fresh_ids:
                bes2_bike_id = bikes[0].get("id") if bikes else None
                for activity in activities:
                    if str(activity.get("id")) in fresh_ids:
                        self._fire_new_activity(activity, bes2_bike_id)

        return {
            "bikes": bikes,
            "latest_activity": latest_activity,
            "all_activities": activities,
            "latest_activity_details": latest_details,
            "latest_activity_details_by_bike": latest_activity_details_by_bike,
            "activity_consumption": {},
            "activity_bike": {},
            "maintenance": self._maintenance,
            "service_overrides": self._service_overrides,
            "battery_capacity_wh": self._battery_capacity_wh,
            "range_estimate": None,
            "energy_window": {},
            "bike_pass": {},
            "service_records": {},
            "unassigned_activities": [],
            "capacity_testers": self._capacity_testers,
            "battery_field_data": self._battery_field_data,
            "drive_unit_field_data": self._drive_unit_field_data,
        }

    def _record_cobi_fetch(self, endpoint: str, err: BaseException | None) -> None:
        """Remember the outcome of one COBI request (see _cobi_fetch_status)."""
        result = cobi.fetch_result(err)
        self._cobi_fetch_status[endpoint] = {**result, "at": dt_util.utcnow()}
        if err is None:
            self._cobi_rejected[endpoint] = False
        elif cobi.refused(result["result"]):
            self._cobi_rejected[endpoint] = True

    async def _fetch_cobi_hubs(self) -> tuple[list[dict[str, Any]] | None, str | None]:
        """Fetch the hub list without letting its failure fail the poll.

        Issue #101: Bosch answered the hub list with a bare 400 right after
        a good sign in, the setup failed, and the rides, which nothing about
        the hubs depends on, were never fetched. Returns (hubs, None), or
        (None, error text) when the request failed; the caller keeps the last
        good hubs then. Logged like the ride list: one warning when the
        outage starts (with Bosch's reply and the token scope, the tester's
        only evidence), one info when it ends.

        An auth error still propagates (re-authentication), and so does a 401
        that api._get could not cure with a token refresh, as before.
        """
        previous = self._cobi_fetch_status.get("hubs")
        failing_before = previous is not None and previous.get("result") != "ok"
        try:
            raw_hubs = await self.api.get_hubs_cobi()
        except AuthError:
            raise
        except Exception as err:  # noqa: BLE001
            self._record_cobi_fetch("hubs", err)
            text = self._describe_fetch_error(err)
            scope = getattr(self.api, "access_token_scope", None)
            scope_text = f" [access token scope: {scope}]" if scope else ""
            # Issue #101: COBI finds the rider by "bosch-id"; names only, never values.
            ids = getattr(self.api, "access_token_user_ids", None)
            if scope and isinstance(ids, list):
                scope_text = f" [access token scope: {scope}; user ids: {', '.join(ids) or 'none'}]"
            if getattr(err, "status", None) == 401:
                raise UpdateFailed(
                    f"Error fetching COBI hubs: {text}{scope_text}"
                ) from err
            if failing_before:
                _LOGGER.debug(
                    "Bosch eBike: the COBI hub list is still unavailable: %s", text
                )
            else:
                _LOGGER.warning(
                    "Bosch eBike: the COBI hub list could not be fetched (%s%s). "
                    "The rides keep updating; the hubs are retried on every poll",
                    text,
                    scope_text,
                )
            return None, text
        self._record_cobi_fetch("hubs", None)
        if failing_before:
            _LOGGER.info("Bosch eBike: the COBI hub list is available again")
        return list(raw_hubs or []), None

    async def _update_cobi(self) -> dict[str, Any]:
        """Fetch COBI hubs and rides into the shape the platforms read.

        Neither list fails the poll on its own. The hub list goes through
        _fetch_cobi_hubs (issue #101): when it fails, the last good hubs
        stay. The ride list goes through _fetch_activities_isolated (issue
        #95): when it fails, the last good list stays, and after one
        successful fetch the totals never drop to unknown or 0. Only when
        both fail does the poll fail, with both errors in the message. Rides
        have no hub, so everything ride related is per account. There is no
        bike, so "bikes" is empty and every per-bike loop of the platforms
        creates nothing.
        """
        try:
            raw_hubs, hubs_error = await self._fetch_cobi_hubs()
        except AuthError as err:
            raise ConfigEntryAuthFailed(str(err)) from err
        hubs_fetched = raw_hubs is not None
        if hubs_fetched:
            self._cobi_raw_hubs = raw_hubs
        hubs = [
            hub for hub in (cobi.normalize_hub(raw) for raw in self._cobi_raw_hubs)
            if hub is not None
        ]

        async def fetch_activities() -> list[dict[str, Any]]:
            try:
                result = await self.api.get_activities_cobi()
            except AuthError:
                raise
            except Exception as err:  # noqa: BLE001
                self._record_cobi_fetch("activities", err)
                raise
            self._record_cobi_fetch("activities", None)
            return result

        try:
            raw_acts = await self._fetch_activities_isolated(fetch_activities)
        except AuthError as err:
            raise ConfigEntryAuthFailed(str(err)) from err
        activities_fetched = raw_acts is not None
        if activities_fetched:
            self._cobi_raw_activities = list(raw_acts)
            # One verdict for the whole list, not per ride (see cobi.py).
            unit, _counts = cobi.detect_duration_unit(self._cobi_raw_activities)
            activities = [
                act for act in (
                    cobi.normalize_activity(raw, unit)
                    for raw in self._cobi_raw_activities
                )
                if act is not None
            ]
            activities.sort(key=lambda a: str(a.get("startTime") or ""), reverse=True)
            self._all_activities = activities
            # Without this, activities_unknown would set every total to
            # unknown during any later outage of the ride list.
            self._initial_import_done = True

            # New-ride events: the first successful fetch only seeds the set,
            # so neither the setup nor a fetch that failed until now turns
            # the whole history into "new" rides.
            seen = {a["id"] for a in activities}
            if self._cobi_seen_activity_ids is None:
                self._cobi_seen_activity_ids = seen
            else:
                fresh = seen - self._cobi_seen_activity_ids
                self._cobi_seen_activity_ids |= seen
                for activity in reversed(activities):
                    if activity["id"] in fresh:
                        self._fire_new_activity(activity, self.cobi_account_id)

            # Only a real answer on both lists says anything about the data
            # sharing; a failed hub list leaves the hubs at the last state.
            if hubs_fetched:
                self._sync_no_cobi_data_issue(cobi.data_missing(hubs, activities))

        self._sync_cobi_rejected_issue(any(self._cobi_rejected.values()))
        if not hubs_fetched and not activities_fetched:
            # The setup then retries with nothing loaded, and the log line is
            # all a tester has: both of Bosch's replies, and the token scope
            # (already at the end of the activity error).
            raise UpdateFailed(
                f"Error fetching COBI hubs and activities: hubs: {hubs_error}; "
                f"activities: {self._activities_error}"
            )

        return {
            "bikes": [],
            "cobi_hubs": hubs,
            "latest_activity": self._all_activities[0] if self._all_activities else None,
            "all_activities": self._all_activities,
            "latest_activity_details": None,
            "latest_activity_details_by_bike": {},
            "activity_consumption": {},
            "activity_bike": {},
            "maintenance": {},
            "service_overrides": {},
            "battery_capacity_wh": {},
            "range_estimate": None,
            "energy_window": {},
            "bike_pass": {},
            "service_records": {},
            "unassigned_activities": [],
            "capacity_testers": {},
            "battery_field_data": {},
            "drive_unit_field_data": {},
        }

    def _sync_no_cobi_data_issue(self, missing: bool) -> None:
        """Show a repair issue while Bosch lists neither a hub nor a ride.

        Same pattern as _sync_no_bikes_issue, with its own text: for COBI it
        is the data sharing of the COBI account that is missing, not a bike
        in the eBike Manager. Clears itself, and never fails the poll.
        """
        entry = self.config_entry
        if entry is None:
            return
        issue = f"{COBI_NO_DATA_ISSUE}_{entry.entry_id}"
        try:
            if missing:
                ir.async_create_issue(
                    self.hass,
                    DOMAIN,
                    issue,
                    is_fixable=False,
                    severity=ir.IssueSeverity.WARNING,
                    translation_key=COBI_NO_DATA_ISSUE,
                    translation_placeholders={"account": entry.title},
                )
            else:
                ir.async_delete_issue(self.hass, DOMAIN, issue)
        except Exception:  # noqa: BLE001
            _LOGGER.exception("Bosch eBike: could not update the COBI data issue")

    def _sync_cobi_rejected_issue(self, rejected: bool) -> None:
        """Show a repair issue while Bosch refuses a COBI list with 400 or 403.

        Issue #101: a good sign in, then a 400 on the hub list. Most likely
        the data sharing for this app is not (yet) active in the Data Act
        portal. Clears itself once the refused list loads again, and never
        fails the poll.
        """
        entry = self.config_entry
        if entry is None:
            return
        issue = f"{COBI_REJECTED_ISSUE}_{entry.entry_id}"
        try:
            if rejected:
                ir.async_create_issue(
                    self.hass,
                    DOMAIN,
                    issue,
                    is_fixable=False,
                    severity=ir.IssueSeverity.WARNING,
                    translation_key=COBI_REJECTED_ISSUE,
                    translation_placeholders={"account": entry.title},
                )
            else:
                ir.async_delete_issue(self.hass, DOMAIN, issue)
        except Exception:  # noqa: BLE001
            _LOGGER.exception("Bosch eBike: could not update the COBI rejected issue")

    async def _bes2_trip_detail(
        self, trip_id: str, fresh: bool = False
    ) -> dict[str, Any]:
        """Raw BES2 detail of one trip, shared between its per-ride activities.

        One trip surfaces as several activities (issue #88), and the heatmap
        asks for all of them at once. Without sharing, every ride of a trip
        would trigger its own identical API call. ``fresh=True`` (the
        periodic poll) bypasses the shared copy: a trip that just gained a
        ride must not be served a response from before that ride.
        """
        lock = self._bes2_detail_locks.setdefault(trip_id, asyncio.Lock())
        async with lock:
            now = time.monotonic()
            hit = self._bes2_detail_cache.get(trip_id)
            if (
                not fresh
                and hit is not None
                and now - hit[0] < BES2_DETAIL_SHARE_SECONDS
            ):
                return hit[1]
            detail = await self.api.get_activity_detail_bes2(trip_id)
            # Drop expired copies so this never holds more than the trips
            # fetched in the last couple of minutes.
            self._bes2_detail_cache = {
                k: v for k, v in self._bes2_detail_cache.items()
                if now - v[0] < BES2_DETAIL_SHARE_SECONDS
            }
            self._bes2_detail_cache[trip_id] = (now, detail)
            return detail

    async def fetch_track_detail(self, activity_id: Any) -> dict[str, Any]:
        """Return an activity detail as ``{"activityDetails": [...]}``.

        System-aware so the map/track websockets work for both generations:
        BES2 uses the eBike-System-2 endpoint and is flattened via
        ``bes2.normalize_track`` into the same point shape the Smart System
        detail already has.
        """
        if self._system == SYSTEM_COBI:
            # COBI rides have no track; the map and heatmap get none.
            return {"activityDetails": []}
        if self._system == SYSTEM_BES2:
            from . import bes2
            # A ride split out of a multi-ride trip (issue #88) has no detail
            # of its own: the endpoint is keyed by the TRIP id, and the ride's
            # route is cut out of the trip's response when the track data
            # allows it (see bes2.track_for_activity).
            trip_id = bes2.trip_id_of(activity_id) or str(activity_id)
            raw = await self._bes2_trip_detail(trip_id)
            activity = next(
                (
                    a for a in ((self.data or {}).get("all_activities") or [])
                    if str(a.get("id")) == str(activity_id)
                ),
                None,
            )
            track, scope = bes2.track_for_activity(raw, activity)
            # "scope" tells callers whether this is the ride's own route or
            # the whole trip's; "primary" marks the one ride of a trip that
            # should draw the whole-trip route when several rides share it.
            track["scope"] = scope
            track["primary"] = (
                bool(activity.get("_bes2_primary", True)) if activity else True
            )
            return track
        return await self.api.get_activity_detail(activity_id)

    async def _recheck_recent_activity_distances(self) -> None:
        """Issue #31: correct recent NON-latest activities from their GPS track.

        The latest-activity check only fixes _all_activities[0]. But a ride's
        full cloud GPS track can finish uploading only AFTER a newer ride has
        appeared (the morning commute, finalized only in the evening), so the
        morning ride would otherwise freeze on its partial summary forever.
        Refetch the track of the most recent still-unconfirmed activities
        (bounded by a 48 h window and a fetch cap) every poll and correct them
        upwards once their full track is available. Index 0 is handled above.
        A `gps_track`-confirmed distance is skipped (nothing would change on
        a repeat check against the same track). A `ble_live` distance is
        normally more precise than a GPS track and is skipped too - but only
        once a real track has actually been fetched and compared against it
        (`_ble_track_checked`, set only when the track was available, so a
        still-uploading track is retried on a later poll rather than locking
        the activity out). The comparison itself uses a much stricter margin
        than a raw cloud summary (see `corrected_track_distance`'s
        `min_ratio`/`min_absolute_m`), so ordinary GPS noise never overrides
        a good BLE value - only a genuinely wrong one, like an odometer
        sample that matched the wrong ride (issue #31), self-heals this way.
        """
        if getattr(self, "is_bes2", False):
            return  # BES2 uses a different track endpoint (handled elsewhere).
        if len(self._all_activities) < 2:
            return
        cutoff = dt_util.utcnow() - timedelta(hours=48)
        max_fetches = 5
        fetched = 0
        for act in self._all_activities[1:30]:
            if fetched >= max_fetches:
                break
            src = act.get("_distance_source")
            if src == "gps_track":
                continue
            if src == "ble_live" and act.get("_ble_track_checked"):
                continue
            aid = act.get("id")
            if not aid:
                continue
            end_time = parse_iso_utc(act.get("endTime")) or parse_iso_utc(
                act.get("startTime")
            )
            if end_time is None or end_time < cutoff:
                continue
            fetched += 1
            try:
                details = await self.api.get_activity_detail(aid)
            except Exception as err:  # noqa: BLE001
                _LOGGER.debug(
                    "issue#31 recheck: detail fetch failed for %s: %s", aid, err
                )
                continue
            track_m = track_distance_m(details)
            summary_m = float(act.get("distance") or 0)
            _LOGGER.debug(
                "issue#31 recheck activity %s: summary=%.0f m track=%s source=%s",
                aid, summary_m,
                ("%.0f" % track_m) if track_m is not None else None,
                src or "cloud",
            )
            if src == "ble_live":
                # ble_live is normally more precise than a GPS track, so
                # require a much larger, unmistakable gap (not the 5 %/200 m
                # noise band used for a raw cloud summary) before letting the
                # track override it - ordinary GPS jitter must never win.
                corrected = corrected_track_distance(
                    summary_m, track_m, min_ratio=2.0, min_absolute_m=1000.0
                )
            else:
                corrected = corrected_track_distance(summary_m, track_m)
            if corrected is not None:
                act["distance"] = corrected
                act["_distance_source"] = "gps_track"
                _LOGGER.info(
                    "Distance for activity %s corrected from GPS track "
                    "(recheck): %.0f m (%s said %.0f m)",
                    aid, corrected, src or "summary", summary_m,
                )
            elif src == "ble_live" and track_m is not None:
                # Only mark as checked once a real track was actually
                # compared - if the track hasn't uploaded yet (track_m is
                # None), leave it eligible for retry on a later poll.
                act["_ble_track_checked"] = True

    @staticmethod
    def _activity_sort_key(a: dict[str, Any]) -> tuple[str, str, str]:
        """Deterministic (startTime, id, endTime) ordering key (issue #57).

        ISO-8601 timestamps sort correctly as plain strings, no parsing
        needed. ``id`` is the primary tiebreak on equal startTime, but some
        real Bosch activity summaries arrive with a missing/empty ``id``
        (this file already guards against that elsewhere), which would
        collapse two same-instant activities to an identical key and fall
        back to whatever (unreliable) order the cloud happened to return
        them in. ``endTime`` is added as a third level so even two
        id-less, same-instant entries almost always still resolve
        deterministically, since two genuinely different rides essentially
        never share both a start AND an end instant.

        The SAME key must be used everywhere this integration orders
        activities by recency (initial import's sort, and
        ``_newest_by_start_time`` below) - using different keys in
        different places can make them disagree on a tie and produce a
        spurious "new activity" on the very first poll after import.
        """
        return (
            str(a.get("startTime") or ""),
            str(a.get("id") or ""),
            str(a.get("endTime") or ""),
        )

    @staticmethod
    def _newest_by_start_time(
        activities: list[dict[str, Any]],
    ) -> dict[str, Any] | None:
        """The activity with the latest startTime, or None if empty.

        Never trusts the list's own order (issue #57): Bosch's cloud
        sort=-startTime has been observed to keep reporting a stale
        activity as item 0 for some accounts, indefinitely, so item 0 is
        re-derived here by actually comparing startTime instead, using the
        same deterministic key as the initial import's sort (see
        ``_activity_sort_key``), so the result is a pure function of which
        activities are present, never of the (unreliable) order the cloud
        happened to return them in this poll - otherwise two same-instant
        activities could flip back and forth as "latest" every poll purely
        from batch-order noise.
        """
        if not activities:
            return None
        return max(activities, key=BoschEBikeCoordinator._activity_sort_key)

    @staticmethod
    def _preserve_derived_distance(old: dict[str, Any], fresh: dict[str, Any]) -> None:
        """Copy a derived distance (and its markers) from *old* onto *fresh*.

        A fresh cloud copy of an activity would otherwise silently revert a
        previously derived ble_live/gps_track distance back to the raw cloud
        summary - and since both enrichment mechanisms are keyed by activity
        id and never re-fire once done (`_live_enrichment_cache` for
        ble_live, `_ble_track_checked` for the recheck loop), losing it here
        would be permanent, not just until the next poll (issue #31).
        A gps_track value is only kept while it is still >= the fresh cloud
        summary: tracks are fetched once and can be stale (ride still
        uploading), so a GROWING summary must win over a stale
        track-derived value.
        """
        src = old.get("_distance_source")
        if src == "ble_live" or (
            src == "gps_track"
            and float(old.get("distance") or 0) >= float(fresh.get("distance") or 0)
        ):
            fresh["distance"] = old.get("distance")
            fresh["_distance_source"] = src
        if old.get("_ble_track_checked"):
            fresh["_ble_track_checked"] = True

    def _apply_trick_check(self, activities: list[dict[str, Any]]) -> None:
        """Parse and attach Trick Check data (see trick_check.py) to each activity.

        Always (re)parses `tricks` directly off the activity/summary dict -
        parse_trick_check() is pure and cheap, so there is no benefit to
        skipping/caching and no staleness risk from doing so. In
        _update_bes2, this runs BEFORE the latest-activity detail-response
        enrichment, which unconditionally overwrites _trick_check/_trick_hint
        only when IT finds something, so a richer detail-based result always
        wins without this method needing to know about that special case.
        """
        for activity in activities:
            if not isinstance(activity, dict):
                continue
            trick = parse_trick_check(activity)
            if trick is not None:
                activity["_trick_check"] = trick
            activity["_trick_hint"] = bool(trick and trick["has_any"])

    def _fire_new_activity(
        self, activity: dict[str, Any], bike_id: str | None
    ) -> None:
        """Fire EVENT_NEW_ACTIVITY for one freshly appeared ride.

        Callers are responsible for firing this only for genuinely new rides
        (see the event's comment in const.py) and for calling it only after
        bike attribution has run for this poll - the activity dict holds
        Bosch's own bikeId, but the bike a ride counts for is what the
        attribution decided (a manual assignment can overrule Bosch), and that
        lives in the separate _activity_bike mapping, so bike_id has to be
        passed in. The payload itself is built by activity_event.py, which is
        import-free of Home Assistant so the test suite can cover it.
        """
        self.hass.bus.async_fire(
            EVENT_NEW_ACTIVITY, build_new_activity_payload(activity, bike_id)
        )

    @property
    def activities_error(self) -> str | None:
        """Why the activity list is unavailable right now, None while it is fine."""
        return self._activities_error

    @property
    def activities_error_since(self) -> datetime | None:
        """When the current activity list outage began, None while it is fine."""
        return self._activities_error_since

    @property
    def manual_activity_bike(self) -> dict[str, str]:
        """Rides the user assigned to a bike by hand; they overrule everything else."""
        return dict(self._manual_activity_bike)

    @property
    def activities_unknown(self) -> bool:
        """True while the activity list fails and none was loaded in this run.

        An empty list then means "not loaded", not "no rides", so the ride
        counters read unknown instead of 0. A 0 on a total_increasing sensor
        makes the long term statistics add every ride again once Bosch
        answers (issue #95). After one successful import the counters keep
        their last value through an outage, and an account that really has no
        rides still reads 0.
        """
        return self._activities_error is not None and not self._initial_import_done

    @staticmethod
    def _describe_fetch_error(err: Exception) -> str:
        """One line for the log: error class, message and Bosch's own reply.

        aiohttp's ClientResponseError prints as "404, message='Not Found',
        url='...'"; api._get attaches the shortened response body as .body,
        and that is the part that says what Bosch actually objected to.
        """
        text = f"{type(err).__name__}: {err}"
        body = " ".join(str(getattr(err, "body", "") or "").split())
        if body:
            text += f" (Bosch replied: {body[:200]})"
        return text

    async def _fetch_activities_isolated(
        self, fetch: Any
    ) -> list[dict[str, Any]] | None:
        """Run one activity-list request so that its failure cannot fail the poll.

        The activity list is the one thing a poll fetches that nothing else
        depends on: bikes, bike pass, service book, capacity testers and the
        live-data sensors all come from other endpoints. On 2026-11-03 Bosch's
        activity endpoint began answering 404 for every account (issue #95).
        The request sat in the same try as get_bikes(), so every poll failed:
        all cloud entities went unavailable, and a restart during the outage
        left the entry stuck in "setup error, retrying" with nothing loaded.

        An auth error still propagates, re-authentication is the only cure for
        that. Anything else is remembered, logged once per outage (one warning
        when it starts, one info when it ends) and retried on the next poll.
        Returns None when the request failed.
        """
        try:
            result = await fetch()
        except AuthError:
            raise
        except Exception as err:  # noqa: BLE001
            text = self._describe_fetch_error(err)
            # Whether the token carries the activity scopes is the first thing
            # to ask when Bosch refuses a request that used to work (issue #95).
            scope = getattr(self.api, "access_token_scope", None)
            if scope:
                text += f" [access token scope: {scope}]"
            if self._activities_error is None:
                self._activities_error_since = dt_util.utcnow()
                _LOGGER.warning(
                    "Bosch eBike: the activity list could not be fetched (%s). "
                    "Bikes, service book and the other cloud data keep updating; "
                    "the activities are retried on every poll and picked up as "
                    "soon as Bosch answers again",
                    text,
                )
            else:
                _LOGGER.debug(
                    "Bosch eBike: the activity list is still unavailable: %s", text
                )
            self._activities_error = text
            return None
        if self._activities_error is not None:
            _LOGGER.info(
                "Bosch eBike: the activity list is available again (it had been "
                "failing since %s)",
                self._activities_error_since,
            )
            self._activities_error = None
            self._activities_error_since = None
        return result

    def _persist_refreshed_tokens(self) -> None:
        """Write a refreshed token pair back into the config entry.

        api._get refreshes an expired access token on its own, and Bosch may
        rotate the refresh token with it. Until the new pair is in the entry
        it exists only in memory, and a restart would log in with the old one
        and end in a reauthentication. Writes only when a token changed, so a
        poll without a refresh costs no storage write.
        """
        entry = self.config_entry
        if entry is None:
            return
        if (
            self.api.access_token == entry.data.get("access_token")
            and self.api.refresh_token == entry.data.get("refresh_token")
        ):
            return
        self.hass.config_entries.async_update_entry(
            entry,
            data={
                **entry.data,
                "access_token": self.api.access_token,
                "refresh_token": self.api.refresh_token,
            },
        )

    async def _async_update_data(self) -> dict[str, Any]:
        """Fetch bikes and activities from Bosch API."""
        if self._system in (SYSTEM_BES2, SYSTEM_COBI):
            # In a finally: api._get may have refreshed the tokens before a
            # later request of the same poll failed, and the refresh token it
            # replaced may already be void at Bosch.
            try:
                if self._system == SYSTEM_COBI:
                    return await self._update_cobi()
                return await self._update_bes2()
            finally:
                self._persist_refreshed_tokens()

        # Rides spotted for the first time, as (id, activity) pairs. They are
        # collected here but only turned into events much further down, once
        # bike attribution has run - the event carries a bike_id, and that
        # mapping does not exist yet at the point where a new ride is spotted.
        #
        # Held on the coordinator rather than in a local, because several
        # unguarded awaits sit between the two points (live enrichment, state
        # persistence, capacity testers). If one of them raises, the poll
        # fails - but the ride is already in _all_activities by then, so no
        # later poll would ever see it as new again and the event would be
        # lost for good. Carrying the list across the failure lets the next
        # successful poll fire it.
        new_activities = self._pending_new_activities

        try:
            try:
                bikes = await self.api.get_bikes()
            except ClientResponseError as err:
                if err.status == 403:
                    # Token valid, but the bike is not shared (yet): the same
                    # missing data sharing as an empty list (issue #100).
                    self._sync_no_bikes_issue([])
                raise
            self._sync_no_bikes_issue(bikes)

            if not self._initial_import_done:
                # First run: import ALL activities
                if self._activities_error is None:
                    _LOGGER.info(
                        "Bosch eBike: Initial import — fetching all activities..."
                    )
                imported = await self._fetch_activities_isolated(
                    self.api.get_all_activities
                )
                # None: the request failed (issue #95, already logged). The
                # import is simply tried again on the next poll;
                # _initial_import_done stays False, and that is what keeps the
                # steps further down that derive persisted state from the
                # activity list from running on an empty one.
                if imported is not None:
                    # Stamp the untouched cloud distance before anything else
                    # ever writes to "distance" (gps_track/ble_live
                    # corrections) - _enrich_activities_with_live_data() needs
                    # a value it can trust is genuinely independent of its own
                    # corrections, not one persisted-but-stale marker like
                    # _distance_source (issue #31/#54 corroboration fix).
                    for a in imported:
                        a["_cloud_distance_raw"] = a.get("distance")
                    # issue #57: never trust the cloud's own sort=-startTime
                    # ordering across pages - re-derive newest-first ourselves,
                    # the same defensive re-sort already used for the BES2
                    # endpoint's similarly unreliable ordering. Some accounts
                    # have been observed to have Bosch keep reporting a stale
                    # activity as "latest" indefinitely, even right after a
                    # fresh full import. Uses the exact same key as
                    # _newest_by_start_time() below, so the two never disagree
                    # on a startTime tie.
                    imported.sort(key=self._activity_sort_key, reverse=True)
                    self._all_activities = imported
                    self._initial_import_done = True
                    _LOGGER.info(
                        "Bosch eBike: Initial import complete — %d activities loaded",
                        len(self._all_activities),
                    )
            else:
                # Subsequent runs: fetch a small batch of recent activities
                # rather than trusting a bare "latest" (limit=1) fetch -
                # issue #57 showed Bosch's own sort=-startTime can keep
                # reporting the same stale activity as "latest" indefinitely
                # for some accounts, which a single-item fetch has no way to
                # ever notice or correct. Re-derive the true newest by
                # comparing startTime ourselves.
                recent = await self._fetch_activities_isolated(
                    self.api.get_recent_activities
                )
                if recent is None:
                    # The request failed (issue #95, already logged). Carry on
                    # as for a batch with nothing new: the merge below does
                    # nothing for an empty list and leaves everything already
                    # tracked as it is, and the next poll tries again.
                    recent = []
                # Same stamp as the initial import above, covering both the
                # "latest" merge and the backfill items below (both are
                # references into `recent`, not copies).
                for a in recent:
                    a["_cloud_distance_raw"] = a.get("distance")
                latest = self._newest_by_start_time(recent)
                current_start = (
                    str(self._all_activities[0].get("startTime") or "")
                    if self._all_activities
                    else ""
                )
                # Never let a batch that happens to omit the activity we
                # already track as latest regress us to something older.
                if latest and str(latest.get("startTime") or "") >= current_start:
                    latest_id = latest.get("id")
                    if self._all_activities and self._all_activities[0].get("id") == latest_id:
                        # Same activity, update in place.
                        self._preserve_derived_distance(self._all_activities[0], latest)
                        self._all_activities[0] = latest
                    else:
                        # A genuinely newer activity than the current index 0
                        # - it may already exist further down the list (e.g.
                        # issue #57: the cloud previously reported an older
                        # activity as "latest" and we imported this one in
                        # its correct, lower position already). Preserve any
                        # distance already derived for it there the same way
                        # as above, then drop the old entry before
                        # prepending so it isn't duplicated.
                        existing_idx = next(
                            (
                                i
                                for i, a in enumerate(self._all_activities)
                                if a.get("id") == latest_id
                            ),
                            None,
                        )
                        if existing_idx is not None:
                            old = self._all_activities.pop(existing_idx)
                            self._preserve_derived_distance(old, latest)
                        self._all_activities.insert(0, latest)
                        _LOGGER.info(
                            "Bosch eBike: New activity detected: %s", latest.get("title")
                        )
                        # Only when this ride was not already tracked further
                        # down the list: existing_idx being set means we knew
                        # about it and Bosch merely started reporting it as
                        # "latest" (issue #57), which is not a new ride.
                        if existing_idx is None:
                            new_activities.append((latest.get("id"), latest))

                # Backfill any OTHER activities in this same batch that are
                # not yet tracked at all. Only the single overall-newest one
                # is merged above - if two separate rides finish within the
                # same poll interval (DEFAULT_SCAN_INTERVAL), the earlier of
                # the two would otherwise never become "latest" on any poll
                # (a later poll's newest is always >= it) and would be
                # silently, permanently missing from every downstream
                # computation. No extra API call needed, `recent` already
                # has them.
                known_ids = {
                    a.get("id") for a in self._all_activities if a.get("id")
                }
                # A tracked activity that arrived with a missing/falsy id
                # (a real, observed Bosch response shape) can never appear
                # in known_ids, so a later poll where the same ride shows
                # up in `recent` with an id now populated would otherwise
                # look "missing" and get appended as a duplicate. Fall back
                # to startTime for those - two genuinely different rides
                # essentially never share one, and skipping a coincidental
                # match is a far safer failure mode than a silent duplicate.
                known_start_times = {
                    str(a.get("startTime") or "")
                    for a in self._all_activities
                    if not a.get("id")
                }
                missing = [
                    a
                    for a in recent
                    if a.get("id")
                    and a.get("id") not in known_ids
                    and str(a.get("startTime") or "") not in known_start_times
                ]
                if missing:
                    new_activities.extend((a.get("id"), a) for a in missing)
                    self._all_activities.extend(missing)
                    self._all_activities.sort(
                        key=self._activity_sort_key, reverse=True
                    )
                    _LOGGER.info(
                        "Bosch eBike: Backfilled %d activity(ies) missed by an "
                        "earlier poll: %s",
                        len(missing),
                        ", ".join(a.get("title") or a.get("id", "?") for a in missing),
                    )

                # Refresh _cloud_distance_raw for every already-tracked
                # activity that still appears in this poll's recent batch,
                # not just the merged "latest"/backfilled ones - a gps_track
                # correction only ever loses to the cloud's own summary
                # once it independently catches up, so this reference needs
                # to track new data whenever it is available, not stay
                # frozen at whatever was first seen (issue #31/#54).
                #
                # Read from _cloud_distance_raw, NOT "distance": the
                # "latest"/"existing_idx" merge above may have called
                # _preserve_derived_distance(old, latest), which mutates
                # "distance" in place on the SAME dict object that is
                # still sitting inside `recent` (self._newest_by_start_time
                # returns a live reference, not a copy) - reading
                # "distance" back out of `recent` here would silently pick
                # up that locally-derived value instead of the untouched
                # raw one the earlier stamp loop already captured.
                recent_raw = {
                    a.get("id"): a.get("_cloud_distance_raw")
                    for a in recent
                    if a.get("id")
                }
                for act in self._all_activities:
                    aid = act.get("id")
                    if aid in recent_raw:
                        act["_cloud_distance_raw"] = recent_raw[aid]

        except AuthError as err:
            raise ConfigEntryAuthFailed(str(err)) from err
        except Exception as err:
            raise UpdateFailed(f"Error fetching data: {err}") from err

        self._persist_refreshed_tokens()

        latest_activity = self._all_activities[0] if self._all_activities else None

        # Fetch GPS details for the latest activity (for start/end coordinates)
        if latest_activity:
            activity_id = latest_activity.get("id")
            # Fetch the GPS track for the latest activity. We refetch on every
            # poll while the ride stays the latest one AND its distance is not
            # yet confirmed from a derived source: the track can still be
            # uploading when we first see the activity (the ride may not be
            # finished in the Flow app yet), so a later poll may carry the full
            # track the distance sanity-check below needs (issue #31).
            distance_confirmed = latest_activity.get("_distance_source") in (
                "ble_live",
                "gps_track",
            )
            if activity_id and (
                activity_id != self._latest_activity_id or not distance_confirmed
            ):
                try:
                    details = await self.api.get_activity_detail(activity_id)
                    self._latest_activity_details = details
                    self._latest_activity_id = activity_id
                except Exception as err:  # noqa: BLE001
                    # GPS details are optional - never fail the whole update.
                    _LOGGER.debug(
                        "Could not fetch GPS details for activity %s: %s",
                        activity_id, err,
                    )

            # Sanity-check the summary distance against the GPS track
            # (issue #31): the cloud summary sometimes reports fewer metres
            # than the recorded track covers. Only ever corrects UPWARDS
            # (a partially uploaded track must never shrink the value) and
            # never touches a BLE-derived distance.
            if (
                self._latest_activity_details
                and self._latest_activity_id == activity_id
                and latest_activity.get("_distance_source") != "ble_live"
            ):
                track_m = track_distance_m(self._latest_activity_details)
                summary_m = float(latest_activity.get("distance") or 0)
                # Diagnostic (issue #31): record what we compared each poll, so a
                # future failure shows whether the cloud track was still partial.
                _LOGGER.debug(
                    "issue#31 latest activity %s: summary=%.0f m track=%s",
                    activity_id, summary_m,
                    ("%.0f" % track_m) if track_m is not None else None,
                )
                corrected = corrected_track_distance(summary_m, track_m)
                if corrected is not None:
                    latest_activity["distance"] = corrected
                    latest_activity["_distance_source"] = "gps_track"
                    _LOGGER.info(
                        "Distance for activity %s corrected from GPS track: "
                        "%.0f m (summary said %.0f m)",
                        activity_id, corrected, summary_m,
                    )

        # Issue #31: also recheck recent NON-latest activities, whose full GPS
        # track can finish uploading only after a newer ride has appeared.
        await self._recheck_recent_activity_distances()

        # Restore persisted consumption state on first run
        await self.async_load_persisted_state()

        # Everything in this block derives persisted state from the activity list,
        # so it only runs on a poll where that list is current: the first import
        # has succeeded AND this poll's request worked (issue #95). Before the
        # first import _all_activities is empty, which does NOT mean "no rides";
        # during an outage on a running instance the list is merely stale while
        # the bike list is not. Either way the consumption tracker would move
        # its baseline (_prev_delivered_wh, _prev_activity_ids) past rides it has
        # not seen yet, so those rides later get no energy at all or the Wh is
        # spread over the wrong ones, and the attribution would match odometers
        # against a list that is missing the newest ride. The first current poll
        # then gives the same result as before this change, when a failed poll
        # skipped the whole block.
        state_changed = False
        if self._initial_import_done and self._activities_error is None:
            # Bike attribution: by the bikeId Bosch delivers with a ride, else by
            # odometer-matching (only meaningful for multi-bike accounts; for
            # single-bike accounts every activity is attributed to that bike).
            # Runs BEFORE battery consumption tracking and live-data enrichment
            # below, both of which need the current attribution to pick the right
            # bike's capacity / live sensors per activity (issue #44). Getting
            # this order wrong once already caused live enrichment to use stale
            # attribution from the prior poll; the same applies to consumption.
            new_attribution = self.attribute_activities_to_bikes(bikes, self._all_activities)
            merged_attribution = merge_manual_overrides(new_attribution, self._manual_activity_bike)
            state_changed = merged_attribution != self._activity_bike
            if state_changed:
                self._activity_bike = merged_attribution

            # Issue #47 follow-up: activities neither the bikeId nor the
            # odometer-matching above could assign to a bike, minus any the
            # user has since manually assigned via the options flow.
            self._unassigned_activities = compute_unassigned_activities(
                self._all_activities, self._activity_bike, len(bikes)
            )

            # Battery consumption tracking via Wh delta
            if self._track_battery_consumption(bikes):
                state_changed = True

            # Optional: override distance / consumption with live BLE values
            # from the user-configured sensors. Replaces cloud-derived numbers
            # for any activity where a fresh recorder sample exists at both
            # tour start and end.
            if await self._enrich_activities_with_live_data():
                state_changed = True

        # Service & maintenance reminders
        if self._check_service_and_maintenance(bikes):
            state_changed = True

        # Estimated range: distance-weighted Wh/km over the last ~500 km,
        # computed from data already in memory (no extra API calls).
        range_estimate: dict[str, dict[str, Any]] = {}
        single_bike = len(bikes) == 1
        for bike in bikes:
            bid = bike.get("id")
            if not bid:
                continue
            est = compute_range_estimate(
                self._all_activities,
                self._activity_bike,
                self._activity_consumption,
                bid,
                fallback_all=single_bike,
            )
            # Kept even while there is no value yet: the sensors then show
            # how many tours were used and ignored, which is the only way to
            # see why they are empty, and the log line is the first thing to
            # read when someone reports a range that looks wrong (issue #78).
            range_estimate[bid] = est
            log_key = range_estimate_log_key(est)
            if self._range_log_keys.get(bid) != log_key:
                self._range_log_keys[bid] = log_key
                _LOGGER.info(
                    "Range estimate for bike %s: %s",
                    bid, describe_range_estimate(est),
                )

        # Charging energy over rolling 7/30/365-day windows, per bike -
        # computed from data already in memory (no extra API calls). Feeds
        # the dashboard card's optional charging-cost summary.
        energy_window: dict[str, dict[str, float]] = {}
        for bike in bikes:
            bid = bike.get("id")
            if not bid:
                continue
            windows = compute_energy_windows(
                self._all_activities,
                self._activity_bike,
                self._activity_consumption,
                bid,
                dt_util.utcnow(),
                fallback_all=single_bike,
            )
            if windows:
                energy_window[bid] = windows

        # Per-bike GPS details for the latest ride (issue #47 follow-up):
        # each bike needs its OWN latest activity's GPS details, not the
        # account-wide latest_activity_details fetched above. Reuses that
        # fetch when a bike's own latest ride is also the account-wide
        # latest (the common case, zero extra cost); only fetches
        # separately when it differs, guarded by the same
        # distance-confirmed staleness check as the account-wide fetch.
        for bike in bikes:
            bid = bike.get("id")
            if not bid:
                continue
            bike_latest = self._bike_latest_activity(bid, fallback_all=single_bike)
            if not bike_latest:
                continue
            bike_activity_id = bike_latest.get("id")
            if not bike_activity_id:
                continue
            if bike_activity_id == self._latest_activity_id:
                self._latest_activity_details_by_bike[bid] = self._latest_activity_details
                self._latest_activity_id_by_bike[bid] = bike_activity_id
                continue
            distance_confirmed = bike_latest.get("_distance_source") in (
                "ble_live",
                "gps_track",
            )
            if (
                self._latest_activity_id_by_bike.get(bid) == bike_activity_id
                and distance_confirmed
            ):
                continue
            try:
                details = await self.api.get_activity_detail(bike_activity_id)
                self._latest_activity_details_by_bike[bid] = details
                self._latest_activity_id_by_bike[bid] = bike_activity_id
            except Exception as err:  # noqa: BLE001
                _LOGGER.debug(
                    "Could not fetch GPS details for bike %s activity %s: %s",
                    bid, bike_activity_id, err,
                )

        if state_changed:
            await self._async_save_state()

        # Per-bike Data Act endpoints (Bike Pass + Digital Service Book).
        # Fetched every poll; each call is isolated so a failure never fails
        # the whole update (mirrors the GPS-details handling above).
        # Prune stale entries so a removed bike's data does not linger forever.
        current_ids = {b.get("id") for b in bikes if b.get("id")}
        for stale in [k for k in self._bike_pass if k not in current_ids]:
            del self._bike_pass[stale]
        for stale in [k for k in self._service_records if k not in current_ids]:
            del self._service_records[stale]
        for bike in bikes:
            bike_id = bike.get("id")
            if not bike_id:
                continue
            try:
                self._bike_pass[bike_id] = await self.api.get_bike_pass(bike_id)
            except Exception as err:  # noqa: BLE001
                _LOGGER.debug("Could not fetch bike pass for %s: %s", bike_id, err)
            try:
                self._service_records[bike_id] = await self.api.get_service_records(bike_id)
            except Exception as err:  # noqa: BLE001
                _LOGGER.debug("Could not fetch service records for %s: %s", bike_id, err)

        await self._fetch_capacity_testers(bikes, SYSTEM_SMART)

        self._apply_trick_check(self._all_activities)

        # Deliberately the last thing before returning: by now the ride has
        # its bike attribution, its live-data corrections and its Trick Check
        # result, so the event carries the same numbers the sensors will show
        # rather than the raw cloud values from the moment it was spotted.
        # Same single-bike fallback as _track_battery_consumption: on a
        # one-bike account there is nothing to guess, and attribution can
        # legitimately come back empty (it needs odometer data, which not
        # every bike reports). Multi-bike accounts keep None rather than
        # attribute the ride to an arbitrary bike.
        single_bike_id = bikes[0].get("id") if len(bikes) == 1 else None
        by_id = {a.get("id"): a for a in self._all_activities if a.get("id")}
        for activity_id, activity in new_activities:
            # Prefer the copy currently in the list: a ride carried over from
            # a failed poll may since have been refreshed in place, and the
            # event should report what the sensors report. The captured dict
            # is the fallback for a ride whose id is missing entirely (a
            # response shape that has been observed in the wild).
            current = by_id.get(activity_id, activity)
            self._fire_new_activity(
                current, self._activity_bike.get(activity_id) or single_bike_id
            )
        new_activities.clear()

        return {
            "bikes": bikes,
            "latest_activity": latest_activity,
            "all_activities": self._all_activities,
            "latest_activity_details": self._latest_activity_details,
            "latest_activity_details_by_bike": self._latest_activity_details_by_bike,
            "activity_consumption": self._activity_consumption,
            "activity_bike": self._activity_bike,
            "maintenance": self._maintenance,
            "service_overrides": self._service_overrides,
            "battery_capacity_wh": self._battery_capacity_wh,
            "range_estimate": range_estimate,
            "energy_window": energy_window,
            "bike_pass": self._bike_pass,
            "service_records": self._service_records,
            "unassigned_activities": self._unassigned_activities,
            "capacity_testers": self._capacity_testers,
            "battery_field_data": self._battery_field_data,
            "drive_unit_field_data": self._drive_unit_field_data,
        }

    async def _fetch_capacity_testers(
        self, bikes: list[dict[str, Any]], system: str
    ) -> None:
        """Diagnosis Field Data: capacity-tester history per battery.

        Documented for both Smart System and eBike System 2. Keyed by
        battery serial number (not bike_id — a bike can have more than one
        battery). Stores the RAW response (parsed lazily by
        diagnosis_field_data.capacity_test_summary() at sensor-read time,
        mirroring how bike_pass/service_records are handled above) so a
        future parser fix does not require a fresh poll to take effect.
        Each battery is isolated so one failure never fails the whole
        update, same as the bike_pass/service_records loop above.
        """
        current_serials = {
            battery.get("serialNumber")
            for bike in bikes
            for battery in (bike.get("batteries", []) or [])
            if isinstance(battery, dict) and battery.get("serialNumber")
        }
        for stale in [k for k in self._capacity_testers if k not in current_serials]:
            del self._capacity_testers[stale]
        for bike in bikes:
            bike_id = bike.get("id")
            for idx, battery in enumerate(bike.get("batteries", []) or []):
                if not isinstance(battery, dict):
                    continue
                serial = battery.get("serialNumber")
                if not serial:
                    continue
                try:
                    self._capacity_testers[serial] = await self.api.get_capacity_tester(
                        system, battery.get("partNumber"), serial
                    )
                except Exception as err:  # noqa: BLE001
                    # Log bike_id + battery index, never the serial itself
                    # (see _safe_fetch_error - this endpoint family is
                    # identified by part+serial, which the codebase treats
                    # as sensitive everywhere else, e.g. diagnostics.py).
                    _LOGGER.debug(
                        "Could not fetch capacity-tester data for bike %s battery #%d: %s",
                        bike_id, idx + 1, _safe_fetch_error(err),
                    )

    async def _fetch_bes2_diagnosis_field_data(
        self, bikes: list[dict[str, Any]]
    ) -> None:
        """Diagnosis Field Data: /batteries + /drive-units, eBike System 2 only.

        No Smart System variant of either endpoint exists per the Data Act
        appendix. Batteries keyed by serial (a bike can have more than one);
        drive units are one-per-bike, keyed by bike_id.
        """
        current_battery_serials = {
            battery.get("serialNumber")
            for bike in bikes
            for battery in (bike.get("batteries", []) or [])
            if isinstance(battery, dict) and battery.get("serialNumber")
        }
        for stale in [k for k in self._battery_field_data if k not in current_battery_serials]:
            del self._battery_field_data[stale]
        for bike in bikes:
            bike_id = bike.get("id")
            for idx, battery in enumerate(bike.get("batteries", []) or []):
                if not isinstance(battery, dict):
                    continue
                serial = battery.get("serialNumber")
                if not serial:
                    continue
                try:
                    self._battery_field_data[serial] = await self.api.get_battery_field_data(
                        battery.get("partNumber"), serial
                    )
                except Exception as err:  # noqa: BLE001
                    _LOGGER.debug(
                        "Could not fetch battery field data for bike %s battery #%d: %s",
                        bike_id, idx + 1, _safe_fetch_error(err),
                    )

        current_bike_ids = {b.get("id") for b in bikes if b.get("id")}
        for stale in [k for k in self._drive_unit_field_data if k not in current_bike_ids]:
            del self._drive_unit_field_data[stale]
        for bike in bikes:
            bike_id = bike.get("id")
            if not bike_id:
                continue
            drive = bike.get("driveUnit") or {}
            serial = drive.get("serialNumber")
            if not serial:
                continue
            try:
                self._drive_unit_field_data[bike_id] = await self.api.get_drive_unit_field_data(
                    drive.get("partNumber"), serial
                )
            except Exception as err:  # noqa: BLE001
                _LOGGER.debug(
                    "Could not fetch drive-unit field data for bike %s: %s",
                    bike_id, _safe_fetch_error(err),
                )

    async def async_assign_activities(self, mapping: dict[str, str]) -> None:
        """Manually assign one or more activities to a bike (issue #47 follow-up).

        Called by the options flow's activity-assignment wizard. Merged keys
        always take precedence over the automatic attribution (see
        merge_manual_overrides) and persist across restarts.
        """
        self._manual_activity_bike.update(mapping)
        # Drop any battery figure derived for these rides under the OLD
        # attribution. consumed_wh comes from the then-attributed bike's
        # lifetime-Wh delta at the single poll where the ride first showed
        # up (see _track_battery_consumption); that delta was consumed when
        # the baseline advanced and cannot be recomputed, so keeping the
        # value would just move a number derived from the wrong bike onto
        # the corrected one, and feed it into that bike's range/energy
        # stats. Rides without a consumption entry are already the normal
        # case (every historically imported ride lacks one), so consumers
        # handle the gap and simply show no battery figure.
        for activity_id in mapping:
            self._activity_consumption.pop(activity_id, None)
        # Also stop watching any of these for a consumption top-up (see
        # _track_battery_consumption): the bike it was tracked under may no
        # longer be the one it's now assigned to, and the entry it would
        # have topped up is gone anyway.
        reassigned = set(mapping)
        for bike_id, topup_aid in list(self._consumption_topup_activity.items()):
            if topup_aid in reassigned:
                self._consumption_topup_activity.pop(bike_id, None)
                self._consumption_topup_deadline.pop(bike_id, None)
                self._consumption_topup_baseline_wh.pop(bike_id, None)
                self._consumption_topup_odometer_m.pop(bike_id, None)
        await self._async_save_state()
        await self.async_request_refresh()

    # -- Service & maintenance --

    def _bike_state(self, bike_id: str) -> dict[str, Any]:
        """Return the maintenance bag for a bike, creating it if missing."""
        if bike_id not in self._maintenance:
            self._maintenance[bike_id] = {"items": [], "service_warned": {}}
        bs = self._maintenance[bike_id]
        bs.setdefault("items", [])
        bs.setdefault("service_warned", {})
        return bs

    def _bike_current_odometer(self, bike: dict[str, Any]) -> float | None:
        """Best-known current odometer in metres (combining profile + latest activity)."""
        drive = bike.get("driveUnit") or {}
        profile_odo = drive.get("odometer")
        bike_id = bike.get("id")
        latest_end_odo = None
        for activity in self._all_activities:
            if self._activity_bike.get(activity.get("id")) != bike_id:
                continue
            start = activity.get("startOdometer")
            dist = activity.get("distance")
            if isinstance(start, (int, float)) and isinstance(dist, (int, float)):
                end = start + dist
                if latest_end_odo is None or end > latest_end_odo:
                    latest_end_odo = end
        if profile_odo is None:
            return latest_end_odo
        if latest_end_odo is None:
            return float(profile_odo)
        return max(float(profile_odo), float(latest_end_odo))

    # Live-entity boost tolerances for _floored_odometer_km() (issue #60
    # follow-up). Deliberately mirrors the spirit of the per-activity
    # ble_live cross-check (issues #31/#54): a live sample must be both
    # FRESH (else it may be a bridge that hasn't seen the bike in a long
    # time, still reporting its last real state as "available") and
    # PLAUSIBLE (else a unit mixup or decode glitch could permanently
    # poison a value that, unlike the per-activity case, never expires).
    LIVE_ODOMETER_BOOST_TOLERANCE = timedelta(hours=2)
    # Additive, not multiplicative: a metres-instead-of-km misconfigured
    # entity (reporting 1000x the true value) would still slip under this
    # bound for a bike whose true lifetime odometer is under ~500 m -
    # accepted as a narrow, self-resolving edge case (any real bike passes
    # 500 m within its first ride) rather than adding a multiplicative
    # bound for it, the same tradeoff already made for corrected_track_distance()'s
    # min_absolute_m in range_estimate.py.
    LIVE_ODOMETER_BOOST_MAX_EXCESS_KM = 500.0

    # Debounce tuning for _schedule_odometer_floor_save(): a short delay so a
    # burst of live-entity updates during a ride coalesces into one write,
    # capped by a max wait so an uninterrupted long ride cannot keep
    # postponing the save indefinitely (see that method's docstring).
    ODOMETER_FLOOR_SAVE_DEBOUNCE_S = 30
    ODOMETER_FLOOR_SAVE_MAX_WAIT_S = 300

    def _unambiguous_live_odometer_entity(self, bike_id: str) -> str | None:
        """live_odometer_entity(bike_id), or None if it could be another bike's.

        _live_sensor_entity() falls back to a single, account-wide entity
        when no per-bike mapping has been saved yet (issue #44) - harmless
        for a single-bike account, and bounded/cross-checked where the
        existing per-activity BLE enrichment already uses it. This floor
        is permanent, though, so only trust the fallback here when it is
        genuinely unambiguous: either bike_id has its own explicit
        mapping, or there is only one bike in the account at all.

        Uses the highest bike count ever seen across polls
        (self._max_bikes_seen), not just this poll's count: a single
        transient/glitched get_bikes() response that happens to omit a
        bike for one poll must not make a genuinely multi-bike account
        look single-bike for that one poll and re-open the cross-bike
        contamination this guard exists to prevent.
        """
        options = self.config_entry.options if self.config_entry else {}
        per_bike = options.get(CONF_LIVE_SENSORS) or {}
        if bike_id in per_bike:
            return self.live_odometer_entity(bike_id)
        bikes = self.data.get("bikes", []) if self.data else []
        self._max_bikes_seen = max(self._max_bikes_seen, len(bikes))
        if self._max_bikes_seen > 1:
            return None
        return self.live_odometer_entity(bike_id)

    def _floored_odometer_km(self, bike_id: str, value_km: float) -> float:
        """Clamp a bike's displayed odometer (km) so it never visibly regresses.

        A physical odometer can only increase, but the cloud's own reported
        value has been observed to briefly dip below what it reported on an
        earlier poll before catching back up, showing as a visible drop in
        the history graph (issue #60). Display-only by design: this never
        touches the bike dict itself, so multi-bike ride attribution
        (odometer-matching) and maintenance/service-due calculations, both
        of which need the genuine cloud value, are unaffected - only what
        this one sensor shows is floored.

        Also naturally backfills a missing/zero reading (e.g. a BES2 poll
        where the /statistics fetch failed and no odometer was reported at
        all that round) with the last known-good value instead of a
        momentary drop to 0, since max(0, floor) is just the floor.

        When this bike has an unambiguous linked live odometer entity
        configured (issue #60 follow-up), its current state is folded into
        the same max() so the display jumps to the live value the moment
        the bike reconnects at home, instead of waiting for the next Bosch
        cloud sync (which can take hours) - the live entity already
        publishes in km, same unit as the cloud value. Only accepted when
        BOTH fresh (changed within LIVE_ODOMETER_BOOST_TOLERANCE - a bridge
        that hasn't seen the bike in a long time keeps reporting its last
        real state as "available" indefinitely, see issues #31/#54 for why
        that distinction matters for this exact class of entity) AND
        plausible (no more than LIVE_ODOMETER_BOOST_MAX_EXCESS_KM above the
        current cloud/floor value - guards against a unit mixup, e.g. a
        misconfigured entity exposing raw metres instead of km, or a
        decode glitch, either of which would otherwise poison this floor
        permanently, unlike the bounded, per-activity use of the same
        entity elsewhere in this file).

        Freshness is checked against last_changed, not last_updated: HA
        bumps last_updated on every write, including a reconnect (HA
        restart, ESPHome reboot, WiFi blip) that merely re-reports the
        SAME cached value, which would otherwise look deceptively "fresh".
        last_changed only moves when the reported VALUE itself actually
        changes, so a stale value replayed unchanged across a reconnect
        keeps its true (old) last_changed. This does not cover the case
        where Home Assistant's own in-memory state is wiped by a full HA
        restart (last_changed also resets then, since there is nothing
        to compare against) - the plausibility bound is the remaining
        safety net for that narrower case.

        Known, accepted limitation: a genuine hardware replacement (new
        drive unit with a lower true odometer) would also stay clamped to
        the old bike's mileage until a new value grows past it again -
        rare enough not to warrant reset-detection logic.

        Floor increases are persisted to disk in a debounced way (see
        _schedule_odometer_floor_save()): this method itself only runs when
        an entity is actually read/written, which is NOT the same as the
        coordinator's own state_changed-gated save. Without this, a floor
        raised purely by the live-entity boost (no new activity, no
        consumption change - nothing that flips state_changed) stayed
        correct in memory for as long as the process kept running, but
        reverted to whatever was last saved on any later HA/integration
        restart, since nothing had ever written the higher value to disk in
        between (issue #60 - reported as a "sawtooth" by crazy-joe28: the
        live-boosted value held fine poll after poll within one running
        session, but a restart in between silently dropped it back to the
        stale, disk-persisted floor).
        """
        candidates = [float(value_km)]
        live_entity = self._unambiguous_live_odometer_entity(bike_id)
        if live_entity:
            state = self.hass.states.get(live_entity)
            if state is not None and state.state not in (None, "unknown", "unavailable"):
                fresh = (
                    dt_util.utcnow() - state.last_changed
                    <= self.LIVE_ODOMETER_BOOST_TOLERANCE
                )
                if fresh:
                    try:
                        live_km = float(state.state)
                        reference = max(value_km, self._odometer_floor_km.get(bike_id, 0.0))
                        if live_km <= reference + self.LIVE_ODOMETER_BOOST_MAX_EXCESS_KM:
                            candidates.append(live_km)
                    except (TypeError, ValueError):
                        pass
        floor = self._odometer_floor_km.get(bike_id, 0.0)
        clamped = max(max(candidates), floor)
        self._odometer_floor_km[bike_id] = clamped
        if clamped > floor:
            self._schedule_odometer_floor_save()
        return clamped

    def _schedule_odometer_floor_save(self) -> None:
        """Debounced disk persistence for odometer-floor increases (issue #60).

        _floored_odometer_km() can run very frequently while a bike is
        actively being ridden (every live-entity update, roughly once a
        second), so saving to disk on every single increase would be a lot
        of unnecessary writes over the course of a ride. This coalesces
        rapid increases into a single save ODOMETER_FLOOR_SAVE_DEBOUNCE_S
        after the last one - comfortably ahead of any realistic HA/
        integration restart happening right as or shortly after a ride ends.

        Capped by ODOMETER_FLOOR_SAVE_MAX_WAIT_S: an uninterrupted long ride
        keeps re-arming this debounce on every update, which would otherwise
        postpone the save for the entire ride and reopen a narrower version
        of the same issue if a restart happens mid-ride rather than after.
        Once a pending streak has run longer than the max wait, the next
        call forces an immediate save instead of pushing it back further.
        """
        now = time.monotonic()
        if (
            self._odometer_floor_save_pending_since is not None
            and now - self._odometer_floor_save_pending_since
            >= self.ODOMETER_FLOOR_SAVE_MAX_WAIT_S
        ):
            self._cancel_odometer_floor_save()
            self.hass.async_create_task(self._async_save_state())
            return
        if self._odometer_floor_save_pending_since is None:
            self._odometer_floor_save_pending_since = now
        if self._odometer_floor_save_unsub is not None:
            self._odometer_floor_save_unsub()
        self._odometer_floor_save_unsub = async_call_later(
            self.hass, self.ODOMETER_FLOOR_SAVE_DEBOUNCE_S, self._fire_odometer_floor_save
        )

    @callback
    def _fire_odometer_floor_save(self, _now: Any) -> None:
        self._odometer_floor_save_unsub = None
        self._odometer_floor_save_pending_since = None
        self.hass.async_create_task(self._async_save_state())

    @callback
    def _cancel_odometer_floor_save(self) -> None:
        """Cancel any pending debounced save (config-entry unload/reload).

        Without this, a reload while a save is still pending (any options
        change, which reloads the entry, is enough to trigger this) leaves
        the OLD coordinator instance's timer alive; when it later fires it
        would call _async_save_state() on stale in-memory data and silently
        overwrite whatever the NEW coordinator instance has since persisted
        to the same on-disk store key - not just the odometer floor, since
        that save writes the entire persisted-state dict.
        """
        if self._odometer_floor_save_unsub is not None:
            self._odometer_floor_save_unsub()
            self._odometer_floor_save_unsub = None
        self._odometer_floor_save_pending_since = None

    def _bike_latest_activity(
        self, bike_id: str, fallback_all: bool = False
    ) -> dict[str, Any] | None:
        """This bike's own newest activity (self._all_activities is sorted
        newest-first, so the first match is it). Mirrors compute_range_estimate's
        fallback_all semantics: an unmapped activity counts as this bike's own
        only for single-bike accounts where attribution is empty.
        """
        for activity in self._all_activities:
            aid = activity.get("id")
            if not aid:
                continue
            mapped = self._activity_bike.get(aid)
            if mapped != bike_id and not (mapped is None and fallback_all):
                continue
            return activity
        return None

    def _check_service_and_maintenance(self, bikes: list[dict[str, Any]]) -> bool:
        """Fire events for service-due / overdue and per-bike maintenance items.

        Returns True when persistent state changed.
        """
        changed = False
        now = dt_util.utcnow()

        for bike in bikes:
            bike_id = bike.get("id")
            if not bike_id:
                continue
            bs = self._bike_state(bike_id)
            current_odo = self._bike_current_odometer(bike)

            # Effective service-due values: user override first, Bosch as fallback
            ov = self._bike_override(bike_id)
            bosch_service = bike.get("serviceDue") or {}
            service_warned = bs["service_warned"]

            # Trim Bosch's value to YYYY-MM-DD like the old seeder did, so the
            # event payload's "due_date" keeps its 10-char contract for user
            # templates now that the raw Bosch string can reach it (issue #66).
            bosch_date = bosch_service.get("date")
            if bosch_date is not None:
                bosch_date = str(bosch_date)[:10] or None
            service_date = ov["date"] or bosch_date
            if not service_date:
                # No effective due date at all (override cleared and Bosch has
                # none). The warn flags are only ever reset inside the branch
                # below, so without this they would stay latched and a later
                # due date would silently fire no event (issue #66).
                if service_warned.get("date_due_soon") or service_warned.get("date_overdue"):
                    service_warned["date_due_soon"] = False
                    service_warned["date_overdue"] = False
                    changed = True
            if service_date:
                try:
                    due = dt_util.parse_datetime(service_date) or dt_util.parse_datetime(service_date + "T00:00:00")
                except (TypeError, ValueError):
                    due = None
                if due:
                    if due.tzinfo is None:
                        due = due.replace(tzinfo=timezone.utc)
                    delta_days = (due - now).total_seconds() / 86400
                    if delta_days < 0 and not service_warned.get("date_overdue"):
                        self.hass.bus.async_fire(EVENT_SERVICE_OVERDUE, {
                            "bike_id": bike_id,
                            "kind": "date",
                            "due_date": service_date,
                            "days_overdue": int(-delta_days),
                        })
                        service_warned["date_overdue"] = True
                        changed = True
                    elif 0 <= delta_days <= SERVICE_WARN_DAYS and not service_warned.get("date_due_soon"):
                        self.hass.bus.async_fire(EVENT_SERVICE_DUE_SOON, {
                            "bike_id": bike_id,
                            "kind": "date",
                            "due_date": service_date,
                            "days_remaining": int(delta_days),
                        })
                        service_warned["date_due_soon"] = True
                        changed = True
                    elif delta_days > SERVICE_WARN_DAYS:
                        # Reset flags so next time a new service window opens, events re-fire
                        if service_warned.get("date_due_soon") or service_warned.get("date_overdue"):
                            service_warned["date_due_soon"] = False
                            service_warned["date_overdue"] = False
                            changed = True

            # Override odometer in km → metres for the comparison; Bosch fallback in metres
            ov_km = ov["odometer_km"]
            if ov_km is not None:
                service_odo = float(ov_km) * 1000.0
            else:
                service_odo = bosch_service.get("odometer")
            if not isinstance(service_odo, (int, float)):
                # Same latch as the date branch above: with no effective
                # service odometer the reset below is unreachable (issue #66).
                if service_warned.get("km_due_soon") or service_warned.get("km_overdue"):
                    service_warned["km_due_soon"] = False
                    service_warned["km_overdue"] = False
                    changed = True
            if isinstance(service_odo, (int, float)) and current_odo is not None:
                remaining_m = float(service_odo) - current_odo
                remaining_km = remaining_m / 1000.0
                if remaining_m < 0 and not service_warned.get("km_overdue"):
                    self.hass.bus.async_fire(EVENT_SERVICE_OVERDUE, {
                        "bike_id": bike_id,
                        "kind": "odometer",
                        "service_odometer_km": float(service_odo) / 1000,
                        "current_odometer_km": current_odo / 1000,
                        "km_overdue": -remaining_km,
                    })
                    service_warned["km_overdue"] = True
                    changed = True
                elif 0 <= remaining_km <= SERVICE_WARN_KM and not service_warned.get("km_due_soon"):
                    self.hass.bus.async_fire(EVENT_SERVICE_DUE_SOON, {
                        "bike_id": bike_id,
                        "kind": "odometer",
                        "service_odometer_km": float(service_odo) / 1000,
                        "current_odometer_km": current_odo / 1000,
                        "km_remaining": remaining_km,
                    })
                    service_warned["km_due_soon"] = True
                    changed = True
                elif remaining_km > SERVICE_WARN_KM:
                    if service_warned.get("km_due_soon") or service_warned.get("km_overdue"):
                        service_warned["km_due_soon"] = False
                        service_warned["km_overdue"] = False
                        changed = True

            # Custom maintenance items
            for item in bs["items"]:
                fire_due, fire_overdue = self._evaluate_maintenance_item(item, current_odo, now)
                if fire_overdue:
                    item["warned_overdue"] = True
                    item["warned_due_soon"] = True
                    self.hass.bus.async_fire(EVENT_MAINTENANCE_OVERDUE, {
                        "bike_id": bike_id,
                        "item_id": item["id"],
                        "name": item.get("name", ""),
                        "remaining_km": item.get("_remaining_km"),
                        "remaining_days": item.get("_remaining_days"),
                    })
                    changed = True
                elif fire_due:
                    item["warned_due_soon"] = True
                    self.hass.bus.async_fire(EVENT_MAINTENANCE_DUE_SOON, {
                        "bike_id": bike_id,
                        "item_id": item["id"],
                        "name": item.get("name", ""),
                        "remaining_km": item.get("_remaining_km"),
                        "remaining_days": item.get("_remaining_days"),
                    })
                    changed = True

        return changed

    def _evaluate_maintenance_item(
        self,
        item: dict[str, Any],
        current_odo: float | None,
        now: datetime,
    ) -> tuple[bool, bool]:
        """Compute remaining km/days; decide whether due-soon / overdue events should fire.

        Mutates ``item`` to attach ``_remaining_km`` and ``_remaining_days`` attributes.
        Returns (fire_due_soon, fire_overdue) — only True if not already warned.
        """
        interval_km = item.get("interval_km")
        interval_days = item.get("interval_days")
        last_done_odo = item.get("last_done_odometer")
        last_done_at = item.get("last_done_at")

        remaining_km: float | None = None
        if isinstance(interval_km, (int, float)) and isinstance(last_done_odo, (int, float)) and current_odo is not None:
            remaining_km = (float(last_done_odo) + float(interval_km) * 1000) - current_odo

        remaining_days: float | None = None
        if isinstance(interval_days, (int, float)) and isinstance(last_done_at, str):
            try:
                done = dt_util.parse_datetime(last_done_at)
            except (TypeError, ValueError):
                done = None
            if done:
                if done.tzinfo is None:
                    done = done.replace(tzinfo=timezone.utc)
                due_date = done + timedelta(days=float(interval_days))
                remaining_days = (due_date - now).total_seconds() / 86400

        item["_remaining_km"] = remaining_km / 1000 if remaining_km is not None else None
        item["_remaining_days"] = remaining_days

        # Decide event firing — only one path triggers per evaluation cycle
        is_overdue = (
            (remaining_km is not None and remaining_km < 0)
            or (remaining_days is not None and remaining_days < 0)
        )
        is_due_soon = (
            (remaining_km is not None and 0 <= remaining_km / 1000 <= SERVICE_WARN_KM)
            or (remaining_days is not None and 0 <= remaining_days <= SERVICE_WARN_DAYS)
        )

        # Reset flags when both metrics are out of warning range
        if not is_overdue and not is_due_soon:
            item["warned_due_soon"] = False
            item["warned_overdue"] = False

        fire_overdue = is_overdue and not item.get("warned_overdue")
        fire_due_soon = is_due_soon and not is_overdue and not item.get("warned_due_soon")
        return fire_due_soon, fire_overdue

    # -- Maintenance public API (used by service handlers) --

    def add_maintenance_item(
        self,
        bike_id: str,
        name: str,
        interval_km: float | None,
        interval_days: float | None,
        current_odometer_m: float | None = None,
    ) -> str:
        """Create a new maintenance item and return its ID."""
        bs = self._bike_state(bike_id)
        item_id = uuid.uuid4().hex[:12]
        bs["items"].append({
            "id": item_id,
            "name": name,
            "interval_km": float(interval_km) if interval_km is not None else None,
            "interval_days": float(interval_days) if interval_days is not None else None,
            "last_done_at": dt_util.utcnow().isoformat(),
            "last_done_odometer": float(current_odometer_m) if current_odometer_m is not None else None,
            "warned_due_soon": False,
            "warned_overdue": False,
        })
        self.hass.async_create_task(self._async_save_state())
        return item_id

    def complete_maintenance_item(
        self,
        bike_id: str,
        item_id: str,
        current_odometer_m: float | None = None,
    ) -> bool:
        bs = self._bike_state(bike_id)
        for item in bs["items"]:
            if item["id"] == item_id:
                item["last_done_at"] = dt_util.utcnow().isoformat()
                if current_odometer_m is not None:
                    item["last_done_odometer"] = float(current_odometer_m)
                item["warned_due_soon"] = False
                item["warned_overdue"] = False
                self.hass.async_create_task(self._async_save_state())
                return True
        return False

    def update_maintenance_item(
        self,
        bike_id: str,
        item_id: str,
        name: str | None = None,
        interval_km: float | None = None,
        interval_days: float | None = None,
        last_done_at: str | None = None,
        last_done_odometer: float | None = None,
        clear_interval_km: bool = False,
        clear_interval_days: bool = False,
    ) -> bool:
        """Update fields of an existing item. Returns True if found+updated.

        ``clear_interval_km`` / ``clear_interval_days`` flags explicitly null
        out the respective field, used by the editor when the user switches
        an item from km-trigger to date-trigger (or vice versa). Passing
        ``None`` for a field means "leave unchanged"; passing a value
        replaces it; passing the clear flag sets it to None.

        ``last_done_at`` ISO-8601 string, ``last_done_odometer`` meters - both
        optional, used by the editor when the user wants to record "I did
        this maintenance last week at km X" instead of "I just did this".
        """
        bs = self._bike_state(bike_id)
        for item in bs["items"]:
            if item["id"] != item_id:
                continue
            if name is not None:
                item["name"] = name
            if interval_km is not None:
                item["interval_km"] = float(interval_km)
            elif clear_interval_km:
                item["interval_km"] = None
            if interval_days is not None:
                item["interval_days"] = float(interval_days)
            elif clear_interval_days:
                item["interval_days"] = None
            if last_done_at is not None:
                item["last_done_at"] = last_done_at
            if last_done_odometer is not None:
                item["last_done_odometer"] = float(last_done_odometer)
                # Reset the warned-flags so an item that was overdue does
                # not stay flagged after the user records a fresh service.
                item["warned_due_soon"] = False
                item["warned_overdue"] = False
            self.hass.async_create_task(self._async_save_state())
            return True
        return False

    def remove_maintenance_item(self, bike_id: str, item_id: str) -> bool:
        bs = self._bike_state(bike_id)
        before = len(bs["items"])
        bs["items"] = [i for i in bs["items"] if i["id"] != item_id]
        if len(bs["items"]) != before:
            self.hass.async_create_task(self._async_save_state())
            return True
        return False
