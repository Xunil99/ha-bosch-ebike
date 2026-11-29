"""Live data from the iPhone app EBikeData, received over a webhook.

EBikeData reads the bike over Bluetooth while a ride is going on and posts the
current values to a webhook of this integration (experimental, off by
default, switched on in the options). This module holds the pure part: the
payload parser, the mapping onto the "Live ..." sensors and the choice of the
bike a payload belongs to. No Home Assistant imports, so it stays testable
with plain Python (tests/test_live_webhook.py); live_hub.py does the wiring.

Payload (version 1), every field of "sample" optional::

    {"v": 1, "source": "EBikeData", "app_version": "2.2.0 (3)",
     "sent_at": "2026-11-29T18:30:12Z", "bike_id": "<id or null>",
     "status": "active" | "silent" | "disconnected",
     "sample": {"time": ..., "battery_percent": 72, ...},
     "location": {"lat": 48.65, "lon": 12.46, "accuracy_m": 12.0}}

Unknown fields are ignored. A higher "v" is processed as far as it is known.
"""
from __future__ import annotations

from dataclasses import dataclass
from datetime import datetime, timezone
import json
import math
from typing import Any

PAYLOAD_VERSION = 1

# Options key of the on/off switch and entry.data key of the stable id.
CONF_LIVE_WEBHOOK = "live_webhook"
CONF_LIVE_WEBHOOK_ID = "live_webhook_id"

STATUS_ACTIVE = "active"
STATUS_SILENT = "silent"
STATUS_DISCONNECTED = "disconnected"
STATUSES = (STATUS_ACTIVE, STATUS_SILENT, STATUS_DISCONNECTED)

# After this long without any message the live values become unavailable.
TIMEOUT_SECONDS = 600

# Largest body accepted; a version 1 payload is well under 1 KB.
MAX_BODY_BYTES = 16 * 1024

DEEP_LINK_PREFIX = "ebikedata://homeassistant?url="


class PayloadError(ValueError):
    """The body is not a usable payload (answered with HTTP 400)."""


@dataclass(frozen=True)
class LiveField:
    """One "Live ..." sensor and the sample field it shows."""

    key: str  # entity key: unique_id suffix and translation_key
    field: str  # name in "sample"
    kind: str  # "number" or "text"
    minimum: float | None = None
    maximum: float | None = None


# Order = order in the device page. The plausibility bounds only drop values
# that cannot be real (a broken sample), they do not clamp.
LIVE_FIELDS: tuple[LiveField, ...] = (
    LiveField("live_battery_percent", "battery_percent", "number", 0, 100),
    LiveField("live_remaining_energy", "remaining_wh", "number", 0, 10000),
    LiveField("live_battery_temperature", "battery_temp_c", "number", -60, 120),
    LiveField("live_speed", "speed_kmh", "number", 0, 200),
    LiveField("live_assist_mode", "assist_mode", "text"),
    LiveField("live_rider_power", "rider_power_w", "number", 0, 5000),
    LiveField("live_motor_power", "motor_power_w", "number", 0, 5000),
    LiveField("live_cadence", "cadence_rpm", "number", 0, 400),
    LiveField("live_odometer", "odometer_km", "number", 0, 10_000_000),
    LiveField("live_rider_share", "rider_energy_share_percent", "number", 0, 100),
    LiveField("live_slope", "slope_percent", "number", -100, 100),
)
LIVE_STATUS_KEY = "live_status"
LIVE_LAST_UPDATE_KEY = "live_last_update"
LIVE_LOCATION_KEY = "live_location"

# Every key that needs a translated name (sensor platform plus the tracker).
ALL_SENSOR_KEYS = tuple(f.key for f in LIVE_FIELDS) + (
    LIVE_STATUS_KEY,
    LIVE_LAST_UPDATE_KEY,
)


@dataclass
class LivePayload:
    """A parsed payload. Only what the integration understands."""

    version: int
    status: str
    bike_id: str | None = None
    # None: the payload carried no "sample" (keep the previous values).
    sample: dict[str, Any] | None = None
    location: dict[str, float] | None = None
    sent_at: datetime | None = None
    sample_time: datetime | None = None
    app_version: str | None = None
    source: str | None = None
    unknown_status: str | None = None


def parse_body(body: str | bytes) -> LivePayload:
    """Parse a request body. Raises PayloadError for broken JSON or no "v"."""
    if isinstance(body, bytes):
        if len(body) > MAX_BODY_BYTES:
            raise PayloadError("body too large")
        try:
            body = body.decode("utf-8")
        except UnicodeDecodeError as err:
            raise PayloadError("body is not UTF-8") from err
    if len(body) > MAX_BODY_BYTES:
        raise PayloadError("body too large")
    try:
        data = json.loads(body)
    except (ValueError, TypeError) as err:
        raise PayloadError("invalid JSON") from err
    return parse_payload(data)


def parse_payload(data: Any) -> LivePayload:
    """Turn decoded JSON into a LivePayload, dropping what is not usable."""
    if not isinstance(data, dict):
        raise PayloadError("payload is not an object")
    version = data.get("v")
    if isinstance(version, bool) or not isinstance(version, (int, float)):
        raise PayloadError('missing or invalid "v"')
    if isinstance(version, float):
        if not version.is_integer():
            raise PayloadError('invalid "v"')
        version = int(version)
    if version < 1:
        raise PayloadError('invalid "v"')

    raw_status = data.get("status")
    unknown_status = None
    if raw_status in STATUSES:
        status = raw_status
    else:
        # A status this version does not know (or none): values are coming,
        # so treat it like "active" rather than throwing the message away.
        status = STATUS_ACTIVE
        unknown_status = None if raw_status is None else str(raw_status)[:32]

    bike_id = data.get("bike_id")
    if not isinstance(bike_id, str) or not bike_id.strip():
        bike_id = None
    else:
        bike_id = bike_id.strip()

    raw_sample = data.get("sample")
    sample: dict[str, Any] | None = None
    sample_time = None
    if isinstance(raw_sample, dict):
        sample = {}
        for live in LIVE_FIELDS:
            value = _clean(raw_sample.get(live.field), live)
            if value is not None:
                sample[live.field] = value
        level = _number(raw_sample.get("assist_level"))
        if level is not None and 0 <= level <= 20:
            sample["assist_level"] = int(level) if float(level).is_integer() else level
        sample_time = parse_time(raw_sample.get("time"))

    return LivePayload(
        version=version,
        status=status,
        bike_id=bike_id,
        sample=sample,
        location=_location(data.get("location")),
        sent_at=parse_time(data.get("sent_at")),
        sample_time=sample_time,
        app_version=_short_text(data.get("app_version")),
        source=_short_text(data.get("source")),
        unknown_status=unknown_status,
    )


def _number(value: Any) -> float | int | None:
    """A finite JSON number, else None (bools are not numbers here)."""
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    if isinstance(value, float) and not math.isfinite(value):
        return None
    return value


def _clean(value: Any, live: LiveField) -> Any:
    if live.kind == "text":
        return _short_text(value)
    number = _number(value)
    if number is None:
        return None
    if live.minimum is not None and number < live.minimum:
        return None
    if live.maximum is not None and number > live.maximum:
        return None
    return number


def _short_text(value: Any, limit: int = 64) -> str | None:
    if not isinstance(value, str):
        return None
    value = value.strip()
    return value[:limit] or None


def _location(value: Any) -> dict[str, float] | None:
    if not isinstance(value, dict):
        return None
    lat = _number(value.get("lat"))
    lon = _number(value.get("lon"))
    if lat is None or lon is None or not (-90 <= lat <= 90) or not (-180 <= lon <= 180):
        return None
    location = {"lat": float(lat), "lon": float(lon)}
    accuracy = _number(value.get("accuracy_m"))
    if accuracy is not None and accuracy >= 0:
        location["accuracy_m"] = float(accuracy)
    return location


def parse_time(value: Any) -> datetime | None:
    """An ISO-8601 timestamp as an aware UTC datetime, else None."""
    if not isinstance(value, str) or not value:
        return None
    try:
        parsed = datetime.fromisoformat(value.replace("Z", "+00:00"))
    except ValueError:
        return None
    if parsed.tzinfo is None:
        parsed = parsed.replace(tzinfo=timezone.utc)
    return parsed.astimezone(timezone.utc)


def resolve_bike(bike_id: str | None, bike_ids: list[str]) -> tuple[str | None, bool]:
    """The bike a payload belongs to, and whether it was a guess.

    A bike_id of this entry wins. Otherwise the only bike, or the first one
    when there are several (the second value is then True, so the caller can
    log a one-time hint).
    """
    if not bike_ids:
        return None, False
    if bike_id is not None and bike_id in bike_ids:
        return bike_id, False
    return bike_ids[0], len(bike_ids) > 1


def field_value(sample: dict[str, Any] | None, live: LiveField) -> Any:
    """The state of a Live sensor from the current sample."""
    if not sample:
        return None
    value = sample.get(live.field)
    if live.key == "live_assist_mode" and value is None:
        level = sample.get("assist_level")
        return None if level is None else str(level)
    return value


def values_available(status: str | None, expired: bool) -> bool:
    """Whether the live values (not status/last update) count as current.

    expired is set by the timeout timer (TIMEOUT_SECONDS after the last
    message) and cleared by the next message. An explicit flag rather than a
    comparison of wall-clock times: the timer runs on the event loop's
    monotonic clock, and a wall clock slewed by NTP could otherwise leave the
    values "available" after the timer has already fired.
    """
    return status is not None and status != STATUS_DISCONNECTED and not expired


def effective_status(status: str | None, expired: bool) -> str | None:
    """The Live-Status shown: "disconnected" once the app fell silent.

    After the timeout nothing tells us the app is still connected, so a stale
    "active" would be misleading.
    """
    if status is None:
        return None
    return STATUS_DISCONNECTED if expired else status


def webhook_path(webhook_id: str) -> str:
    return f"/api/webhook/{webhook_id}"


def deep_link(url: str) -> str:
    """The ebikedata:// link that hands the URL to the app."""
    from urllib.parse import quote

    return DEEP_LINK_PREFIX + quote(url, safe="")
