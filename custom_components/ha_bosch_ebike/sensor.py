"""Sensor platform for Bosch eBike."""

from __future__ import annotations

import logging
import math
from collections.abc import Callable
from dataclasses import dataclass
from datetime import datetime, timedelta, timezone
from typing import Any

from homeassistant.components.sensor import (
    RestoreSensor,
    SensorDeviceClass,
    SensorEntity,
    SensorEntityDescription,
    SensorStateClass,
)
from homeassistant.config_entries import ConfigEntry
from homeassistant.const import (
    PERCENTAGE,
    EntityCategory,
    UnitOfEnergy,
    UnitOfLength,
    UnitOfPower,
    UnitOfSpeed,
    UnitOfTime,
)
from homeassistant.core import Event, HomeAssistant, callback
from homeassistant.helpers.device_registry import DeviceInfo
from homeassistant.helpers.entity_platform import AddEntitiesCallback
from homeassistant.helpers.event import async_track_state_change_event
from homeassistant.helpers.restore_state import RestoreEntity
from homeassistant.helpers.update_coordinator import CoordinatorEntity
from homeassistant.util import dt as dt_util

from .charge_monitor import ChargeSessionMonitor
from .charge_rate_estimate import (
    PHASE_BOUNDARY_PCT,
    compute_two_phase_rates,
    estimate_time_to_target,
)
from .charge_session import SUMMARY_KEYS as CHARGE_SUMMARY_KEYS, iso_or_none
from . import cobi
from .const import DOMAIN
from .coordinator import BoschEBikeCoordinator
from .shared_bike import scope_for_entry
from .profile_extra import (
    assist_mode_stats,
    battery_soh,
    component_inventory,
    last_service,
    max_altitude,
    next_service_date,
    reachable_range_band,
    reachable_ranges,
)
from .diagnosis_field_data import (
    battery_field_data,
    capacity_test_summary,
    drive_unit_field_data,
)
from .range_estimate import range_estimate_attributes
from .unassigned_activities import ATTRIBUTE_DISPLAY_LIMIT

_LOGGER = logging.getLogger(__name__)

RANGE_DISCLAIMER = (
    "Estimate based on your past consumption over the last ~500 km. "
    "Actual range depends on assist mode, terrain, wind, temperature "
    "and battery age."
)


def _safe_get(data: dict, *keys: str, default: Any = None) -> Any:
    """Safely traverse nested dicts."""
    for key in keys:
        if not isinstance(data, dict):
            return default
        data = data.get(key)
        if data is None:
            return default
    return data


def _parse_timestamp(value: str | None) -> datetime | None:
    """Parse Bosch API timestamp strings into datetime objects for HA."""
    if not value or not isinstance(value, str):
        return None
    try:
        return datetime.fromisoformat(value.replace("Z", "+00:00"))
    except ValueError:
        return None


def _format_timestamp(value: str | None, include_time: bool = True) -> str | None:
    """Format Bosch API timestamps for fixed display in Home Assistant."""
    dt = _parse_timestamp(value)
    if dt is None:
        return None
    dt = dt.astimezone()
    return dt.strftime("%d.%m.%Y %H:%M:%S" if include_time else "%d.%m.%Y")


@dataclass(frozen=True, kw_only=True)
class BoschBikeSensorDescription(SensorEntityDescription):
    """Describe a Bosch eBike sensor."""

    value_fn: Callable[[dict], Any]
    is_activity: bool = False
    is_aggregate: bool = False
    # False = skipped for BES2, either because it is Smart-System-only (data
    # BES2 never provides) or because a BES2-specific description of the same
    # key supersedes it - see total_elevation_gain below.
    bes2: bool = True
    # Optional extra state attributes, taking the same argument value_fn
    # does. Used by the Trick Check sensors to hang the "max" figures off
    # the count rather than spending a separate entity on each of them.
    attrs_fn: Callable[[dict], dict[str, Any]] | None = None


def _calc_difficulty(activity: dict) -> float | None:
    """Calculate elevation gain per km (difficulty factor)."""
    gain = _safe_get(activity, "elevation", "gain")
    distance = activity.get("distance")
    if not gain or not distance or distance <= 0:
        return None
    distance_km = distance / 1000
    if distance_km <= 0:
        return None
    return round(gain / distance_km, 1)


def _calc_days_since(activity: dict) -> int | None:
    """Calculate days since the last ride."""
    start = _safe_get(activity, "startTime")
    if not start:
        return None
    dt = _parse_timestamp(start)
    if not dt:
        return None
    now = datetime.now(timezone.utc)
    delta = now - dt
    return max(0, delta.days)


def _format_assist_modes(data: dict) -> str | None:
    """Format active assist modes as readable string."""
    modes = _safe_get(data, "driveUnit", "activeAssistModes")
    if not modes:
        return None
    names = [m.get("name", "?") for m in modes if m.get("name") != "0"]
    return ", ".join(names) if names else None


BIKE_SENSORS: tuple[BoschBikeSensorDescription, ...] = (
    BoschBikeSensorDescription(
        key="odometer",
        translation_key="odometer",
        name="Odometer",
        native_unit_of_measurement=UnitOfLength.KILOMETERS,
        device_class=SensorDeviceClass.DISTANCE,
        state_class=SensorStateClass.TOTAL_INCREASING,
        icon="mdi:counter",
        value_fn=lambda d: round(_safe_get(d, "driveUnit", "odometer", default=0) / 1000, 1),
    ),
    BoschBikeSensorDescription(
        key="motor_total_hours",
        translation_key="motor_total_hours",
        name="Motor Total Hours",
        native_unit_of_measurement=UnitOfTime.HOURS,
        device_class=SensorDeviceClass.DURATION,
        state_class=SensorStateClass.TOTAL_INCREASING,
        icon="mdi:engine",
        value_fn=lambda d: _safe_get(d, "driveUnit", "powerOnTime", "total"),
        bes2=False,
    ),
    BoschBikeSensorDescription(
        key="motor_assist_hours",
        translation_key="motor_assist_hours",
        name="Motor Assist Hours",
        native_unit_of_measurement=UnitOfTime.HOURS,
        device_class=SensorDeviceClass.DURATION,
        state_class=SensorStateClass.TOTAL_INCREASING,
        icon="mdi:engine",
        value_fn=lambda d: _safe_get(d, "driveUnit", "powerOnTime", "withMotorSupport"),
        bes2=False,
    ),
    BoschBikeSensorDescription(
        key="max_assist_speed",
        translation_key="max_assist_speed",
        name="Max Assist Speed",
        native_unit_of_measurement=UnitOfSpeed.KILOMETERS_PER_HOUR,
        icon="mdi:speedometer",
        value_fn=lambda d: _safe_get(d, "driveUnit", "maximumAssistanceSpeed"),
        bes2=False,
    ),
    BoschBikeSensorDescription(
        key="active_assist_modes",
        translation_key="active_assist_modes",
        name="Active Assist Modes",
        icon="mdi:bike-fast",
        value_fn=_format_assist_modes,
        bes2=False,
    ),
    BoschBikeSensorDescription(
        key="walk_assist_speed",
        translation_key="walk_assist_speed",
        name="Walk Assist Speed",
        native_unit_of_measurement=UnitOfSpeed.KILOMETERS_PER_HOUR,
        icon="mdi:walk",
        value_fn=lambda d: _safe_get(d, "driveUnit", "walkAssistConfiguration", "maximumSpeed"),
        bes2=False,
    ),
    BoschBikeSensorDescription(
        key="next_service_odometer",
        translation_key="next_service_odometer",
        name="Next Service Odometer",
        native_unit_of_measurement=UnitOfLength.KILOMETERS,
        device_class=SensorDeviceClass.DISTANCE,
        icon="mdi:wrench-clock",
        value_fn=lambda d: round(_safe_get(d, "serviceDue", "odometer", default=0) / 1000, 1),
        bes2=False,
    ),
    BoschBikeSensorDescription(
        key="next_service_date",
        translation_key="next_service_date",
        name="Next Service Date",
        device_class=SensorDeviceClass.TIMESTAMP,
        icon="mdi:wrench-clock",
        value_fn=lambda d: next_service_date(d),
        bes2=False,
    ),
)

ACTIVITY_SENSORS: tuple[BoschBikeSensorDescription, ...] = (
    BoschBikeSensorDescription(
        key="last_ride_distance",
        translation_key="last_ride_distance",
        name="Last Ride Distance",
        native_unit_of_measurement=UnitOfLength.KILOMETERS,
        device_class=SensorDeviceClass.DISTANCE,
        icon="mdi:map-marker-distance",
        value_fn=lambda d: round(_safe_get(d, "distance", default=0) / 1000, 2),
        is_activity=True,
    ),
    BoschBikeSensorDescription(
        key="last_ride_duration",
        translation_key="last_ride_duration",
        name="Last Ride Duration",
        native_unit_of_measurement=UnitOfTime.MINUTES,
        device_class=SensorDeviceClass.DURATION,
        icon="mdi:timer-outline",
        value_fn=lambda d: round(_safe_get(d, "durationWithoutStops", default=0) / 60, 1),
        is_activity=True,
    ),
    BoschBikeSensorDescription(
        key="last_ride_avg_speed",
        translation_key="last_ride_avg_speed",
        name="Last Ride Avg Speed",
        native_unit_of_measurement=UnitOfSpeed.KILOMETERS_PER_HOUR,
        icon="mdi:speedometer",
        value_fn=lambda d: _safe_get(d, "speed", "average"),
        is_activity=True,
    ),
    BoschBikeSensorDescription(
        key="last_ride_max_speed",
        translation_key="last_ride_max_speed",
        name="Last Ride Max Speed",
        native_unit_of_measurement=UnitOfSpeed.KILOMETERS_PER_HOUR,
        icon="mdi:speedometer",
        value_fn=lambda d: _safe_get(d, "speed", "maximum"),
        is_activity=True,
    ),
    BoschBikeSensorDescription(
        key="last_ride_calories",
        translation_key="last_ride_calories",
        name="Last Ride Calories",
        native_unit_of_measurement="kcal",
        icon="mdi:fire",
        value_fn=lambda d: _safe_get(d, "caloriesBurned"),
        is_activity=True,
    ),
    BoschBikeSensorDescription(
        key="last_ride_elevation_gain",
        translation_key="last_ride_elevation_gain",
        name="Last Ride Elevation Gain",
        native_unit_of_measurement=UnitOfLength.METERS,
        icon="mdi:elevation-rise",
        value_fn=lambda d: _safe_get(d, "elevation", "gain"),
        is_activity=True,
    ),
    BoschBikeSensorDescription(
        key="last_ride_date",
        translation_key="last_ride_date",
        name="Last Ride Date",
        icon="mdi:calendar",
        value_fn=lambda d: _format_timestamp(_safe_get(d, "startTime"), include_time=False),
        is_activity=True,
    ),
    BoschBikeSensorDescription(
        key="last_ride_title",
        translation_key="last_ride_title",
        name="Last Ride Title",
        icon="mdi:tag-text",
        value_fn=lambda d: _safe_get(d, "title"),
        is_activity=True,
    ),
    BoschBikeSensorDescription(
        key="last_ride_avg_cadence",
        translation_key="last_ride_avg_cadence",
        name="Last Ride Avg Cadence",
        native_unit_of_measurement="rpm",
        icon="mdi:rotate-right",
        value_fn=lambda d: _safe_get(d, "cadence", "average"),
        is_activity=True,
    ),
    BoschBikeSensorDescription(
        key="last_ride_max_cadence",
        translation_key="last_ride_max_cadence",
        name="Last Ride Max Cadence",
        native_unit_of_measurement="rpm",
        icon="mdi:rotate-right",
        value_fn=lambda d: _safe_get(d, "cadence", "maximum"),
        is_activity=True,
    ),
    BoschBikeSensorDescription(
        key="last_ride_avg_power",
        translation_key="last_ride_avg_power",
        name="Last Ride Avg Rider Power",
        native_unit_of_measurement=UnitOfPower.WATT,
        device_class=SensorDeviceClass.POWER,
        icon="mdi:lightning-bolt",
        value_fn=lambda d: _safe_get(d, "riderPower", "average"),
        is_activity=True,
    ),
    BoschBikeSensorDescription(
        key="last_ride_max_power",
        translation_key="last_ride_max_power",
        name="Last Ride Max Rider Power",
        native_unit_of_measurement=UnitOfPower.WATT,
        device_class=SensorDeviceClass.POWER,
        icon="mdi:lightning-bolt",
        value_fn=lambda d: _safe_get(d, "riderPower", "maximum"),
        is_activity=True,
    ),
    BoschBikeSensorDescription(
        key="last_ride_elevation_loss",
        translation_key="last_ride_elevation_loss",
        name="Last Ride Elevation Loss",
        native_unit_of_measurement=UnitOfLength.METERS,
        icon="mdi:elevation-decline",
        value_fn=lambda d: _safe_get(d, "elevation", "loss"),
        is_activity=True,
    ),
    BoschBikeSensorDescription(
        key="last_ride_start_time",
        translation_key="last_ride_start_time",
        name="Last Ride Start Time",
        icon="mdi:calendar-clock",
        value_fn=lambda d: _format_timestamp(_safe_get(d, "startTime")),
        is_activity=True,
    ),
    BoschBikeSensorDescription(
        key="last_ride_end_time",
        translation_key="last_ride_end_time",
        name="Last Ride End Time",
        icon="mdi:calendar-clock",
        value_fn=lambda d: _format_timestamp(_safe_get(d, "endTime")),
        is_activity=True,
    ),
    BoschBikeSensorDescription(
        key="last_ride_difficulty",
        translation_key="last_ride_difficulty",
        name="Last Ride Difficulty",
        native_unit_of_measurement="m/km",
        icon="mdi:terrain",
        value_fn=lambda d: _calc_difficulty(d),
        is_activity=True,
    ),
    BoschBikeSensorDescription(
        key="days_since_last_ride",
        translation_key="days_since_last_ride",
        name="Days Since Last Ride",
        native_unit_of_measurement=UnitOfTime.DAYS,
        icon="mdi:calendar-alert",
        value_fn=lambda d: _calc_days_since(d),
        is_activity=True,
    ),
    BoschBikeSensorDescription(
        key="last_ride_start_odometer",
        translation_key="last_ride_start_odometer",
        name="Last Ride Start Odometer",
        native_unit_of_measurement=UnitOfLength.KILOMETERS,
        device_class=SensorDeviceClass.DISTANCE,
        icon="mdi:counter",
        value_fn=lambda d: _last_ride_start_odometer(d),
        is_activity=True,
    ),
)


def _last_ride_start_odometer(activity: dict) -> float | None:
    """Start odometer of the latest ride in km, or None if absent."""
    raw = _safe_get(activity, "startOdometer")
    if not isinstance(raw, (int, float)) or isinstance(raw, bool):
        return None
    return round(raw / 1000, 1)

# Battery consumption sensors (Wh delta tracking)
BATTERY_CONSUMPTION_SENSORS: tuple[BoschBikeSensorDescription, ...] = (
    BoschBikeSensorDescription(
        key="last_ride_battery_wh",
        translation_key="last_ride_battery_wh",
        name="Last Ride Battery Consumption",
        native_unit_of_measurement=UnitOfEnergy.WATT_HOUR,
        device_class=SensorDeviceClass.ENERGY,
        icon="mdi:battery-minus",
        value_fn=lambda d: None,
        is_activity=True,
    ),
    BoschBikeSensorDescription(
        key="last_ride_battery_percent",
        translation_key="last_ride_battery_percent",
        name="Last Ride Battery Percent",
        native_unit_of_measurement="%",
        icon="mdi:battery-50",
        value_fn=lambda d: None,
        is_activity=True,
    ),
)


def _sum_activities(activities: list[dict], key: str, *subkeys: str, divisor: float = 1.0) -> float | None:
    """Sum a value across all activities."""
    if not activities:
        return None
    total = 0.0
    for a in activities:
        val = _safe_get(a, key, *subkeys) if subkeys else a.get(key)
        if val is not None:
            total += val
    return round(total / divisor, 2) if divisor != 1.0 else round(total, 2)


def _avg_activities(activities: list[dict], key: str, *subkeys: str) -> float | None:
    """Average a value across all activities."""
    if not activities:
        return None
    values = []
    for a in activities:
        val = _safe_get(a, key, *subkeys) if subkeys else a.get(key)
        if val is not None:
            values.append(val)
    return round(sum(values) / len(values), 2) if values else None


AGGREGATE_SENSORS: tuple[BoschBikeSensorDescription, ...] = (
    BoschBikeSensorDescription(
        key="total_rides",
        translation_key="total_rides",
        name="Total Rides",
        icon="mdi:counter",
        state_class=SensorStateClass.TOTAL_INCREASING,
        value_fn=lambda activities: len(activities) if activities else 0,
        is_aggregate=True,
    ),
    BoschBikeSensorDescription(
        key="total_distance_activities",
        translation_key="total_distance_activities",
        name="Total Distance (Activities)",
        native_unit_of_measurement=UnitOfLength.KILOMETERS,
        device_class=SensorDeviceClass.DISTANCE,
        state_class=SensorStateClass.TOTAL_INCREASING,
        icon="mdi:map-marker-distance",
        value_fn=lambda activities: _sum_activities(activities, "distance", divisor=1000),
        is_aggregate=True,
    ),
    BoschBikeSensorDescription(
        key="total_duration",
        translation_key="total_duration",
        name="Total Ride Duration",
        native_unit_of_measurement=UnitOfTime.HOURS,
        device_class=SensorDeviceClass.DURATION,
        state_class=SensorStateClass.TOTAL_INCREASING,
        icon="mdi:timer-outline",
        value_fn=lambda activities: _sum_activities(activities, "durationWithoutStops", divisor=3600),
        is_aggregate=True,
    ),
    BoschBikeSensorDescription(
        key="total_calories",
        translation_key="total_calories",
        name="Total Calories",
        native_unit_of_measurement="kcal",
        state_class=SensorStateClass.TOTAL_INCREASING,
        icon="mdi:fire",
        value_fn=lambda activities: _sum_activities(activities, "caloriesBurned"),
        is_aggregate=True,
    ),
    BoschBikeSensorDescription(
        key="total_elevation_gain",
        translation_key="total_elevation_gain",
        name="Total Elevation Gain",
        native_unit_of_measurement=UnitOfLength.METERS,
        state_class=SensorStateClass.TOTAL_INCREASING,
        icon="mdi:elevation-rise",
        value_fn=lambda activities: _sum_activities(activities, "elevation", "gain"),
        is_aggregate=True,
        # BES2_STATISTICS_SENSORS defines the same key, and its value is the
        # bike's own lifetime figure from /statistics rather than a sum over
        # the rides we happen to have imported - so that one wins there.
        # Both would otherwise claim unique_id <bike>_total_elevation_gain
        # and Home Assistant would drop whichever was added second.
        bes2=False,
    ),
    BoschBikeSensorDescription(
        key="avg_speed_all_rides",
        translation_key="avg_speed_all_rides",
        name="Avg Speed (All Rides)",
        native_unit_of_measurement=UnitOfSpeed.KILOMETERS_PER_HOUR,
        icon="mdi:speedometer-medium",
        value_fn=lambda activities: _avg_activities(activities, "speed", "average"),
        is_aggregate=True,
    ),
    BoschBikeSensorDescription(
        key="avg_power_all_rides",
        translation_key="avg_power_all_rides",
        name="Avg Rider Power (All Rides)",
        native_unit_of_measurement=UnitOfPower.WATT,
        device_class=SensorDeviceClass.POWER,
        icon="mdi:lightning-bolt",
        value_fn=lambda activities: _avg_activities(activities, "riderPower", "average"),
        is_aggregate=True,
    ),
    BoschBikeSensorDescription(
        key="avg_cadence_all_rides",
        translation_key="avg_cadence_all_rides",
        name="Avg Cadence (All Rides)",
        native_unit_of_measurement="rpm",
        icon="mdi:rotate-right",
        value_fn=lambda activities: _avg_activities(activities, "cadence", "average"),
        is_aggregate=True,
    ),
)


GPS_COORDINATE_SENSORS: tuple[BoschBikeSensorDescription, ...] = (
    BoschBikeSensorDescription(
        key="last_ride_start_location",
        translation_key="last_ride_start_location",
        name="Last Ride Start Location",
        icon="mdi:map-marker",
        value_fn=lambda d: None,  # handled in BoschGPSSensor
    ),
    BoschBikeSensorDescription(
        key="last_ride_end_location",
        translation_key="last_ride_end_location",
        name="Last Ride End Location",
        icon="mdi:map-marker-check",
        value_fn=lambda d: None,  # handled in BoschGPSSensor
    ),
)


# Lifetime totals from the BES2 /statistics endpoint. Only created when the
# bike carries `_bes2_statistics` (i.e. eBike System 2); the value resolves
# live from coordinator.data. Smart System bikes never get these.
BES2_STATISTICS_SENSORS: tuple[BoschBikeSensorDescription, ...] = (
    # Same key - and therefore the same entity id - as the AGGREGATE_SENSORS
    # entry that is skipped for BES2, so it has to be presented the same way
    # too: the shipped card and the blueprints must not care which system
    # produced the value.
    BoschBikeSensorDescription(
        key="total_elevation_gain",
        translation_key="total_elevation_gain",
        name="Total Elevation Gain",
        native_unit_of_measurement=UnitOfLength.METERS,
        state_class=SensorStateClass.TOTAL_INCREASING,
        icon="mdi:elevation-rise",
        value_fn=lambda d: _safe_get(d, "_bes2_statistics", "total_elevation_gain_m"),
    ),
)


def _trick_entry(activity: dict, trick_type: str) -> dict[str, Any] | None:
    """Return one parsed trick type off the latest ride, or None.

    parse_trick_check() omits trick types it could not parse rather than
    filling them with zeros, so a missing key means "no data", not "none
    happened" - the distinction matters, which is why this returns None
    instead of an empty dict.
    """
    parsed = activity.get("_trick_check")
    if not isinstance(parsed, dict):
        return None
    entry = parsed.get(trick_type)
    return entry if isinstance(entry, dict) else None


def _trick_count(trick_type: str) -> Callable[[dict], int | None]:
    def _value(activity: dict) -> int | None:
        entry = _trick_entry(activity, trick_type)
        return entry.get("amount") if entry else None

    return _value


def _trick_attrs(trick_type: str) -> Callable[[dict], dict[str, Any]]:
    def _attrs(activity: dict) -> dict[str, Any]:
        entry = _trick_entry(activity, trick_type)
        if not entry:
            return {}
        # Everything except the count, which is already the state.
        return {k: v for k, v in entry.items() if k != "amount"}

    return _attrs


# Trick Check (Flow app v1.34, see trick_check.py). Only created for bikes
# whose activities actually carry a `tricks` block - accounts and systems
# Bosch has not rolled this out to would otherwise get five permanently
# unknown entities. A bike that starts reporting tricks later picks them up
# on the next reload of the config entry, the same way the BES2 statistics
# sensors above appear.
TRICK_SENSORS: tuple[BoschBikeSensorDescription, ...] = (
    BoschBikeSensorDescription(
        key="last_ride_jumps",
        translation_key="last_ride_jumps",
        name="Last Ride Jumps",
        icon="mdi:arrow-up-bold-hexagon-outline",
        state_class=SensorStateClass.MEASUREMENT,
        value_fn=_trick_count("jumps"),
        attrs_fn=_trick_attrs("jumps"),
        is_activity=True,
    ),
    # Broken out of the jumps attributes into its own entity because it is
    # the one trick figure people want to plot over time.
    BoschBikeSensorDescription(
        key="last_ride_max_jump_height",
        translation_key="last_ride_max_jump_height",
        name="Last Ride Max Jump Height",
        native_unit_of_measurement=UnitOfLength.METERS,
        device_class=SensorDeviceClass.DISTANCE,
        state_class=SensorStateClass.MEASUREMENT,
        icon="mdi:arrow-expand-up",
        suggested_display_precision=2,
        value_fn=lambda d: (_trick_entry(d, "jumps") or {}).get("max_height_m"),
        is_activity=True,
    ),
    BoschBikeSensorDescription(
        key="last_ride_manuals",
        translation_key="last_ride_manuals",
        name="Last Ride Manuals",
        icon="mdi:bike",
        state_class=SensorStateClass.MEASUREMENT,
        value_fn=_trick_count("manuals"),
        attrs_fn=_trick_attrs("manuals"),
        is_activity=True,
    ),
    BoschBikeSensorDescription(
        key="last_ride_stoppies",
        translation_key="last_ride_stoppies",
        name="Last Ride Stoppies",
        icon="mdi:bike",
        state_class=SensorStateClass.MEASUREMENT,
        value_fn=_trick_count("stoppies"),
        attrs_fn=_trick_attrs("stoppies"),
        is_activity=True,
    ),
    BoschBikeSensorDescription(
        key="last_ride_wheelies",
        translation_key="last_ride_wheelies",
        name="Last Ride Wheelies",
        icon="mdi:bike",
        state_class=SensorStateClass.MEASUREMENT,
        value_fn=_trick_count("wheelies"),
        attrs_fn=_trick_attrs("wheelies"),
        is_activity=True,
    ),
)


# --- COBI (SmartphoneHub with the COBI.Bike app) ------------------------------
#
# COBI delivers rides and hubs only. Its account device reuses the ride and
# total descriptions above for the fields COBI has (allowlists below), plus
# calendar period totals; each hub gets a device of its own.

COBI_ACTIVITY_KEYS: tuple[str, ...] = (
    "last_ride_date",
    "last_ride_start_time",
    "last_ride_end_time",
    "last_ride_distance",
    "last_ride_duration",
    "last_ride_elevation_gain",
    "last_ride_avg_speed",
    "last_ride_max_speed",
    "days_since_last_ride",
)
COBI_AGGREGATE_KEYS: tuple[str, ...] = (
    "total_rides",
    # The total distance summed up from the rides (COBI has no odometer).
    "total_distance_activities",
    "total_duration",
    "total_elevation_gain",
    "avg_speed_all_rides",
)


@dataclass(frozen=True, kw_only=True)
class BoschCobiPeriodDescription(SensorEntityDescription):
    """A calendar period total of a COBI account (see cobi.period_totals)."""

    period: str  # "week" | "month" | "year"
    field: str  # "distance_km" | "rides"


COBI_PERIOD_SENSORS: tuple[BoschCobiPeriodDescription, ...] = (
    BoschCobiPeriodDescription(
        key="distance_week",
        translation_key="distance_week",
        name="Distance this week",
        native_unit_of_measurement=UnitOfLength.KILOMETERS,
        device_class=SensorDeviceClass.DISTANCE,
        state_class=SensorStateClass.TOTAL,
        icon="mdi:map-marker-distance",
        period="week",
        field="distance_km",
    ),
    BoschCobiPeriodDescription(
        key="distance_month",
        translation_key="distance_month",
        name="Distance this month",
        native_unit_of_measurement=UnitOfLength.KILOMETERS,
        device_class=SensorDeviceClass.DISTANCE,
        state_class=SensorStateClass.TOTAL,
        icon="mdi:map-marker-distance",
        period="month",
        field="distance_km",
    ),
    BoschCobiPeriodDescription(
        key="distance_year",
        translation_key="distance_year",
        name="Distance this year",
        native_unit_of_measurement=UnitOfLength.KILOMETERS,
        device_class=SensorDeviceClass.DISTANCE,
        state_class=SensorStateClass.TOTAL,
        icon="mdi:map-marker-distance",
        period="year",
        field="distance_km",
    ),
    BoschCobiPeriodDescription(
        key="rides_week",
        translation_key="rides_week",
        name="Rides this week",
        state_class=SensorStateClass.TOTAL,
        icon="mdi:counter",
        period="week",
        field="rides",
    ),
    BoschCobiPeriodDescription(
        key="rides_month",
        translation_key="rides_month",
        name="Rides this month",
        state_class=SensorStateClass.TOTAL,
        icon="mdi:counter",
        period="month",
        field="rides",
    ),
    BoschCobiPeriodDescription(
        key="rides_year",
        translation_key="rides_year",
        name="Rides this year",
        state_class=SensorStateClass.TOTAL,
        icon="mdi:counter",
        period="year",
        field="rides",
    ),
)


@dataclass(frozen=True, kw_only=True)
class BoschCobiHubDescription(SensorEntityDescription):
    """A sensor of one COBI hub, reading the normalized hub dict."""

    value_fn: Callable[[dict], Any]


COBI_HUB_SENSORS: tuple[BoschCobiHubDescription, ...] = (
    BoschCobiHubDescription(
        key="cobi_hub_role",
        translation_key="cobi_hub_role",
        name="Role",
        device_class=SensorDeviceClass.ENUM,
        options=["owner", "guest"],
        entity_category=EntityCategory.DIAGNOSTIC,
        icon="mdi:account-key",
        value_fn=lambda hub: hub.get("role"),
    ),
    BoschCobiHubDescription(
        key="cobi_hub_activated_at",
        translation_key="cobi_hub_activated_at",
        name="Activated",
        device_class=SensorDeviceClass.TIMESTAMP,
        icon="mdi:calendar-check",
        value_fn=lambda hub: _parse_timestamp(hub.get("activated_at")),
    ),
)


def _cobi_account_device(coordinator: BoschEBikeCoordinator, title: str) -> DeviceInfo:
    return DeviceInfo(
        identifiers={(DOMAIN, coordinator.cobi_account_id)},
        name=title,
        manufacturer="Bosch",
        model="COBI",
    )


async def _async_setup_cobi(
    hass: HomeAssistant,
    entry: ConfigEntry,
    coordinator: BoschEBikeCoordinator,
    async_add_entities: AddEntitiesCallback,
) -> None:
    """Entities of a COBI account: one account device plus one per hub.

    The account sensors are created unconditionally, never depending on
    whether rides are loaded yet; otherwise a start during an outage of the
    ride list would leave them missing. Hubs are known after the first poll
    (a hub list that fails at setup leaves none), a hub added later needs a
    reload.
    """
    title = entry.title or "Bosch COBI"
    account: list[SensorEntity] = [
        BoschCobiSensor(coordinator, desc, title)
        for desc in (*ACTIVITY_SENSORS, *AGGREGATE_SENSORS)
        if desc.key in COBI_ACTIVITY_KEYS or desc.key in COBI_AGGREGATE_KEYS
    ]
    account.extend(
        BoschCobiPeriodSensor(coordinator, desc, title) for desc in COBI_PERIOD_SENSORS
    )
    async_add_entities(scope_for_entry(hass, entry, account))

    hubs = [
        h for h in (coordinator.data.get("cobi_hubs") or [])
        if isinstance(h, dict) and h.get("serial")
    ]
    hub_entities: list[SensorEntity] = [
        BoschCobiHubSensor(coordinator, desc, hub, numbered=len(hubs) > 1)
        for hub in hubs
        for desc in COBI_HUB_SENSORS
    ]
    if hub_entities:
        async_add_entities(scope_for_entry(hass, entry, hub_entities))


def _bike_has_trick_data(data: dict, bike_id: str) -> bool:
    """True if any of this bike's rides carries parsed Trick Check data.

    Checked across all of the bike's activities, not just the latest one -
    the newest ride having no `tricks` block would otherwise hide the
    sensors from someone whose previous ride did report tricks.
    """
    return any(
        isinstance(a.get("_trick_check"), dict)
        for a in _activities_for_bike(data, bike_id)
    )


async def async_setup_entry(
    hass: HomeAssistant,
    entry: ConfigEntry,
    async_add_entities: AddEntitiesCallback,
) -> None:
    """Set up Bosch eBike sensors from a config entry."""
    coordinator: BoschEBikeCoordinator = hass.data[DOMAIN][entry.entry_id]

    if coordinator.is_cobi:
        await _async_setup_cobi(hass, entry, coordinator, async_add_entities)
        return

    entities: list[BoschEBikeSensor] = []

    bikes = coordinator.data.get("bikes", [])
    # eBike System 2 has no service book / bike pass / per-mode / consumption /
    # range-estimate data; those entities are skipped so BES2 users don't get a
    # row of permanently-unknown sensors. GPS, activities, odometer, totals and
    # maintenance work for both systems.
    is_bes2 = coordinator.is_bes2
    for bike in bikes:
        bike_id = bike.get("id", "unknown")
        drive_name = _safe_get(bike, "driveUnit", "productName") or "eBike"

        # Bike hardware sensors (skip Smart-System-only ones for BES2)
        for desc in BIKE_SENSORS:
            if is_bes2 and not desc.bes2:
                continue
            # issue #60 follow-up: the odometer sensor's floor/live-boost
            # value is only recomputed when this entity's own state is
            # rewritten. As a plain CoordinatorEntity, that only happened on
            # the coordinator's own cloud poll, so a live odometer
            # update (bike reconnecting at home) sat unused until the next
            # poll happened to catch up too - by which point the cloud value
            # had usually also synced, making the boost look like it never
            # fired early. Passing the live entity_id here wires up the same
            # immediate-update subscription BoschCurrentRangeSensor already
            # uses for the live SoC entity, below.
            # Use the ambiguity-checked resolver, not the raw
            # live_odometer_entity() - must match exactly what
            # _floored_odometer_km() itself trusts for this bike (see
            # _unambiguous_live_odometer_entity's own docstring), otherwise a
            # legacy multi-bike config with an unmigrated flat entity option
            # would have every bike subscribe to the SAME shared entity even
            # though the boost can structurally never apply to any of them,
            # causing pointless async_write_ha_state()/recorder writes.
            live_entity_id = (
                coordinator._unambiguous_live_odometer_entity(bike_id)
                if desc.key == "odometer" else None
            )
            entities.append(
                BoschEBikeSensor(coordinator, desc, bike_id, drive_name, live_entity_id)
            )

        # BES2 lifetime totals (only when /statistics data is present)
        if bike.get("_bes2_statistics"):
            for desc in BES2_STATISTICS_SENSORS:
                entities.append(BoschEBikeSensor(coordinator, desc, bike_id, drive_name))

        # Trick Check (only for bikes whose rides actually report tricks)
        if _bike_has_trick_data(coordinator.data, bike_id):
            for desc in TRICK_SENSORS:
                entities.append(BoschEBikeSensor(coordinator, desc, bike_id, drive_name))

        # Battery sensors (per battery). BES2 batteries carry no cloud fields
        # (deliveredWhOverLifetime/chargeCycles) and no service-book SoH, so
        # that part of the per-battery block is skipped for BES2 — but the
        # loop itself now always runs, since the Diagnosis Field Data sensors
        # below need it for both systems (capacity test) or BES2 only
        # (battery field data).
        for idx, battery in enumerate(bike.get("batteries", []) or []):
            bat_name = battery.get("productName") or f"Battery {idx + 1}"
            bat_prefix = f"battery_{idx + 1}"
            bat_serial = battery.get("serialNumber")

            if not is_bes2:
                entities.extend(
                    _create_battery_sensors(coordinator, bike_id, drive_name, battery, bat_prefix, bat_name)
                )

                # State-of-Health sensors from the service book (dealer capacity
                # measurement). serialNumber captured at creation time; values
                # resolve from coordinator.data["service_records"]. Commonly None.
                entities.append(
                    BoschBatterySohSensor(
                        coordinator, bike_id, drive_name, bat_name, bat_prefix, bat_serial,
                        field="soh_pct",
                        translation_key="battery_state_of_health",
                        key_suffix="soh",
                        native_unit_of_measurement=PERCENTAGE,
                        state_class=SensorStateClass.MEASUREMENT,
                        icon="mdi:battery-heart-variant",
                        suggested_display_precision=0,
                    )
                )
                entities.append(
                    BoschBatterySohSensor(
                        coordinator, bike_id, drive_name, bat_name, bat_prefix, bat_serial,
                        field="measured_wh",
                        translation_key="battery_measured_capacity",
                        key_suffix="measured_capacity",
                        native_unit_of_measurement=UnitOfEnergy.WATT_HOUR,
                        state_class=SensorStateClass.MEASUREMENT,
                        icon="mdi:battery",
                    )
                )

            # Capacity Tester history (Diagnosis Field Data API). Documented
            # for both Smart System and BES2; commonly None unless a dealer
            # has connected a physical Bosch Capacity Tester to this battery.
            entities.append(
                BoschCapacityTestSensor(
                    coordinator, bike_id, drive_name, bat_name, bat_prefix, bat_serial
                )
            )

            # Battery field data (Diagnosis Field Data API) is BES2-only per
            # the Data Act appendix — no Smart System variant exists.
            if is_bes2:
                entities.append(
                    BoschBatteryFieldDataSensor(
                        coordinator, bike_id, drive_name, bat_name, bat_prefix, bat_serial
                    )
                )

        # Drive-unit field data (Diagnosis Field Data API) is likewise
        # BES2-only, one sensor per bike (one drive unit per bike).
        if is_bes2:
            entities.append(
                BoschDriveUnitFieldDataSensor(coordinator, bike_id, drive_name)
            )

        # Per-assist-mode reachable range sensors (one per active mode, API order)
        for idx, mode in enumerate(reachable_ranges(bike)):
            mode_name = mode.get("name") or f"Mode {idx + 1}"
            entities.append(
                BoschReachableRangeSensor(coordinator, bike_id, drive_name, idx, mode_name)
            )
        # The same figures as one value, the way the Flow app shows them
        # ("40 to 84 km"). Created whenever the per-mode sensors are, so it
        # never exists for eBike System 2 (no per-mode range there).
        if reachable_ranges(bike):
            entities.append(BoschReachableRangeBandSensor(coordinator, bike_id, drive_name))

        # Per-assist-mode lifetime distance/energy stats from the newest customer
        # report (service book). These only exist when a dealer customer report is
        # present, so we create them based on the modes available at setup time.
        # If service_records is empty/absent at setup, none are created for this
        # bike (nice-to-have; acceptable).
        setup_records = coordinator.data.get("service_records", {}).get(bike_id)
        for idx, stat in enumerate(assist_mode_stats(setup_records)):
            mode_name = stat.get("name") or f"Mode {idx + 1}"
            entities.append(
                BoschLifetimeStatSensor(
                    coordinator, bike_id, drive_name, idx, mode_name, kind="distance"
                )
            )
            entities.append(
                BoschLifetimeStatSensor(
                    coordinator, bike_id, drive_name, idx, mode_name, kind="energy"
                )
            )

        # Service history + component inventory come from the service book /
        # bike profile, which BES2 does not provide -> skip for BES2.
        if not is_bes2:
            entities.append(
                BoschLastServiceSensor(coordinator, bike_id, drive_name, kind="date")
            )
            entities.append(
                BoschLastServiceSensor(coordinator, bike_id, drive_name, kind="dealer")
            )
            entities.append(
                BoschLastServiceSensor(coordinator, bike_id, drive_name, kind="odometer")
            )
            entities.append(
                BoschComponentInventorySensor(coordinator, bike_id, drive_name)
            )

        # Last ride max altitude (single instance, derived from activity details)
        entities.append(
            BoschMaxAltitudeSensor(coordinator, bike_id, drive_name)
        )

        # Activity sensors (attached to first bike)
        for desc in ACTIVITY_SENSORS:
            entities.append(BoschEBikeSensor(coordinator, desc, bike_id, drive_name))

        # Aggregate sensors (statistics across all rides). The bes2 check is
        # not decoration: total_elevation_gain also exists in
        # BES2_STATISTICS_SENSORS above, and without it both descriptions
        # claim the same unique_id on a BES2 account.
        for desc in AGGREGATE_SENSORS:
            if is_bes2 and not desc.bes2:
                continue
            entities.append(BoschEBikeSensor(coordinator, desc, bike_id, drive_name))

        # GPS coordinate sensors (start/end location)
        for desc in GPS_COORDINATE_SENSORS:
            entities.append(BoschGPSSensor(coordinator, desc, bike_id, drive_name))

        # Battery consumption (needs deliveredWhOverLifetime deltas) and the
        # range estimate (needs consumption history) have no BES2 data source.
        if not is_bes2:
            # Battery consumption sensors (Wh delta tracking)
            for desc in BATTERY_CONSUMPTION_SENSORS:
                entities.append(BoschBatteryConsumptionSensor(coordinator, desc, bike_id, drive_name))

        # Service-due derived sensors (days/km remaining). Kept for BES2: they
        # work off the user-editable service-due overrides (date/odometer).
        entities.append(BoschServiceDueSensor(coordinator, bike_id, drive_name, kind="days"))
        entities.append(BoschServiceDueSensor(coordinator, bike_id, drive_name, kind="km"))

        # Per-bike live SoC sensor (issue #44): each bike's own bridge, not
        # a single account-wide entity, so two bikes never share a value.
        soc_entity = coordinator.live_soc_entity(bike_id)

        # Charge session summary plus the running total that feeds Home
        # Assistant's Energy Dashboard. Outside the BES2 gate below on
        # purpose: both are derived purely from the live SoC signal, so they
        # work for eBike System 2 users running the bridge just as well.
        # One tracker per bike, shared by the pair - see
        # BoschChargedEnergySensor for which of the two owns it.
        if soc_entity:
            monitor = ChargeSessionMonitor(hass, coordinator, bike_id, soc_entity)
            # A charge that was running when Home Assistant last stopped is
            # picked up again here, before any entity exists. The sensors
            # then restore their own state on top of it, which is safe in
            # either order (see ChargeSessionTracker.restore_summary and
            # restore_total_energy).
            await monitor.async_restore()
            # Tied to the config entry, not to an entity: see charge_monitor.py
            # for why the subscription must outlive either sensor being
            # disabled in the entity registry.
            entry.async_on_unload(monitor.async_start())
            entities.append(
                BoschChargeSessionSensor(bike_id, drive_name, monitor)
            )
            entities.append(
                BoschChargedEnergySensor(bike_id, drive_name, monitor)
            )

            # Charge-time-remaining estimate, learned from this bike's own
            # charge history (see charge_rate_estimate.py). Needs the
            # coordinator too, for charge_history() - unlike the pair above.
            entities.append(
                BoschTimeRemaining80Sensor(bike_id, drive_name, monitor, coordinator)
            )
            entities.append(
                BoschTimeRemaining100Sensor(bike_id, drive_name, monitor, coordinator)
            )
            entities.append(
                BoschEstimatedReady80Sensor(bike_id, drive_name, monitor, coordinator)
            )
            entities.append(
                BoschEstimatedReady100Sensor(bike_id, drive_name, monitor, coordinator)
            )

        # Estimated range (clearly labelled estimate, derived from history)
        if not is_bes2:
            entities.append(BoschRangeEstimateSensor(coordinator, bike_id, drive_name))
            if soc_entity:
                entities.append(
                    BoschCurrentRangeSensor(coordinator, bike_id, drive_name, soc_entity)
                )

            # Charging energy over rolling 7/30/365-day windows (dashboard
            # card's charging-cost summary). BES2 has no consumption data,
            # same gate as the range estimate above.
            for window_key, translation_key in ENERGY_WINDOW_DEFS:
                entities.append(
                    BoschEnergyWindowSensor(
                        coordinator, bike_id, drive_name, window_key, translation_key
                    )
                )

        # Maintenance overview (count of items due/overdue + full list as attributes)
        entities.append(BoschMaintenanceOverviewSensor(coordinator, bike_id, drive_name))

    # Account-level diagnostic: activities the attribution (the bikeId Bosch
    # delivers, else the odometer) could not match to any bike. Only meaningful (and only ever non-empty)
    # for multi-bike Smart System accounts.
    if not is_bes2 and len(bikes) > 1:
        entities.append(
            BoschUnassignedActivitiesSensor(coordinator, entry.entry_id)
        )

    # Experimental live data from EBikeData (webhook), only while switched on.
    if coordinator.live_hub is not None:
        from .live_entities import build_history_sensors, build_live_sensors

        entities.extend(build_live_sensors(coordinator.live_hub, bikes))
        if coordinator.live_hub.history:
            entities.extend(build_history_sensors(coordinator.live_hub, bikes))

    async_add_entities(scope_for_entry(hass, entry, entities))


def _create_battery_sensors(
    coordinator: BoschEBikeCoordinator,
    bike_id: str,
    drive_name: str,
    battery: dict,
    prefix: str,
    bat_name: str,
) -> list[BoschEBikeSensor]:
    """Create sensor entities for a single battery.

    The translation keys are there so that a card (or any script reading the
    entity registry) can find these sensors without relying on their entity
    IDs, which Home Assistant keeps from the time the entity was created and
    which users rename. They are deliberately the same for every battery of a
    bike: what tells two batteries apart is the product name in the entity
    name and the battery number in the unique ID, so a reader that wants the
    total over a bike has to collect every entity of the device with that key.

    The names come from the translation files (issue #106) and keep the
    battery's product name through the placeholder {battery}.
    """
    descs = [
        BoschBikeSensorDescription(
            key=f"{prefix}_wh_lifetime",
            translation_key="battery_wh_lifetime",
            translation_placeholders={"battery": bat_name},
            native_unit_of_measurement=UnitOfEnergy.WATT_HOUR,
            device_class=SensorDeviceClass.ENERGY,
            state_class=SensorStateClass.TOTAL_INCREASING,
            icon="mdi:battery-charging",
            value_fn=lambda d, b=battery: b.get("deliveredWhOverLifetime"),
        ),
        BoschBikeSensorDescription(
            key=f"{prefix}_charge_cycles_total",
            translation_key="battery_charge_cycles",
            translation_placeholders={"battery": bat_name},
            icon="mdi:battery-sync",
            state_class=SensorStateClass.TOTAL_INCREASING,
            value_fn=lambda d, b=battery: _safe_get(b, "chargeCycles", "total"),
        ),
        BoschBikeSensorDescription(
            key=f"{prefix}_charge_cycles_on_bike",
            translation_key="battery_cycles_on_bike",
            translation_placeholders={"battery": bat_name},
            icon="mdi:battery-sync",
            state_class=SensorStateClass.TOTAL_INCREASING,
            value_fn=lambda d, b=battery: _safe_get(b, "chargeCycles", "onBike"),
        ),
        BoschBikeSensorDescription(
            key=f"{prefix}_charge_cycles_off_bike",
            translation_key="battery_cycles_off_bike",
            translation_placeholders={"battery": bat_name},
            icon="mdi:battery-sync",
            state_class=SensorStateClass.TOTAL_INCREASING,
            value_fn=lambda d, b=battery: _safe_get(b, "chargeCycles", "offBike"),
        ),
    ]
    return [BoschEBikeSensor(coordinator, desc, bike_id, drive_name) for desc in descs]


def _activities_for_bike(coordinator_data: dict, bike_id: str) -> list[dict]:
    """Filter all_activities down to the ones attributed to this bike.

    Falls back to the unfiltered (account-wide) list when attribution is
    empty, which covers single-bike accounts and the brief startup window
    before the first attribution pass has run.
    """
    all_activities = coordinator_data.get("all_activities", [])
    activity_bike = coordinator_data.get("activity_bike", {})
    if not activity_bike:
        return all_activities
    return [a for a in all_activities if activity_bike.get(a.get("id")) == bike_id]


class BoschEBikeSensor(CoordinatorEntity[BoschEBikeCoordinator], SensorEntity):
    """Representation of a Bosch eBike sensor."""

    entity_description: BoschBikeSensorDescription
    _attr_has_entity_name = True

    def __init__(
        self,
        coordinator: BoschEBikeCoordinator,
        description: BoschBikeSensorDescription,
        bike_id: str,
        drive_name: str,
        live_entity_id: str | None = None,
    ) -> None:
        super().__init__(coordinator)
        self.entity_description = description
        self._bike_id = bike_id
        self._attr_unique_id = f"{bike_id}_{description.key}"
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, bike_id)},
            name=drive_name,
            manufacturer="Bosch",
            model=drive_name,
        )
        # issue #60 follow-up: only set for the odometer entity, when a live
        # odometer entity is configured for this bike (see the call site).
        # None for every other description, in which case this entity just
        # behaves like a plain CoordinatorEntity, updating on the
        # coordinator's own poll cycle as before.
        self._live_entity_id = live_entity_id

    async def async_added_to_hass(self) -> None:
        await super().async_added_to_hass()
        if self._live_entity_id:
            self.async_on_remove(
                async_track_state_change_event(
                    self.hass, [self._live_entity_id], self._on_live_entity_change
                )
            )

    @callback
    def _on_live_entity_change(self, event: Event) -> None:
        """Re-evaluate native_value immediately when the linked live entity changes.

        Without this, the floor/live-boost value computed in
        coordinator._floored_odometer_km() was only ever re-read when the
        CLOUD coordinator's own poll rewrote this entity's state -
        the live entity itself updating (e.g. the bike reconnecting at home)
        did not, by itself, trigger a re-read. In practice that made the
        boost appear to only kick in whenever the cloud poll happened to
        catch up too, defeating its purpose of showing the correct mileage
        immediately (reported by crazy-joe28 on issue #60 against v1.19.30).
        """
        self.async_write_ha_state()

    @property
    def native_value(self) -> Any:
        """Return the sensor value."""
        if self.entity_description.is_aggregate:
            if self.coordinator.activities_unknown:
                return None
            activities = _activities_for_bike(self.coordinator.data, self._bike_id)
            return self.entity_description.value_fn(activities)

        if self.entity_description.is_activity:
            activities = _activities_for_bike(self.coordinator.data, self._bike_id)
            activity = activities[0] if activities else None
            if not activity:
                return None
            return self.entity_description.value_fn(activity)

        # Find this bike in coordinator data
        for bike in self.coordinator.data.get("bikes", []):
            if bike.get("id") == self._bike_id:
                value = self.entity_description.value_fn(bike)
                # issue #60: floor the lifetime odometer so a brief cloud dip
                # never shows as a visible drop. Display-only - deliberately
                # not applied to the bike dict itself, see
                # coordinator._floored_odometer_km() for why.
                if self.entity_description.key == "odometer" and isinstance(value, (int, float)):
                    # issue #107: the cloud profile can lag behind for weeks while
                    # rides keep arriving. Show the best-known value, the same one
                    # the service-due sensors use (end of the latest attributed
                    # ride), bounded like the live boost so a single bad ride value
                    # cannot raise the persisted floor for good.
                    best_m = self.coordinator._bike_current_odometer(bike)
                    if isinstance(best_m, (int, float)):
                        best_km = round(best_m / 1000, 1)
                        if value < best_km <= value + self.coordinator.LIVE_ODOMETER_BOOST_MAX_EXCESS_KM:
                            value = best_km
                    value = self.coordinator._floored_odometer_km(self._bike_id, value)
                return value
        return None

    @property
    def extra_state_attributes(self) -> dict[str, Any] | None:
        """Description-supplied extra attributes, if any.

        Only the Trick Check descriptions set attrs_fn; every other sensor
        keeps returning None here exactly as before.
        """
        attrs_fn = self.entity_description.attrs_fn
        if attrs_fn is None:
            return None
        if self.entity_description.is_activity:
            activities = _activities_for_bike(self.coordinator.data, self._bike_id)
            source = activities[0] if activities else None
        elif self.entity_description.is_aggregate:
            source = _activities_for_bike(self.coordinator.data, self._bike_id)
        else:
            source = next(
                (
                    bike
                    for bike in self.coordinator.data.get("bikes", [])
                    if bike.get("id") == self._bike_id
                ),
                None,
            )
        if source is None:
            return None
        return attrs_fn(source) or None


class BoschCobiSensor(BoschEBikeSensor):
    """A ride or total sensor on the account device of a COBI entry.

    Same descriptions and values as for the other systems: COBI rides are
    normalized into the Smart System summary shape, and with no bike
    attribution every ride counts for the account.
    """

    # Which attributes carry the bike type and the duration estimate.
    _BIKE_TYPE_KEYS = ("last_ride_date", "last_ride_distance")
    _BY_TYPE_KEYS = ("total_rides", "total_distance_activities")

    def __init__(
        self,
        coordinator: BoschEBikeCoordinator,
        description: BoschBikeSensorDescription,
        title: str,
    ) -> None:
        super().__init__(coordinator, description, coordinator.cobi_account_id, title)
        self._attr_device_info = _cobi_account_device(coordinator, title)

    @property
    def extra_state_attributes(self) -> dict[str, Any] | None:
        key = self.entity_description.key
        activities = self.coordinator.data.get("all_activities") or []
        if key in self._BIKE_TYPE_KEYS and activities:
            return {"bike_type": activities[0].get("_cobi_bike_type")}
        if key == "last_ride_duration" and activities:
            # True when Bosch sent no usable moving time and the wall clock
            # time of the ride stands in for it.
            return {"estimated": bool(activities[0].get("_cobi_duration_estimated"))}
        if key in self._BY_TYPE_KEYS and not self.coordinator.activities_unknown:
            return {"rides_by_bike_type": cobi.rides_by_bike_type(activities)}
        if key == "total_duration" and not self.coordinator.activities_unknown:
            return {
                "estimated_rides": sum(
                    1 for a in activities if a.get("_cobi_duration_estimated")
                )
            }
        return None


class BoschCobiPeriodSensor(CoordinatorEntity[BoschEBikeCoordinator], SensorEntity):
    """Distance or ride count of this week, month or year (local time)."""

    entity_description: BoschCobiPeriodDescription
    _attr_has_entity_name = True

    def __init__(
        self,
        coordinator: BoschEBikeCoordinator,
        description: BoschCobiPeriodDescription,
        title: str,
    ) -> None:
        super().__init__(coordinator)
        self.entity_description = description
        self._attr_unique_id = f"{coordinator.cobi_account_id}_{description.key}"
        self._attr_device_info = _cobi_account_device(coordinator, title)

    def _period(self) -> dict[str, Any]:
        totals = cobi.period_totals(
            self.coordinator.data.get("all_activities") or [], dt_util.now()
        )
        return totals[self.entity_description.period]

    @property
    def native_value(self) -> Any:
        if self.coordinator.activities_unknown:
            return None
        return self._period()[self.entity_description.field]

    @property
    def last_reset(self) -> datetime | None:
        return self._period()["start"]


class BoschCobiHubSensor(CoordinatorEntity[BoschEBikeCoordinator], SensorEntity):
    """A sensor of one COBI SmartphoneHub, on the hub's own device."""

    entity_description: BoschCobiHubDescription
    _attr_has_entity_name = True

    def __init__(
        self,
        coordinator: BoschEBikeCoordinator,
        description: BoschCobiHubDescription,
        hub: dict[str, Any],
        numbered: bool = False,
    ) -> None:
        super().__init__(coordinator)
        self.entity_description = description
        serial = hub["serial"]
        self._serial = serial
        suffix = description.key.removeprefix("cobi_hub_")
        # Same prefix as the device id, so scope_for_entry can give a GUEST
        # hub that two accounts in this Home Assistant see its own ids.
        self._attr_unique_id = f"cobi_hub_{serial}_{suffix}"
        part = hub.get("part")
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, f"cobi_hub_{serial}")},
            name=f"SmartphoneHub {serial[-4:]}" if numbered else "SmartphoneHub",
            manufacturer="Bosch",
            model=f"SmartphoneHub ({part})" if part else "SmartphoneHub",
            serial_number=serial,
            # No via_device link to the account device: Home Assistant
            # 2026.10 deprecates the (domain, id) form in favour of a
            # registry device id, which older versions do not know.
        )

    def _hub(self) -> dict[str, Any] | None:
        return next(
            (
                h for h in (self.coordinator.data.get("cobi_hubs") or [])
                if isinstance(h, dict) and h.get("serial") == self._serial
            ),
            None,
        )

    @property
    def available(self) -> bool:
        return super().available and self._hub() is not None

    @property
    def native_value(self) -> Any:
        hub = self._hub()
        return self.entity_description.value_fn(hub) if hub else None


class BoschReachableRangeSensor(CoordinatorEntity[BoschEBikeCoordinator], SensorEntity):
    """Bosch per-assist-mode reachable range (one sensor per active mode).

    Uses a literal mode name (like the per-battery sensors), so no
    translation_key is required. Resolves its value from the live bike data
    via profile_extra.reachable_ranges by position in API order.
    """

    _attr_has_entity_name = True
    _attr_device_class = SensorDeviceClass.DISTANCE
    _attr_native_unit_of_measurement = UnitOfLength.KILOMETERS
    _attr_state_class = SensorStateClass.MEASUREMENT
    _attr_icon = "mdi:map-marker-distance"
    _attr_suggested_display_precision = 1

    def __init__(
        self,
        coordinator: BoschEBikeCoordinator,
        bike_id: str,
        drive_name: str,
        index: int,
        mode_name: str,
    ) -> None:
        super().__init__(coordinator)
        self._bike_id = bike_id
        self._index = index
        self._mode_name = mode_name
        self._attr_translation_key = "reachable_range"
        self._attr_translation_placeholders = {"mode": mode_name}
        self._attr_unique_id = f"{bike_id}_reachable_range_{index}"
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, bike_id)},
            name=drive_name,
            manufacturer="Bosch",
            model=drive_name,
        )

    @property
    def native_value(self) -> float | None:
        """Return the reachable range (km) for this mode by API position."""
        for bike in self.coordinator.data.get("bikes", []):
            if bike.get("id") == self._bike_id:
                ranges = reachable_ranges(bike)
                if len(ranges) <= self._index:
                    return None
                return ranges[self._index]["range_km"]
        return None

    @property
    def extra_state_attributes(self) -> dict[str, Any]:
        """Expose the assist mode this range belongs to."""
        return {"assist_mode": self._mode_name}


class BoschReachableRangeBandSensor(CoordinatorEntity[BoschEBikeCoordinator], SensorEntity):
    """Bosch's reachable range across all assist modes as one value, like Flow.

    The state is text ("37\u201380 km": lowest to highest mode), so it has no unit
    or device class and does not graph; the numbers are in the attributes
    (min_km, max_km) and in the per-mode sensors it summarises. Like those it
    follows the bike's last sync (see profile_extra.reachable_range_band).

    Its key and its name ("Range Band") hold no "reachable_range", on purpose:
    the dashboard card picks the per-mode pills by that part of the entity_id
    or by the translation key reachable_range, and this one is not a mode.
    """

    _attr_has_entity_name = True
    _attr_icon = "mdi:map-marker-distance"
    _attr_translation_key = "range_band"

    def __init__(
        self,
        coordinator: BoschEBikeCoordinator,
        bike_id: str,
        drive_name: str,
    ) -> None:
        super().__init__(coordinator)
        self._bike_id = bike_id
        self._attr_unique_id = f"{bike_id}_range_band"
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, bike_id)},
            name=drive_name,
            manufacturer="Bosch",
            model=drive_name,
        )

    def _band(self) -> dict[str, Any] | None:
        for bike in self.coordinator.data.get("bikes", []):
            if bike.get("id") == self._bike_id:
                return reachable_range_band(bike)
        return None

    @property
    def native_value(self) -> str | None:
        band = self._band()
        return band["text"] if band else None

    @property
    def extra_state_attributes(self) -> dict[str, Any] | None:
        band = self._band()
        if not band:
            return None
        return {
            key: band[key]
            for key in ("min_km", "max_km", "min_modes", "max_modes", "ranges")
        }


class BoschBatterySohSensor(CoordinatorEntity[BoschEBikeCoordinator], SensorEntity):
    """Per-battery State-of-Health / measured-capacity sensor.

    Reads the dealer capacity measurement from the service book via
    profile_extra.battery_soh(service_records, serial). The serial number is
    captured at creation time and the value is resolved live from
    coordinator.data["service_records"], keyed by bike_id. A measurement only
    exists if a dealer performed a battery capacity test, so in the common case
    battery_soh returns None and the entity reports unavailable / None.

    The name is translated and keeps the product name through {battery}.
    """

    _attr_has_entity_name = True

    def __init__(
        self,
        coordinator: BoschEBikeCoordinator,
        bike_id: str,
        drive_name: str,
        bat_name: str,
        prefix: str,
        serial: str | None,
        *,
        field: str,
        translation_key: str,
        key_suffix: str,
        native_unit_of_measurement: str | None = None,
        device_class: SensorDeviceClass | None = None,
        state_class: SensorStateClass | None = None,
        icon: str | None = None,
        suggested_display_precision: int | None = None,
    ) -> None:
        super().__init__(coordinator)
        self._bike_id = bike_id
        self._serial = serial
        self._field = field
        self._attr_translation_key = translation_key
        self._attr_translation_placeholders = {"battery": bat_name}
        self._attr_unique_id = f"{bike_id}_{prefix}_{key_suffix}"
        self._attr_native_unit_of_measurement = native_unit_of_measurement
        self._attr_device_class = device_class
        self._attr_state_class = state_class
        if icon is not None:
            self._attr_icon = icon
        if suggested_display_precision is not None:
            self._attr_suggested_display_precision = suggested_display_precision
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, bike_id)},
            name=drive_name,
            manufacturer="Bosch",
            model=drive_name,
        )

    def _soh(self) -> dict | None:
        """Resolve the SoH data dict for this battery, or None."""
        if not self._serial:
            return None
        records = self.coordinator.data.get("service_records", {}).get(self._bike_id)
        return battery_soh(records, self._serial)

    @property
    def native_value(self) -> float | None:
        """Return the requested SoH field, or None if no measurement exists."""
        soh = self._soh()
        if soh is None:
            return None
        return soh.get(self._field)

    @property
    def extra_state_attributes(self) -> dict[str, Any]:
        """Expose the remaining SoH fields so they are not lost."""
        if self._field != "soh_pct":
            return {}
        soh = self._soh()
        if soh is None:
            return {}
        return {
            "nominal_wh": soh.get("nominal_wh"),
            "full_charge_cycles": soh.get("full_charge_cycles"),
            "measured_at": soh.get("measured_at"),
        }


class BoschCapacityTestSensor(CoordinatorEntity[BoschEBikeCoordinator], SensorEntity):
    """Latest Bosch Capacity Tester measurement for one battery.

    Documented for both Smart System and eBike System 2. Distinct from
    BoschBatterySohSensor above: that one reads the Digital Service Book's
    customer-report capacity figure, this one reads the dedicated Capacity
    Tester device history (Diagnosis Field Data API) — a different data
    source that a dealer may or may not have ever run, independent of
    whether a service-book customer report exists. serial is captured at
    creation time; the value is resolved live from
    coordinator.data["capacity_testers"], parsed via
    diagnosis_field_data.capacity_test_summary(). A measurement only exists
    if a dealer connected a physical Bosch Capacity Tester to this battery,
    so in the common case this reports unknown.

    The real REST path for this endpoint family is unconfirmed (see
    CAPACITY_TESTERS_PATH_CANDIDATES in const.py) — if none of the
    candidates resolve for this account, this sensor also reports unknown,
    indistinguishable from "no capacity test yet".
    """

    _attr_has_entity_name = True
    _attr_entity_category = EntityCategory.DIAGNOSTIC

    def __init__(
        self,
        coordinator: BoschEBikeCoordinator,
        bike_id: str,
        drive_name: str,
        bat_name: str,
        prefix: str,
        serial: str | None,
    ) -> None:
        super().__init__(coordinator)
        self._serial = serial
        self._attr_translation_key = "battery_capacity_test"
        self._attr_translation_placeholders = {"battery": bat_name}
        self._attr_unique_id = f"{bike_id}_{prefix}_capacity_test"
        self._attr_native_unit_of_measurement = UnitOfEnergy.WATT_HOUR
        self._attr_state_class = SensorStateClass.MEASUREMENT
        self._attr_icon = "mdi:battery-clock"
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, bike_id)},
            name=drive_name,
            manufacturer="Bosch",
            model=drive_name,
        )

    def _summary(self) -> dict | None:
        if not self._serial:
            return None
        raw = self.coordinator.data.get("capacity_testers", {}).get(self._serial)
        return capacity_test_summary(raw)

    @property
    def native_value(self) -> float | None:
        summary = self._summary()
        return summary.get("measured_wh") if summary else None

    @property
    def extra_state_attributes(self) -> dict[str, Any]:
        summary = self._summary()
        if not summary:
            return {}
        return {
            "nominal_wh": summary.get("nominal_wh"),
            "full_charge_cycles": summary.get("full_charge_cycles"),
            "on_bike_measurement": summary.get("on_bike_measurement"),
            "tested_at": summary.get("tested_at"),
        }


class BoschBatteryFieldDataSensor(CoordinatorEntity[BoschEBikeCoordinator], SensorEntity):
    """Dealer DiagnosticTool 3 battery field data. eBike System 2 only.

    No Smart System equivalent exists per the Data Act appendix. Unlike the
    Smart-System-only BoschBatterySohSensor (Digital Service Book), this is
    currently the only battery-health data source available for eBike
    System 2 accounts. serial captured at creation time; value resolved
    live from coordinator.data["battery_field_data"].
    """

    _attr_has_entity_name = True
    _attr_entity_category = EntityCategory.DIAGNOSTIC

    def __init__(
        self,
        coordinator: BoschEBikeCoordinator,
        bike_id: str,
        drive_name: str,
        bat_name: str,
        prefix: str,
        serial: str | None,
    ) -> None:
        super().__init__(coordinator)
        self._serial = serial
        self._attr_translation_key = "battery_health_diagnosis"
        self._attr_translation_placeholders = {"battery": bat_name}
        self._attr_unique_id = f"{bike_id}_{prefix}_diagnosis_battery"
        self._attr_native_unit_of_measurement = PERCENTAGE
        self._attr_state_class = SensorStateClass.MEASUREMENT
        self._attr_icon = "mdi:battery-heart-variant"
        self._attr_suggested_display_precision = 0
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, bike_id)},
            name=drive_name,
            manufacturer="Bosch",
            model=drive_name,
        )

    def _data(self) -> dict | None:
        if not self._serial:
            return None
        raw = self.coordinator.data.get("battery_field_data", {}).get(self._serial)
        return battery_field_data(raw)

    @property
    def native_value(self) -> float | None:
        data = self._data()
        return data.get("present_abacus_soh") if data else None

    @property
    def extra_state_attributes(self) -> dict[str, Any]:
        data = self._data()
        if not data:
            return {}
        return {
            "remaining_capacity_wh": data.get("remaining_capacity_wh"),
            "remaining_energy_wh": data.get("remaining_energy_wh"),
            "pack_temperature_c": data.get("pack_temperature_c"),
            "min_pack_temperature_c": data.get("min_pack_temperature_c"),
            "max_pack_temperature_c": data.get("max_pack_temperature_c"),
            "fet_temperature_c": data.get("fet_temperature_c"),
            "min_fet_temperature_c": data.get("min_fet_temperature_c"),
            "max_fet_temperature_c": data.get("max_fet_temperature_c"),
            "charge_cycle_count_on_bike": data.get("charge_cycle_count_on_bike"),
            "charge_cycle_count_off_bike": data.get("charge_cycle_count_off_bike"),
            "charge_duration_total_min": data.get("charge_duration_total_min"),
            "manufacturing_date": data.get("manufacturing_date"),
            "hw_version": data.get("hw_version"),
            "sw_version": data.get("sw_version"),
        }


class BoschDriveUnitFieldDataSensor(CoordinatorEntity[BoschEBikeCoordinator], SensorEntity):
    """Dealer DiagnosticTool 3 drive-unit field data. eBike System 2 only.

    No Smart System equivalent exists per the Data Act appendix. State is
    the thermal-derating time (how long the motor has ever throttled itself
    due to heat) — its unit is not documented anywhere in the Data Act
    appendix (unlike e.g. chargeDurationTotal, which is explicit about
    minutes), so it is exposed WITHOUT a unit_of_measurement rather than
    guessing one; see diagnosis_field_data.drive_unit_field_data().
    """

    _attr_has_entity_name = True
    _attr_translation_key = "drive_unit_thermal_derating"
    _attr_entity_category = EntityCategory.DIAGNOSTIC
    _attr_icon = "mdi:engine-outline"

    def __init__(
        self,
        coordinator: BoschEBikeCoordinator,
        bike_id: str,
        drive_name: str,
    ) -> None:
        super().__init__(coordinator)
        self._bike_id = bike_id
        self._attr_unique_id = f"{bike_id}_diagnosis_drive_unit"
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, bike_id)},
            name=drive_name,
            manufacturer="Bosch",
            model=drive_name,
        )

    def _data(self) -> dict | None:
        raw = self.coordinator.data.get("drive_unit_field_data", {}).get(self._bike_id)
        return drive_unit_field_data(raw)

    @property
    def native_value(self) -> float | None:
        data = self._data()
        return data.get("thermal_derating_time_raw") if data else None

    @property
    def extra_state_attributes(self) -> dict[str, Any]:
        data = self._data()
        if not data:
            return {}
        return {
            "max_motor_temperature_c": data.get("max_motor_temperature_c"),
            "min_motor_temperature_c": data.get("min_motor_temperature_c"),
            "max_pcb_temperature_c": data.get("max_pcb_temperature_c"),
            "min_pcb_temperature_c": data.get("min_pcb_temperature_c"),
            "hw_version": data.get("hw_version"),
            "sw_version": data.get("sw_version"),
        }


class BoschLifetimeStatSensor(CoordinatorEntity[BoschEBikeCoordinator], SensorEntity):
    """Per-assist-mode lifetime distance/energy from the service book.

    Created one per mode (by API position) at setup time from the newest
    customer report. Resolves its value live from
    coordinator.data["service_records"] via profile_extra.assist_mode_stats,
    index-guarded. The name is translated and keeps the mode through {mode}.
    """

    _attr_has_entity_name = True
    _attr_state_class = SensorStateClass.TOTAL_INCREASING

    def __init__(
        self,
        coordinator: BoschEBikeCoordinator,
        bike_id: str,
        drive_name: str,
        index: int,
        mode_name: str,
        *,
        kind: str,
    ) -> None:
        super().__init__(coordinator)
        self._bike_id = bike_id
        self._index = index
        self._mode_name = mode_name
        self._kind = kind  # "distance" or "energy"
        self._attr_translation_placeholders = {"mode": mode_name}
        if kind == "distance":
            self._field = "distance_km"
            self._attr_translation_key = "lifetime_distance"
            self._attr_unique_id = f"{bike_id}_lifetime_distance_{index}"
            self._attr_device_class = SensorDeviceClass.DISTANCE
            self._attr_native_unit_of_measurement = UnitOfLength.KILOMETERS
            self._attr_icon = "mdi:map-marker-distance"
        else:
            self._field = "energy_wh"
            self._attr_translation_key = "lifetime_energy"
            self._attr_unique_id = f"{bike_id}_lifetime_energy_{index}"
            self._attr_device_class = SensorDeviceClass.ENERGY
            self._attr_native_unit_of_measurement = UnitOfEnergy.WATT_HOUR
            self._attr_icon = "mdi:lightning-bolt"
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, bike_id)},
            name=drive_name,
            manufacturer="Bosch",
            model=drive_name,
        )

    @property
    def native_value(self) -> float | None:
        """Return the lifetime value for this mode by API position."""
        records = self.coordinator.data.get("service_records", {}).get(self._bike_id)
        stats = assist_mode_stats(records)
        if len(stats) <= self._index:
            return None
        return stats[self._index].get(self._field)

    @property
    def extra_state_attributes(self) -> dict[str, Any]:
        """Expose the assist mode this stat belongs to."""
        return {"assist_mode": self._mode_name}


class BoschLastServiceSensor(CoordinatorEntity[BoschEBikeCoordinator], SensorEntity):
    """Last service date / dealer / odometer from the service book.

    Always created per bike; resolves live from
    coordinator.data["service_records"] via profile_extra.last_service. Shows
    unknown / None when no service record exists. The name is translated.
    """

    _attr_has_entity_name = True

    def __init__(
        self,
        coordinator: BoschEBikeCoordinator,
        bike_id: str,
        drive_name: str,
        *,
        kind: str,
    ) -> None:
        super().__init__(coordinator)
        self._bike_id = bike_id
        self._kind = kind  # "date" | "dealer" | "odometer"
        if kind == "date":
            self._attr_translation_key = "last_service_date"
            self._attr_unique_id = f"{bike_id}_last_service_date"
            self._attr_device_class = SensorDeviceClass.TIMESTAMP
            self._attr_icon = "mdi:wrench-clock"
        elif kind == "dealer":
            self._attr_translation_key = "last_service_dealer"
            self._attr_unique_id = f"{bike_id}_last_service_dealer"
            self._attr_entity_category = EntityCategory.DIAGNOSTIC
            self._attr_icon = "mdi:store"
        else:
            self._attr_translation_key = "last_service_odometer"
            self._attr_unique_id = f"{bike_id}_last_service_odometer"
            self._attr_device_class = SensorDeviceClass.DISTANCE
            self._attr_native_unit_of_measurement = UnitOfLength.KILOMETERS
            self._attr_icon = "mdi:counter"
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, bike_id)},
            name=drive_name,
            manufacturer="Bosch",
            model=drive_name,
        )

    def _service(self) -> dict | None:
        records = self.coordinator.data.get("service_records", {}).get(self._bike_id)
        return last_service(records)

    @property
    def native_value(self) -> Any:
        """Return the requested last-service field, or None."""
        service = self._service()
        if service is None:
            return None
        if self._kind == "date":
            return _parse_timestamp(service.get("date"))
        if self._kind == "dealer":
            return service.get("dealer")
        return service.get("odometer_km")


class BoschComponentInventorySensor(CoordinatorEntity[BoschEBikeCoordinator], SensorEntity):
    """Diagnostic component inventory for one bike.

    State: the head-unit product name (kept short). Attributes: the full
    inventory dict (head_unit, remote_control, connect_module, has_abs).
    Reads the live bike from coordinator.data["bikes"] via
    profile_extra.component_inventory. The name is translated.
    """

    _attr_has_entity_name = True
    _attr_entity_category = EntityCategory.DIAGNOSTIC
    _attr_icon = "mdi:format-list-bulleted"

    def __init__(
        self,
        coordinator: BoschEBikeCoordinator,
        bike_id: str,
        drive_name: str,
    ) -> None:
        super().__init__(coordinator)
        self._bike_id = bike_id
        self._attr_translation_key = "components"
        self._attr_unique_id = f"{bike_id}_components"
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, bike_id)},
            name=drive_name,
            manufacturer="Bosch",
            model=drive_name,
        )

    def _inventory(self) -> dict | None:
        for bike in self.coordinator.data.get("bikes", []):
            if bike.get("id") == self._bike_id:
                return component_inventory(bike)
        return None

    @property
    def native_value(self) -> str | None:
        """Return the head-unit product name (kept short)."""
        inv = self._inventory()
        if inv is None:
            return None
        return inv.get("head_unit") or "Unknown"

    @property
    def extra_state_attributes(self) -> dict[str, Any]:
        """Expose the full component inventory."""
        return self._inventory() or {}


class BoschUnassignedActivitiesSensor(CoordinatorEntity[BoschEBikeCoordinator], SensorEntity):
    """Diagnostic: activities the multi-bike attribution could not match.

    Account-level (not bound to a specific bike_id) since an unassigned
    activity has, by definition, no known bike. Only created for multi-bike
    Smart System accounts by async_setup_entry.
    """

    _attr_has_entity_name = True
    _attr_entity_category = EntityCategory.DIAGNOSTIC
    _attr_icon = "mdi:help-rhombus-outline"
    _attr_translation_key = "unassigned_activities"

    def __init__(self, coordinator: BoschEBikeCoordinator, account_device_id: str) -> None:
        super().__init__(coordinator)
        self._attr_unique_id = f"{account_device_id}_unassigned_activities"
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, account_device_id)},
            name="Bosch eBike Account",
            manufacturer="Bosch",
        )

    @property
    def native_value(self) -> int:
        """Return the count of unassigned activities."""
        return len(self.coordinator.data.get("unassigned_activities", []))

    @property
    def extra_state_attributes(self) -> dict[str, Any]:
        """Expose the affected rides (id, date, title), capped for HA's attribute payload.

        native_value above is NEVER capped - only this display list is, so
        the sensor's state always reflects the true count even when there
        are more unassigned rides than fit in the attributes.
        """
        activities = self.coordinator.data.get("unassigned_activities", [])
        return {"activities": activities[:ATTRIBUTE_DISPLAY_LIMIT]}


class BoschMaxAltitudeSensor(CoordinatorEntity[BoschEBikeCoordinator], SensorEntity):
    """Max altitude of this bike's own latest ride.

    Reads coordinator.data["latest_activity_details_by_bike"][bike_id] and
    returns profile_extra.max_altitude(details) in metres. The name is a
    literal one; the translation key only lets a card find the sensor without
    relying on its entity ID, like the other last_ride_* sensors. It has no
    entry in strings.json on purpose, so the name stays as it is.
    """

    _attr_has_entity_name = True
    _attr_translation_key = "last_ride_max_altitude"
    _attr_native_unit_of_measurement = UnitOfLength.METERS
    _attr_state_class = SensorStateClass.MEASUREMENT
    _attr_icon = "mdi:image-filter-hdr"

    def __init__(
        self,
        coordinator: BoschEBikeCoordinator,
        bike_id: str,
        drive_name: str,
    ) -> None:
        super().__init__(coordinator)
        self._bike_id = bike_id
        self._attr_unique_id = f"{bike_id}_last_ride_max_altitude"
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, bike_id)},
            name=drive_name,
            manufacturer="Bosch",
            model=drive_name,
        )

    @property
    def native_value(self) -> float | None:
        """Return the max altitude (m) of this bike's latest ride, or None."""
        details = self.coordinator.data.get("latest_activity_details_by_bike", {}).get(
            self._bike_id
        )
        return max_altitude(details)


class BoschGPSSensor(CoordinatorEntity[BoschEBikeCoordinator], SensorEntity):
    """Sensor for GPS start/end coordinates from activity details."""

    entity_description: BoschBikeSensorDescription
    _attr_has_entity_name = True

    def __init__(
        self,
        coordinator: BoschEBikeCoordinator,
        description: BoschBikeSensorDescription,
        bike_id: str,
        drive_name: str,
    ) -> None:
        super().__init__(coordinator)
        self.entity_description = description
        self._bike_id = bike_id
        self._attr_unique_id = f"{bike_id}_{description.key}"
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, bike_id)},
            name=drive_name,
            manufacturer="Bosch",
            model=drive_name,
        )

    def _get_coordinate(self, index: int) -> dict[str, float] | None:
        """Get coordinate at given index from this bike's own activity details."""
        details = self.coordinator.data.get("latest_activity_details_by_bike", {}).get(
            self._bike_id
        )
        if not details:
            return None

        points = details.get("activityDetails", []) if isinstance(details, dict) else details

        # Filter valid coordinates (non-zero)
        valid = [
            p for p in points
            if isinstance(p, dict)
            and p.get("latitude") is not None
            and p.get("longitude") is not None
            and p["latitude"] != 0
            and p["longitude"] != 0
        ]
        if not valid:
            return None
        point = valid[index]
        return {"latitude": point["latitude"], "longitude": point["longitude"]}

    @property
    def native_value(self) -> str | None:
        """Return formatted coordinate string."""
        is_start = "start" in self.entity_description.key
        coord = self._get_coordinate(0 if is_start else -1)
        if not coord:
            return None
        return f"{coord['latitude']:.6f}, {coord['longitude']:.6f}"

    @property
    def extra_state_attributes(self) -> dict[str, Any] | None:
        """Return lat/lon as separate attributes for use in automations."""
        is_start = "start" in self.entity_description.key
        coord = self._get_coordinate(0 if is_start else -1)
        if not coord:
            return None
        return {
            "latitude": coord["latitude"],
            "longitude": coord["longitude"],
        }


class BoschBatteryConsumptionSensor(CoordinatorEntity[BoschEBikeCoordinator], SensorEntity):
    """Sensor for estimated battery consumption per ride (Wh delta tracking)."""

    entity_description: BoschBikeSensorDescription
    _attr_has_entity_name = True

    def __init__(
        self,
        coordinator: BoschEBikeCoordinator,
        description: BoschBikeSensorDescription,
        bike_id: str,
        drive_name: str,
    ) -> None:
        super().__init__(coordinator)
        self.entity_description = description
        self._bike_id = bike_id
        self._attr_unique_id = f"{bike_id}_{description.key}"
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, bike_id)},
            name=drive_name,
            manufacturer="Bosch",
            model=drive_name,
        )

    def _get_consumption(self) -> dict[str, Any] | None:
        """Get consumption data for this bike's latest activity."""
        activities = _activities_for_bike(self.coordinator.data, self._bike_id)
        activity = activities[0] if activities else None
        if not activity:
            return None
        aid = activity.get("id")
        if not aid:
            return None
        consumption = self.coordinator.data.get("activity_consumption", {})
        return consumption.get(aid)

    @property
    def native_value(self) -> float | None:
        """Return Wh or percentage depending on sensor key."""
        consumption = self._get_consumption()
        if not consumption:
            return None
        if "percent" in self.entity_description.key:
            return consumption.get("percentage")
        return consumption.get("consumed_wh")

    @property
    def extra_state_attributes(self) -> dict[str, Any] | None:
        """Return additional consumption details."""
        consumption = self._get_consumption()
        if not consumption:
            return None
        return {
            "consumed_wh": consumption.get("consumed_wh"),
            "percentage": consumption.get("percentage"),
            "capacity_wh": consumption.get("capacity_wh"),
            "is_exact": consumption.get("is_exact"),
        }


class BoschRangeEstimateSensor(CoordinatorEntity[BoschEBikeCoordinator], SensorEntity):
    """Estimated range at full battery, derived from past consumption.

    Clearly labelled as an estimate: name prefix, disclaimer attribute and
    the underlying numbers (wh_per_km, tours_used, window_km) exposed.
    """

    _attr_has_entity_name = True
    _attr_native_unit_of_measurement = UnitOfLength.KILOMETERS
    _attr_device_class = SensorDeviceClass.DISTANCE
    _attr_state_class = SensorStateClass.MEASUREMENT
    _attr_icon = "mdi:map-marker-distance"
    _attr_translation_key = "estimated_range_full"

    def __init__(
        self,
        coordinator: BoschEBikeCoordinator,
        bike_id: str,
        drive_name: str,
    ) -> None:
        super().__init__(coordinator)
        self._bike_id = bike_id
        self._attr_unique_id = f"{bike_id}_estimated_range_full"
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, bike_id)},
            name=drive_name,
            manufacturer="Bosch",
            model=drive_name,
        )

    def _estimate(self) -> dict[str, Any] | None:
        return (self.coordinator.data.get("range_estimate") or {}).get(self._bike_id)

    @property
    def native_value(self) -> int | None:
        est = self._estimate()
        if not est or not est.get("wh_per_km"):
            return None
        capacity = self.coordinator.battery_capacity_wh(self._bike_id)
        if not capacity:
            return None
        return round(capacity / est["wh_per_km"])

    @property
    def extra_state_attributes(self) -> dict[str, Any] | None:
        est = self._estimate()
        if not est:
            return {"disclaimer": RANGE_DISCLAIMER}
        return {
            "disclaimer": RANGE_DISCLAIMER,
            **range_estimate_attributes(est),
            "battery_capacity_wh": self.coordinator.battery_capacity_wh(self._bike_id),
        }


class BoschCurrentRangeSensor(BoschRangeEstimateSensor):
    """Estimated remaining range from live SoC × capacity ÷ avg consumption.

    Only created when the live SoC sensor (ESPHome bridge) is linked in the
    options. Listens to that entity so the value updates immediately, not
    just on the regular cloud poll.
    """

    _attr_translation_key = "estimated_range_current"

    def __init__(
        self,
        coordinator: BoschEBikeCoordinator,
        bike_id: str,
        drive_name: str,
        soc_entity_id: str,
    ) -> None:
        super().__init__(coordinator, bike_id, drive_name)
        self._attr_unique_id = f"{bike_id}_estimated_range_current"
        self._soc_entity_id = soc_entity_id

    async def async_added_to_hass(self) -> None:
        await super().async_added_to_hass()
        self.async_on_remove(
            async_track_state_change_event(
                self.hass, [self._soc_entity_id], self._on_soc_change
            )
        )

    @callback
    def _on_soc_change(self, event: Event) -> None:
        self.async_write_ha_state()

    def _current_soc(self) -> float | None:
        state = self.hass.states.get(self._soc_entity_id)
        if state is None or state.state in ("unknown", "unavailable"):
            return None
        try:
            soc = float(state.state)
        except ValueError:
            return None
        if not math.isfinite(soc):
            return None
        return max(0.0, min(100.0, soc))

    @property
    def native_value(self) -> int | None:
        full = super().native_value
        if full is None:
            return None
        soc = self._current_soc()
        if soc is None:
            return None
        return round(full * soc / 100.0)

    @property
    def extra_state_attributes(self) -> dict[str, Any] | None:
        attrs = dict(super().extra_state_attributes or {})
        attrs["soc_source"] = self._soc_entity_id
        attrs["current_soc"] = self._current_soc()
        return attrs


class BoschChargeSessionSensor(RestoreEntity, SensorEntity):
    """Summary of the last completed charge, derived from the live SoC sensor.

    The Bosch cloud has no notion of charging at all - it reports the SoC as
    of the last sync and nothing else. The ESPHome LDI bridge does provide a
    live SoC, and that is enough to reconstruct when a charge started, how
    long it took and how much energy went in. See charge_session.py for the
    state machine and for why a dropout of the bridge (issue #68) never ends
    a session.

    A pure reader: ChargeSessionMonitor owns the subscription and feeds the
    tracker, so disabling this entity does not stop charges from being
    counted. Deliberately not a CoordinatorEntity either - nothing here comes
    from the cloud, and a failed poll must not blank the summary. An
    unavailable entity restores with no attributes, so a cloud outage that
    happened to span a restart would destroy it outright.

    Only created when a live SoC entity is configured for this bike. Works
    for eBike System 2 as well: nothing here touches cloud-only data.
    """

    _attr_has_entity_name = True
    _attr_should_poll = False
    _attr_translation_key = "last_charge_energy"
    _attr_native_unit_of_measurement = UnitOfEnergy.WATT_HOUR
    _attr_state_class = SensorStateClass.MEASUREMENT
    _attr_icon = "mdi:battery-charging"
    _attr_suggested_display_precision = 0

    def __init__(
        self, bike_id: str, drive_name: str, monitor: ChargeSessionMonitor
    ) -> None:
        self._monitor = monitor
        self._attr_unique_id = f"{bike_id}_last_charge_energy"
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, bike_id)},
            name=drive_name,
            manufacturer="Bosch",
            model=drive_name,
        )

    async def async_added_to_hass(self) -> None:
        await super().async_added_to_hass()

        # Bring back the last completed charge, so a restart does not blank
        # out last night's summary. A charge that was still running is not
        # part of this: ChargeSessionMonitor.async_restore picks that up
        # from its own store. Read from the ATTRIBUTES, which Home Assistant
        # stores verbatim; the state string would be unit-converted (see
        # BoschChargedEnergySensor).
        last_state = await self.async_get_last_state()
        if last_state is not None:
            restored = {
                k: v for k, v in last_state.attributes.items()
                if k in CHARGE_SUMMARY_KEYS
            }
            # Gated on soc_delta rather than on the entity state, because a
            # perfectly good summary can have a null state: energy_wh is
            # None when no battery capacity is known, and the percentages
            # are still worth keeping in that case.
            if "soc_delta" in restored:
                self._monitor.tracker.restore_summary(restored)

        self.async_on_remove(self._monitor.add_listener(self.async_write_ha_state))

    @property
    def native_value(self) -> float | None:
        summary = self._monitor.tracker.summary
        return summary.get("energy_wh") if summary else None

    @property
    def extra_state_attributes(self) -> dict[str, Any] | None:
        summary = self._monitor.tracker.summary
        attrs: dict[str, Any] = {
            "soc_source": self._monitor.soc_entity_id,
            "in_progress": self._monitor.tracker.in_progress,
        }
        if summary:
            attrs.update(summary)
            attrs["started_at"] = iso_or_none(summary.get("started_at"))
            attrs["ended_at"] = iso_or_none(summary.get("ended_at"))
        return attrs


class BoschChargedEnergySensor(RestoreSensor):
    """Running total of energy put into this bike's battery, for the Energy Dashboard.

    Home Assistant's Energy Dashboard can only take a monotonically
    increasing meter, which the existing rolling 7/30/365-day sensors are
    not, so it needs an entity of its own. The value is the sum of every
    charge session the shared tracker has published (see charge_session.py).

    IMPORTANT, and stated the same way in the README: this is energy that
    went INTO THE BATTERY, derived from the rise in state of charge and the
    configured capacity. It is not energy drawn from the wall. A charger
    loses roughly 10 to 15 percent, so the electricity actually paid for is
    higher than what this reports. Anyone with a measuring smart plug on the
    charger should put that plug into the Energy Dashboard instead, since it
    measures the thing being billed.

    RestoreSensor rather than RestoreEntity, and that distinction is
    load-bearing rather than cosmetic. SensorDeviceClass.ENERGY is in Home
    Assistant's UNIT_CONVERTERS, so the entity gets a unit picker and a user
    who switches it to kWh (the natural unit in the Energy Dashboard this
    very sensor is meant for) makes the persisted STATE STRING kWh. Reading
    that back as Wh would divide the meter by 1000 on every restart, and each
    collapse books a bogus reset on a TOTAL_INCREASING series.
    async_get_last_sensor_data() returns the NATIVE value together with the
    native unit, which is immune to that.
    """

    _attr_has_entity_name = True
    _attr_should_poll = False
    _attr_translation_key = "total_charged_energy"
    _attr_native_unit_of_measurement = UnitOfEnergy.WATT_HOUR
    _attr_device_class = SensorDeviceClass.ENERGY
    _attr_state_class = SensorStateClass.TOTAL_INCREASING
    _attr_icon = "mdi:transmission-tower-export"
    _attr_suggested_display_precision = 0

    def __init__(
        self, bike_id: str, drive_name: str, monitor: ChargeSessionMonitor
    ) -> None:
        self._monitor = monitor
        self._attr_unique_id = f"{bike_id}_total_charged_energy"
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, bike_id)},
            name=drive_name,
            manufacturer="Bosch",
            model=drive_name,
        )

    async def async_added_to_hass(self) -> None:
        await super().async_added_to_hass()

        # Resume the meter where it left off. Starting from zero would look
        # like a meter reset and silently drop everything charged so far out
        # of the Energy Dashboard's running cost.
        stored = await self.async_get_last_sensor_data()
        if stored is not None:
            unit = stored.native_unit_of_measurement
            # Only adopt a value stored in the unit this sensor natively
            # reports. Anything else is a shape this code has never written,
            # and guessing at it risks a meter that is wrong by a factor of
            # a thousand - far worse than one that restarts from zero.
            if unit in (None, UnitOfEnergy.WATT_HOUR):
                self._monitor.tracker.restore_total_energy(stored.native_value)
            else:
                _LOGGER.warning(
                    "Bosch eBike: ignoring a restored charge total in %s, "
                    "expected %s; the meter restarts from its current value",
                    unit,
                    UnitOfEnergy.WATT_HOUR,
                )

        self.async_on_remove(self._monitor.add_listener(self.async_write_ha_state))

    @property
    def native_value(self) -> float:
        return self._monitor.tracker.total_energy_wh

    @property
    def extra_state_attributes(self) -> dict[str, Any]:
        return {
            "soc_source": self._monitor.soc_entity_id,
            # Spelled out on the entity as well as in the README, because
            # this is the number people will read as their charging cost.
            "measures": "energy into the battery, not from the wall socket",
        }


class _BoschChargeTimeSensorBase(SensorEntity):
    """Shared plumbing for the four charge-time-estimate sensors.

    Same "pure reader" situation as BoschChargeSessionSensor and
    BoschChargedEnergySensor: nothing here comes from the cloud, so this is
    deliberately not a CoordinatorEntity. Unlike those two, though, the
    number shown here changes on every SoC sample, not just when a session
    completes - so on top of monitor.add_listener() (which is how this
    learns that a charge stopped: check_timeout() closes a session from an
    idle timer inside ChargeSessionMonitor, with no new SoC sample to hang a
    state-changed event off of - see charge_monitor.py) this also tracks the
    SoC entity directly, the same way BoschCurrentRangeSensor does, so the
    estimate keeps counting down while a charge is in progress.

    Also unlike those two, this needs the coordinator itself, to read
    charge_history() and feed it to charge_rate_estimate.py on every read.
    """

    _attr_has_entity_name = True
    _attr_should_poll = False

    # Milestone this instance projects to - set by each leaf subclass.
    _target_soc: float

    def __init__(
        self,
        bike_id: str,
        drive_name: str,
        monitor: ChargeSessionMonitor,
        coordinator: BoschEBikeCoordinator,
    ) -> None:
        self._bike_id = bike_id
        self._monitor = monitor
        self._coordinator = coordinator
        # Each leaf subclass sets _attr_translation_key as a class
        # attribute, so it is already there to read at construction time -
        # reusing it here means the id can't drift from the translation key.
        self._attr_unique_id = f"{bike_id}_{self._attr_translation_key}"
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, bike_id)},
            name=drive_name,
            manufacturer="Bosch",
            model=drive_name,
        )

    async def async_added_to_hass(self) -> None:
        await super().async_added_to_hass()
        self.async_on_remove(
            async_track_state_change_event(
                self.hass, [self._monitor.soc_entity_id], self._on_soc_change
            )
        )
        self.async_on_remove(self._monitor.add_listener(self.async_write_ha_state))

    @callback
    def _on_soc_change(self, event: Event) -> None:
        self.async_write_ha_state()

    def _current_soc(self) -> float | None:
        state = self.hass.states.get(self._monitor.soc_entity_id)
        if state is None or state.state in ("unknown", "unavailable"):
            return None
        try:
            soc = float(state.state)
        except ValueError:
            return None
        if not math.isfinite(soc):
            return None
        return max(0.0, min(100.0, soc))

    def _minutes_remaining(self) -> float | None:
        """Minutes from the live current SoC to this sensor's target, or None.

        None while not charging, while the live SoC cannot be read, or
        (passed through unchanged) whenever estimate_time_to_target()
        itself returns None - target already behind current_soc, or not
        enough charge history yet to trust a rate for the phase(s) needed.
        """
        if not self._monitor.tracker.in_progress:
            return None
        current_soc = self._current_soc()
        if current_soc is None:
            return None
        history = self._coordinator.charge_history(self._bike_id)
        rates = compute_two_phase_rates(history)
        return estimate_time_to_target(current_soc, self._target_soc, rates)

    @property
    def extra_state_attributes(self) -> dict[str, Any]:
        return {
            "soc_source": self._monitor.soc_entity_id,
            "current_soc": self._current_soc(),
            "in_progress": self._monitor.tracker.in_progress,
        }


class BoschTimeRemaining80Sensor(_BoschChargeTimeSensorBase):
    """Estimated minutes from the live current SoC to PHASE_BOUNDARY_PCT (80%).

    Built from this bike's own charge history via charge_rate_estimate.py -
    see that module for the two-phase rate model and its "not enough data
    yet" gates. Unavailable while not charging.
    """

    _attr_translation_key = "time_remaining_80"
    _attr_native_unit_of_measurement = UnitOfTime.MINUTES
    _attr_device_class = SensorDeviceClass.DURATION
    _attr_state_class = SensorStateClass.MEASUREMENT
    _attr_suggested_display_precision = 0
    _attr_icon = "mdi:battery-clock"
    _target_soc = PHASE_BOUNDARY_PCT

    @property
    def native_value(self) -> int | None:
        minutes = self._minutes_remaining()
        return round(minutes) if minutes is not None else None


class BoschTimeRemaining100Sensor(_BoschChargeTimeSensorBase):
    """Estimated minutes from the live current SoC to 100%.

    Spans both charge phases when current SoC is still below
    PHASE_BOUNDARY_PCT, so it needs history for both to be trusted - see
    estimate_time_to_target() in charge_rate_estimate.py.
    """

    _attr_translation_key = "time_remaining_100"
    _attr_native_unit_of_measurement = UnitOfTime.MINUTES
    _attr_device_class = SensorDeviceClass.DURATION
    _attr_state_class = SensorStateClass.MEASUREMENT
    _attr_suggested_display_precision = 0
    _attr_icon = "mdi:battery-clock"
    _target_soc = 100.0

    @property
    def native_value(self) -> int | None:
        minutes = self._minutes_remaining()
        return round(minutes) if minutes is not None else None


class BoschEstimatedReady80Sensor(_BoschChargeTimeSensorBase):
    """Wall-clock timestamp this bike is projected to reach PHASE_BOUNDARY_PCT (80%).

    Same underlying estimate as BoschTimeRemaining80Sensor, projected onto
    "now" instead of shown as a duration - some dashboards read better as a
    clock time than a countdown.
    """

    _attr_translation_key = "estimated_ready_80"
    _attr_device_class = SensorDeviceClass.TIMESTAMP
    _attr_icon = "mdi:battery-clock-outline"
    _target_soc = PHASE_BOUNDARY_PCT

    @property
    def native_value(self) -> datetime | None:
        minutes = self._minutes_remaining()
        if minutes is None:
            return None
        return dt_util.utcnow() + timedelta(minutes=minutes)


class BoschEstimatedReady100Sensor(_BoschChargeTimeSensorBase):
    """Wall-clock timestamp this bike is projected to reach 100%.

    Same underlying estimate as BoschTimeRemaining100Sensor, projected onto
    "now" instead of shown as a duration.
    """

    _attr_translation_key = "estimated_ready_100"
    _attr_device_class = SensorDeviceClass.TIMESTAMP
    _attr_icon = "mdi:battery-clock-outline"
    _target_soc = 100.0

    @property
    def native_value(self) -> datetime | None:
        minutes = self._minutes_remaining()
        if minutes is None:
            return None
        return dt_util.utcnow() + timedelta(minutes=minutes)


# (window_key, translation_key, unique_id_suffix)
ENERGY_WINDOW_DEFS: tuple[tuple[str, str], ...] = (
    ("7d", "energy_charged_7d"),
    ("30d", "energy_charged_30d"),
    ("365d", "energy_charged_365d"),
)


class BoschEnergyWindowSensor(CoordinatorEntity[BoschEBikeCoordinator], SensorEntity):
    """Charging energy (Wh) this bike consumed in a rolling time window.

    Feeds the dashboard card's optional charging-cost summary (price is
    applied card-side, same pattern as the existing CO2/fuel-cost
    comparison). Reads coordinator.data["energy_window"][bike_id], computed
    once per poll from data already in memory (see energy_cost.py).
    """

    _attr_has_entity_name = True
    _attr_native_unit_of_measurement = UnitOfEnergy.WATT_HOUR
    _attr_device_class = SensorDeviceClass.ENERGY
    _attr_icon = "mdi:lightning-bolt"
    _attr_suggested_display_precision = 0

    def __init__(
        self,
        coordinator: BoschEBikeCoordinator,
        bike_id: str,
        drive_name: str,
        window_key: str,
        translation_key: str,
    ) -> None:
        super().__init__(coordinator)
        self._bike_id = bike_id
        self._window_key = window_key
        self._attr_translation_key = translation_key
        self._attr_unique_id = f"{bike_id}_{translation_key}"
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, bike_id)},
            name=drive_name,
            manufacturer="Bosch",
            model=drive_name,
        )

    @property
    def native_value(self) -> float | None:
        """Wh charged by this bike within the window, or None if no data."""
        window = (self.coordinator.data.get("energy_window") or {}).get(self._bike_id)
        if not window:
            return None
        return window.get(self._window_key)


class BoschServiceDueSensor(CoordinatorEntity[BoschEBikeCoordinator], SensorEntity):
    """Days or kilometres remaining until the next Bosch service is due."""

    _attr_has_entity_name = True

    def __init__(
        self,
        coordinator: BoschEBikeCoordinator,
        bike_id: str,
        drive_name: str,
        kind: str,
    ) -> None:
        super().__init__(coordinator)
        self._bike_id = bike_id
        self._kind = kind  # "days" or "km"
        if kind == "days":
            self._attr_translation_key = "service_due_in_days"
            self._attr_native_unit_of_measurement = "d"
            self._attr_icon = "mdi:calendar-clock"
        else:
            self._attr_translation_key = "service_due_in_km"
            self._attr_native_unit_of_measurement = "km"
            self._attr_icon = "mdi:road"
        self._attr_unique_id = f"{bike_id}_service_due_in_{kind}"
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, bike_id)},
            name=drive_name,
            manufacturer="Bosch",
            model=drive_name,
        )

    def _bike(self) -> dict | None:
        for bike in (self.coordinator.data.get("bikes", []) if self.coordinator.data else []):
            if bike.get("id") == self._bike_id:
                return bike
        return None

    @property
    def native_value(self):
        bike = self._bike()
        if not bike:
            return None
        bosch_service = bike.get("serviceDue") or {}
        if self._kind == "days":
            from datetime import timezone as _tz
            from homeassistant.util import dt as _dt
            # Override first, Bosch as fallback
            date = self.coordinator.get_service_due_date(self._bike_id) or bosch_service.get("date")
            if not date:
                return None
            try:
                due = _dt.parse_datetime(date) or _dt.parse_datetime(date + "T00:00:00")
            except (TypeError, ValueError):
                return None
            if not due:
                return None
            if due.tzinfo is None:
                due = due.replace(tzinfo=_tz.utc)
            return round((due - _dt.utcnow()).total_seconds() / 86400, 1)
        # km
        ov_km = self.coordinator.get_service_due_km(self._bike_id)
        if ov_km is not None:
            service_odo = float(ov_km) * 1000.0
        else:
            service_odo = bosch_service.get("odometer")
            if not isinstance(service_odo, (int, float)):
                return None
        current_odo = self.coordinator._bike_current_odometer(bike)
        if current_odo is None:
            return None
        return round((float(service_odo) - current_odo) / 1000, 1)


class BoschMaintenanceOverviewSensor(CoordinatorEntity[BoschEBikeCoordinator], SensorEntity):
    """Aggregated overview of custom maintenance items for one bike.

    State: number of items needing attention (due_soon or overdue).
    Attributes: full list of items with their remaining km / days.
    """

    _attr_has_entity_name = True
    _attr_translation_key = "maintenance_overview"
    _attr_icon = "mdi:tools"

    def __init__(
        self,
        coordinator: BoschEBikeCoordinator,
        bike_id: str,
        drive_name: str,
    ) -> None:
        super().__init__(coordinator)
        self._bike_id = bike_id
        self._attr_unique_id = f"{bike_id}_maintenance_overview"
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, bike_id)},
            name=drive_name,
            manufacturer="Bosch",
            model=drive_name,
        )

    def _items(self) -> list[dict]:
        return (self.coordinator._maintenance.get(self._bike_id) or {}).get("items", [])

    @property
    def native_value(self) -> int:
        from .const import SERVICE_WARN_DAYS, SERVICE_WARN_KM
        count = 0
        for item in self._items():
            rk = item.get("_remaining_km")
            rd = item.get("_remaining_days")
            if (rk is not None and rk <= SERVICE_WARN_KM) or (rd is not None and rd <= SERVICE_WARN_DAYS):
                count += 1
        return count

    @property
    def extra_state_attributes(self) -> dict[str, Any]:
        return {
            "items": [
                {
                    "id": item.get("id"),
                    "name": item.get("name"),
                    "interval_km": item.get("interval_km"),
                    "interval_days": item.get("interval_days"),
                    "remaining_km": item.get("_remaining_km"),
                    "remaining_days": item.get("_remaining_days"),
                    "last_done_at": item.get("last_done_at"),
                }
                for item in self._items()
            ],
            "bike_id": self._bike_id,
        }
