"""The experimental "Live ..." entities fed by the EBikeData webhook.

Created per bike of a Smart System entry while the option "Receive live data
from EBikeData" is on (see live_hub.py). They hang on the bike's existing
device and go through shared_bike.scope_for_entry like every other entity.

Availability: the values are unavailable after 10 minutes without a message
or after "disconnected"; Live status and Last update stay available. No
RestoreEntity: after a restart the values are unavailable until new data
arrives.

The optional "History ..." sensors (option "live_history") mirror the values
with the time they were measured, including values the app delivers later.
They are written with hass.states.async_set(..., timestamp=...), carry no
state class (so no long-term statistics are built from late values) and are
meant for charts, not for automations.
"""
from __future__ import annotations

from datetime import datetime
from typing import Any

from homeassistant.components.device_tracker import SourceType, TrackerEntity
from homeassistant.components.sensor import (
    SensorDeviceClass,
    SensorEntity,
    SensorStateClass,
)
from homeassistant.const import (
    PERCENTAGE,
    STATE_UNAVAILABLE,
    EntityCategory,
    UnitOfEnergy,
    UnitOfLength,
    UnitOfPower,
    UnitOfSpeed,
    UnitOfTemperature,
)
from homeassistant.core import callback
from homeassistant.helpers.device_registry import DeviceInfo
from homeassistant.helpers.dispatcher import async_dispatcher_connect

from .const import DOMAIN
from .live_hub import LiveHub, signal_for
from .live_webhook import (
    HISTORY_FIELDS,
    LIVE_FIELDS,
    LIVE_LAST_UPDATE_KEY,
    LIVE_LOCATION_KEY,
    LIVE_STATUS_KEY,
    STATUSES,
    LiveField,
    effective_status,
    field_value,
    values_available,
)

# key -> (unit, device class, state class, icon)
_SENSOR_META: dict[str, tuple[Any, Any, Any, str | None]] = {
    "live_battery_percent": (PERCENTAGE, SensorDeviceClass.BATTERY, SensorStateClass.MEASUREMENT, None),
    "live_remaining_energy": (UnitOfEnergy.WATT_HOUR, SensorDeviceClass.ENERGY_STORAGE, SensorStateClass.MEASUREMENT, None),
    "live_battery_temperature": (UnitOfTemperature.CELSIUS, SensorDeviceClass.TEMPERATURE, SensorStateClass.MEASUREMENT, None),
    "live_speed": (UnitOfSpeed.KILOMETERS_PER_HOUR, SensorDeviceClass.SPEED, SensorStateClass.MEASUREMENT, None),
    "live_assist_mode": (None, None, None, "mdi:speedometer"),
    "live_rider_power": (UnitOfPower.WATT, SensorDeviceClass.POWER, SensorStateClass.MEASUREMENT, "mdi:human"),
    "live_motor_power": (UnitOfPower.WATT, SensorDeviceClass.POWER, SensorStateClass.MEASUREMENT, "mdi:engine"),
    "live_cadence": ("rpm", None, SensorStateClass.MEASUREMENT, "mdi:rotate-right"),
    "live_odometer": (UnitOfLength.KILOMETERS, SensorDeviceClass.DISTANCE, SensorStateClass.TOTAL_INCREASING, "mdi:counter"),
    "live_rider_share": (PERCENTAGE, None, SensorStateClass.MEASUREMENT, "mdi:account-percent"),
    "live_slope": (PERCENTAGE, None, SensorStateClass.MEASUREMENT, "mdi:slope-uphill"),
}

def _device_info(bike_id: str, drive_name: str) -> DeviceInfo:
    return DeviceInfo(
        identifiers={(DOMAIN, bike_id)},
        name=drive_name,
        manufacturer="Bosch",
        model=drive_name,
    )


def build_live_sensors(hub: LiveHub, bikes: list[dict]) -> list[SensorEntity]:
    """All "Live ..." sensors for the bikes of the entry."""
    entities: list[SensorEntity] = []
    for bike in bikes:
        bike_id = bike.get("id")
        if not bike_id:
            continue
        drive_name = (bike.get("driveUnit") or {}).get("productName") or "eBike"
        for live in LIVE_FIELDS:
            entities.append(LiveValueSensor(hub, bike_id, drive_name, live))
        entities.append(LiveStatusSensor(hub, bike_id, drive_name))
        entities.append(LiveLastUpdateSensor(hub, bike_id, drive_name))
    return entities


def build_history_sensors(hub: LiveHub, bikes: list[dict]) -> list[SensorEntity]:
    """All "History ..." sensors for the bikes of the entry."""
    entities: list[SensorEntity] = []
    for bike in bikes:
        bike_id = bike.get("id")
        if not bike_id:
            continue
        drive_name = (bike.get("driveUnit") or {}).get("productName") or "eBike"
        for field in HISTORY_FIELDS:
            entities.append(HistoryValueSensor(hub, bike_id, drive_name, field))
    return entities


class HistoryValueSensor(SensorEntity):
    """One live value with the time it was measured (History speed, ...).

    The hub writes every state itself, with that time. The entity only keeps
    the last value, so a write by Home Assistant (after a rename, say) gives
    the same state and adds nothing to the history.
    """

    _attr_has_entity_name = True
    _attr_should_poll = False
    _attr_available = False
    _attr_entity_category = EntityCategory.DIAGNOSTIC

    def __init__(self, hub: LiveHub, bike_id: str, drive_name: str, field: LiveField) -> None:
        self._hub = hub
        self._bike_id = bike_id
        self._key = field.key
        self._attr_unique_id = f"{bike_id}_{field.key}"
        self._attr_translation_key = field.key
        self._attr_device_info = _device_info(bike_id, drive_name)
        unit, device_class, _state_class, icon = _SENSOR_META[
            "live_" + field.key[len("history_"):]
        ]
        self._attr_native_unit_of_measurement = unit
        self._attr_device_class = device_class
        if icon:
            self._attr_icon = icon

    async def async_added_to_hass(self) -> None:
        await super().async_added_to_hass()
        self._hub.history_entities[(self._bike_id, self._key)] = self

    async def async_will_remove_from_hass(self) -> None:
        if self._hub.history_entities.get((self._bike_id, self._key)) is self:
            del self._hub.history_entities[(self._bike_id, self._key)]
        await super().async_will_remove_from_hass()

    @callback
    def async_set_history(self, value: Any, when: datetime, force: bool = False) -> None:
        """Write one state with its own time. value None: unavailable."""
        current = self.hass.states.get(self.entity_id)
        if current is None:
            return
        self._attr_native_value = value
        self._attr_available = value is not None
        if value is None:
            state = STATE_UNAVAILABLE
        else:
            # The same text Home Assistant would write for this value (unit
            # conversion, rounding), so a write of its own changes nothing.
            stringify = getattr(self, "_stringify_state", None)
            state = stringify(True) if stringify else str(self.state)
        self.hass.states.async_set(
            self.entity_id,
            state,
            dict(current.attributes),
            force_update=force,
            timestamp=when.timestamp(),
        )


class _LiveEntity:
    """Shared part: push updates from the hub, no polling."""

    _attr_has_entity_name = True
    _attr_should_poll = False

    def _live_init(self, hub: LiveHub, bike_id: str, drive_name: str, key: str) -> None:
        self._hub = hub
        self._bike_id = bike_id
        self._attr_unique_id = f"{bike_id}_{key}"
        self._attr_translation_key = key
        self._attr_device_info = _device_info(bike_id, drive_name)

    async def async_added_to_hass(self) -> None:
        await super().async_added_to_hass()  # type: ignore[misc]
        self.async_on_remove(  # type: ignore[attr-defined]
            async_dispatcher_connect(
                self.hass,  # type: ignore[attr-defined]
                signal_for(self._hub.entry.entry_id, self._bike_id),
                self._handle_live_update,
            )
        )

    @callback
    def _handle_live_update(self) -> None:
        self.async_write_ha_state()  # type: ignore[attr-defined]

    def _values_available(self) -> bool:
        state = self._hub.state(self._bike_id)
        return values_available(state.status, state.expired)


class LiveValueSensor(_LiveEntity, SensorEntity):
    """One value of the current sample (Live battery level, Live speed, ...)."""

    def __init__(self, hub: LiveHub, bike_id: str, drive_name: str, live: LiveField) -> None:
        self._live_init(hub, bike_id, drive_name, live.key)
        self._live = live
        unit, device_class, state_class, icon = _SENSOR_META[live.key]
        self._attr_native_unit_of_measurement = unit
        self._attr_device_class = device_class
        self._attr_state_class = state_class
        if icon:
            self._attr_icon = icon

    @property
    def available(self) -> bool:
        return self._values_available()

    @property
    def native_value(self) -> Any:
        return field_value(self._hub.state(self._bike_id).sample, self._live)

    @property
    def extra_state_attributes(self) -> dict[str, Any] | None:
        if self._live.key != "live_assist_mode":
            return None
        sample = self._hub.state(self._bike_id).sample or {}
        return {"assist_level": sample.get("assist_level")}


class LiveStatusSensor(_LiveEntity, SensorEntity):
    """active / silent / disconnected, as the app reports it."""

    _attr_device_class = SensorDeviceClass.ENUM
    _attr_options = list(STATUSES)
    _attr_icon = "mdi:bluetooth-connect"

    def __init__(self, hub: LiveHub, bike_id: str, drive_name: str) -> None:
        self._live_init(hub, bike_id, drive_name, LIVE_STATUS_KEY)

    @property
    def native_value(self) -> str | None:
        state = self._hub.state(self._bike_id)
        return effective_status(state.status, state.expired)

    @property
    def extra_state_attributes(self) -> dict[str, Any]:
        state = self._hub.state(self._bike_id)
        return {
            "experimental": True,
            "source": "EBikeData",
            "app_version": state.app_version,
        }


class LiveLastUpdateSensor(_LiveEntity, SensorEntity):
    """When Home Assistant last received a message for this bike."""

    _attr_device_class = SensorDeviceClass.TIMESTAMP
    _attr_icon = "mdi:clock-check-outline"

    def __init__(self, hub: LiveHub, bike_id: str, drive_name: str) -> None:
        self._live_init(hub, bike_id, drive_name, LIVE_LAST_UPDATE_KEY)

    @property
    def native_value(self):
        return self._hub.state(self._bike_id).last_received

    @property
    def extra_state_attributes(self) -> dict[str, Any]:
        state = self._hub.state(self._bike_id)
        return {
            "sent_at": state.sent_at.isoformat() if state.sent_at else None,
            "sample_time": state.sample_time.isoformat() if state.sample_time else None,
        }


class LiveLocationTracker(_LiveEntity, TrackerEntity):
    """Live location, only once the app ever sent one (opt-in in the app)."""

    _attr_icon = "mdi:bike-fast"

    def __init__(self, hub: LiveHub, bike_id: str, drive_name: str) -> None:
        self._live_init(hub, bike_id, drive_name, LIVE_LOCATION_KEY)

    @property
    def available(self) -> bool:
        return self._values_available()

    @property
    def source_type(self) -> SourceType:
        return SourceType.GPS

    @property
    def latitude(self) -> float | None:
        loc = self._hub.state(self._bike_id).location
        return loc["lat"] if loc else None

    @property
    def longitude(self) -> float | None:
        loc = self._hub.state(self._bike_id).location
        return loc["lon"] if loc else None

    @property
    def location_accuracy(self) -> float:
        loc = self._hub.state(self._bike_id).location or {}
        return loc.get("accuracy_m") or 0
