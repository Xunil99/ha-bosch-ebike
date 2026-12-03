"""Standalone tests for the EBikeData live webhook payload - run with:
python3 tests/test_live_webhook.py

live_webhook.py has no Home Assistant imports, so it is loaded straight from
its file. Covers the version 1 contract: parsing, plausibility, unknown
fields, the bike a payload belongs to, availability and the timeout, and that
every Live key has a translated name in every language.
"""
import importlib.util
import json
import sys
from datetime import datetime, timezone
from pathlib import Path

_INTEGRATION = (
    Path(__file__).resolve().parent.parent / "custom_components" / "ha_bosch_ebike"
)
_spec = importlib.util.spec_from_file_location(
    "live_webhook", _INTEGRATION / "live_webhook.py"
)
lw = importlib.util.module_from_spec(_spec)
# dataclasses looks the module up in sys.modules (Python 3.13 fails without it)
sys.modules[_spec.name] = lw
_spec.loader.exec_module(lw)

EXAMPLE = {
    "v": 1,
    "source": "EBikeData",
    "app_version": "2.2.0 (3)",
    "sent_at": "2026-11-29T18:30:12Z",
    "bike_id": "bike-1",
    "status": "active",
    "sample": {
        "time": "2026-11-29T18:30:11Z",
        "battery_percent": 72,
        "remaining_wh": 540.0,
        "battery_temp_c": 15.0,
        "speed_kmh": 24.2,
        "assist_level": 2,
        "assist_mode": "Tour+",
        "rider_power_w": 151,
        "motor_power_w": 337,
        "cadence_rpm": 78.0,
        "odometer_km": 4138.0,
        "rider_energy_share_percent": 38,
        "slope_percent": 7,
    },
    "location": {"lat": 48.65, "lon": 12.46, "accuracy_m": 12.0},
}


def _raises(fn, *args):
    try:
        fn(*args)
    except lw.PayloadError:
        return True
    return False


def test_example_payload():
    p = lw.parse_body(json.dumps(EXAMPLE))
    assert p.version == 1 and p.status == "active" and p.bike_id == "bike-1"
    assert p.sample["battery_percent"] == 72
    assert p.sample["assist_mode"] == "Tour+" and p.sample["assist_level"] == 2
    assert p.sample["odometer_km"] == 4138.0
    assert p.location == {"lat": 48.65, "lon": 12.46, "accuracy_m": 12.0}
    assert p.sent_at == datetime(2026, 11, 29, 18, 30, 12, tzinfo=timezone.utc)
    assert p.sample_time == datetime(2026, 11, 29, 18, 30, 11, tzinfo=timezone.utc)
    assert p.app_version == "2.2.0 (3)" and p.source == "EBikeData"
    values = {f.key: lw.field_value(p.sample, f) for f in lw.LIVE_FIELDS}
    assert values == {
        "live_battery_percent": 72,
        "live_remaining_energy": 540.0,
        "live_battery_temperature": 15.0,
        "live_speed": 24.2,
        "live_assist_mode": "Tour+",
        "live_rider_power": 151,
        "live_motor_power": 337,
        "live_cadence": 78.0,
        "live_odometer": 4138.0,
        "live_rider_share": 38,
        "live_slope": 7,
    }


def test_bytes_body():
    assert lw.parse_body(json.dumps(EXAMPLE).encode()).version == 1


def test_bad_bodies_are_400():
    assert _raises(lw.parse_body, "{not json")
    assert _raises(lw.parse_body, "")
    assert _raises(lw.parse_body, "[1, 2]")
    assert _raises(lw.parse_body, json.dumps({"status": "active"}))  # no v
    assert _raises(lw.parse_body, json.dumps({"v": "1"}))
    assert _raises(lw.parse_body, json.dumps({"v": True}))
    assert _raises(lw.parse_body, json.dumps({"v": 0}))
    assert _raises(lw.parse_body, json.dumps({"v": 1.5}))
    assert _raises(lw.parse_body, b"\xff\xfe")
    assert _raises(lw.parse_body, "x" * (lw.MAX_BODY_BYTES + 1))


def test_unknown_fields_ignored_and_higher_version_parsed():
    body = dict(EXAMPLE, v=2, new_top_level={"a": 1})
    body["sample"] = dict(EXAMPLE["sample"], gear=5, torque_nm=40)
    p = lw.parse_body(json.dumps(body))
    assert p.version == 2
    assert "gear" not in p.sample and "torque_nm" not in p.sample
    assert p.sample["speed_kmh"] == 24.2


def test_missing_and_null_fields():
    p = lw.parse_payload({"v": 1, "status": "active", "sample": {"speed_kmh": None}})
    assert p.sample == {}
    assert all(lw.field_value(p.sample, f) is None for f in lw.LIVE_FIELDS)
    assert p.bike_id is None and p.location is None and p.sent_at is None


def test_disconnected_without_sample_keeps_sample_none():
    p = lw.parse_payload({"v": 1, "status": "disconnected"})
    assert p.status == "disconnected" and p.sample is None


def test_unknown_or_missing_status():
    p = lw.parse_payload({"v": 1, "status": "warp", "sample": {}})
    assert p.status == "active" and p.unknown_status == "warp"
    p = lw.parse_payload({"v": 1})
    assert p.status == "active" and p.unknown_status is None


def test_implausible_and_wrong_typed_values_dropped():
    p = lw.parse_payload({"v": 1, "sample": {
        "battery_percent": 140,
        "speed_kmh": "24",
        "motor_power_w": True,
        "cadence_rpm": float("nan"),
        "slope_percent": -12,
        "assist_mode": 3,
        "assist_level": 99,
    }})
    assert p.sample == {"slope_percent": -12}


def test_assist_level_alone_gives_text():
    p = lw.parse_payload({"v": 1, "sample": {"assist_level": 3}})
    mode = next(f for f in lw.LIVE_FIELDS if f.key == "live_assist_mode")
    assert lw.field_value(p.sample, mode) == "3"


def test_bad_location_dropped():
    assert lw.parse_payload({"v": 1, "location": {"lat": 91, "lon": 0}}).location is None
    assert lw.parse_payload({"v": 1, "location": {"lat": 1}}).location is None
    assert lw.parse_payload({"v": 1, "location": "x"}).location is None
    loc = lw.parse_payload({"v": 1, "location": {"lat": 1, "lon": 2}}).location
    assert loc == {"lat": 1.0, "lon": 2.0}


def test_blank_bike_id_is_none():
    assert lw.parse_payload({"v": 1, "bike_id": "  "}).bike_id is None
    assert lw.parse_payload({"v": 1, "bike_id": 7}).bike_id is None


def test_resolve_bike():
    assert lw.resolve_bike("b", ["a", "b"]) == ("b", False)
    assert lw.resolve_bike("x", ["a"]) == ("a", False)
    assert lw.resolve_bike(None, ["a"]) == ("a", False)
    assert lw.resolve_bike("x", ["a", "b"]) == ("a", True)
    assert lw.resolve_bike(None, ["a", "b"]) == ("a", True)
    assert lw.resolve_bike("a", []) == (None, False)


def test_availability_and_timeout():
    assert lw.TIMEOUT_SECONDS == 600
    assert lw.values_available("active", False)
    assert lw.values_available("silent", False)
    assert not lw.values_available("disconnected", False)
    assert not lw.values_available("active", True)
    assert not lw.values_available(None, False)
    assert lw.effective_status("active", False) == "active"
    assert lw.effective_status("silent", True) == "disconnected"
    assert lw.effective_status(None, False) is None


def test_deep_link_encodes_url():
    url = "https://ha.example.org:8123/api/webhook/abc"
    assert lw.deep_link(url) == (
        "ebikedata://homeassistant?url=https%3A%2F%2Fha.example.org%3A8123"
        "%2Fapi%2Fwebhook%2Fabc"
    )
    assert lw.webhook_path("abc") == "/api/webhook/abc"


def test_every_key_translated_in_every_language():
    files = [_INTEGRATION / "strings.json", *sorted((_INTEGRATION / "translations").glob("*.json"))]
    assert len(files) >= 5
    for path in files:
        data = json.loads(path.read_text(encoding="utf-8"))
        sensors = data["entity"]["sensor"]
        for key in lw.ALL_SENSOR_KEYS:
            assert sensors[key]["name"].startswith("Live"), (path.name, key)
        assert set(sensors[lw.LIVE_STATUS_KEY]["state"]) == set(lw.STATUSES), path.name
        assert data["entity"]["device_tracker"][lw.LIVE_LOCATION_KEY]["name"].startswith("Live")
        step = data["options"]["step"]
        assert "live_webhook" in step["init"]["menu_options"], path.name
        desc = step["live_webhook"]["description"]
        for placeholder in ("{url}", "{cloud_url}", "{deep_link}"):
            assert placeholder in desc, (path.name, placeholder)
        assert lw.CONF_LIVE_WEBHOOK in step["live_webhook"]["data"]


if __name__ == "__main__":
    tests = [v for k, v in sorted(globals().items()) if k.startswith("test_")]
    for t in tests:
        t()
    print(f"OK: {len(tests)} tests passed")
