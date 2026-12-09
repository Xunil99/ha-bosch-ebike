"""Device tracker platform for Bosch eBike.

One per-bike tracker exposing the bike's last known theft location. This is
the only location the Bosch Data Act API provides: it appears solely when a
theft has been reported (with a location) for the bike.

Like the per-bike binary sensors in ``binary_sensor.py`` this consumes the
pure parser ``profile_extra.theft_status`` so the parsing logic stays
unit-testable without a Home Assistant runtime, takes its name from the
translation files (``has_entity_name=True``) and attaches to the bike's device.
"""

from __future__ import annotations

from typing import Any

from homeassistant.components.device_tracker import SourceType, TrackerEntity
from homeassistant.config_entries import ConfigEntry
from homeassistant.core import HomeAssistant
from homeassistant.helpers.device_registry import DeviceInfo
from homeassistant.helpers.entity_platform import AddEntitiesCallback
from homeassistant.helpers.update_coordinator import CoordinatorEntity

from .const import DOMAIN
from .coordinator import BoschEBikeCoordinator
from .shared_bike import scope_for_entry
from .profile_extra import theft_status


async def async_setup_entry(
    hass: HomeAssistant,
    entry: ConfigEntry,
    async_add_entities: AddEntitiesCallback,
) -> None:
    """Create the per-bike last-known-location tracker from a config entry."""
    coordinator: BoschEBikeCoordinator = hass.data[DOMAIN][entry.entry_id]
    # COBI has no bike: no GPS, battery, odometer, bike pass or service book.
    if coordinator.is_cobi:
        return

    # The only location Bosch provides is the theft location from the bike
    # pass, which eBike System 2 does not expose. Skip the tracker for BES2.
    if coordinator.is_bes2:
        return

    entities: list[TrackerEntity] = []
    for bike in coordinator.data.get("bikes", []):
        bike_id = bike.get("id")
        if not bike_id:
            continue
        drive = bike.get("driveUnit") or {}
        drive_name = drive.get("productName") or "eBike"
        entities.append(BoschLastKnownLocationTracker(coordinator, bike_id, drive_name))

    async_add_entities(scope_for_entry(hass, entry, entities))

    if coordinator.live_hub is not None:
        _setup_live_location(hass, entry, coordinator, async_add_entities)


def _setup_live_location(
    hass: HomeAssistant,
    entry: ConfigEntry,
    coordinator: BoschEBikeCoordinator,
    async_add_entities: AddEntitiesCallback,
) -> None:
    """The EBikeData "Live location" tracker of each bike.

    Only created once a location arrived (the app sends one only when the
    user switched it on there). A tracker that exists in the entity registry
    from an earlier location is created again right away, so it does not
    show as orphaned after a restart.
    """
    from homeassistant.helpers import entity_registry as er

    from .live_entities import LiveLocationTracker
    from .live_webhook import LIVE_LOCATION_KEY

    hub = coordinator.live_hub
    names = {
        bike["id"]: (bike.get("driveUnit") or {}).get("productName") or "eBike"
        for bike in coordinator.data.get("bikes", [])
        if bike.get("id")
    }

    def _add(bike_id: str) -> None:
        if bike_id in hub.trackers or bike_id not in names:
            return
        hub.trackers.add(bike_id)
        async_add_entities(
            scope_for_entry(
                hass, entry, [LiveLocationTracker(hub, bike_id, names[bike_id])]
            )
        )

    registered = {
        e.unique_id
        for e in er.async_entries_for_config_entry(er.async_get(hass), entry.entry_id)
        if e.domain == "device_tracker"
    }
    for bike_id in names:
        suffix = f"{bike_id}_{LIVE_LOCATION_KEY}"
        if suffix in registered or f"{entry.entry_id}_{suffix}" in registered:
            _add(bike_id)
    hub.add_location_tracker = _add


class BoschLastKnownLocationTracker(
    CoordinatorEntity[BoschEBikeCoordinator], TrackerEntity
):
    """The bike's last known theft location (from the bike pass).

    Latitude/longitude are present only when a theft with a location has been
    reported; otherwise both are None (the entity has no fix). Every property
    is None-safe: when there is no bike-pass data or no location, nothing is
    raised and the tracker simply reports no coordinates.
    """

    _attr_has_entity_name = True
    _attr_translation_key = "last_known_location"
    _attr_icon = "mdi:map-marker-alert"

    def __init__(
        self,
        coordinator: BoschEBikeCoordinator,
        bike_id: str,
        drive_name: str,
    ) -> None:
        super().__init__(coordinator)
        self._bike_id = bike_id
        self._attr_unique_id = f"{bike_id}_last_known_location"
        self._attr_device_info = DeviceInfo(
            identifiers={(DOMAIN, bike_id)},
            name=drive_name,
            manufacturer="Bosch",
            model=drive_name,
        )

    def _theft(self) -> dict | None:
        """Resolve theft state for this bike, or None when unknown."""
        bike_pass = self.coordinator.data.get("bike_pass", {}).get(self._bike_id)
        return theft_status(bike_pass)

    @property
    def source_type(self) -> SourceType:
        """This tracker reports a GPS-style latitude/longitude fix."""
        return SourceType.GPS

    @property
    def latitude(self) -> float | None:
        """Last known theft latitude, or None when no location is known."""
        ts = self._theft()
        return ts["latitude"] if ts and ts.get("latitude") is not None else None

    @property
    def longitude(self) -> float | None:
        """Last known theft longitude, or None when no location is known."""
        ts = self._theft()
        return ts["longitude"] if ts and ts.get("longitude") is not None else None

    @property
    def extra_state_attributes(self) -> dict[str, Any] | None:
        """Expose address/time only when an actual location exists."""
        ts = self._theft()
        if not ts or ts.get("latitude") is None:
            return None
        return {
            "address": ts.get("address"),
            "detected_at": ts.get("detected_at"),
            "since": ts.get("since"),
        }
