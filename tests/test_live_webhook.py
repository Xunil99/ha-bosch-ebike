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


# --- Backfill ("Nachtrag") and the history sensors -------------------------

NOW = datetime(2026, 12, 23, 11, 0, tzinfo=timezone.utc)
BACKFILL = {
    "backfill": 1,
    "source": "EBikeData",
    "app_version": "2.8.2 (44)",
    "sent_at": "2026-12-23T10:20:07Z",
    "bike_id": "bike-1",
    "samples": [
        {"time": "2026-12-23T10:02:00Z", "battery_percent": 82, "speed_kmh": 22.0,
         "assist_level": 2, "assist_mode": "Tour+"},
        {"time": "2026-12-23T10:02:15Z", "battery_percent": 82, "speed_kmh": 24.1},
    ],
}


def _at(hour, minute, second=0, day=23):
    return datetime(2026, 12, day, hour, minute, second, tzinfo=timezone.utc)


def _bf(*entries):
    return lw.parse_backfill({"backfill": 1, "samples": list(entries)}, NOW)


def test_backfill_parses():
    payload = lw.parse_backfill(BACKFILL, NOW)
    assert isinstance(payload, lw.BackfillPayload)
    assert payload.version == 1 and payload.bike_id == "bike-1"
    assert len(payload.samples) == 2
    first = payload.samples[0]
    assert first.time == _at(10, 2) and first.time.tzinfo is timezone.utc
    assert first.values["speed_kmh"] == 22.0 and first.values["assist_level"] == 2
    assert first.values["assist_mode"] == "Tour+"
    assert payload.samples[1].time == _at(10, 2, 15)


def test_backfill_rejects_bad_shape():
    for bad in (
        {"backfill": True, "samples": []},
        {"backfill": 0, "samples": []},
        {"backfill": "1", "samples": []},
        {"backfill": 1, "samples": {}},
        {"backfill": 1},
    ):
        try:
            lw.parse_backfill(bad, NOW)
        except lw.PayloadError:
            continue
        raise AssertionError(bad)


def test_backfill_drops_future_old_and_timeless():
    payload = _bf(
        {"time": "2026-12-23T11:06:00Z", "battery_percent": 80},
        {"time": "2026-12-16T10:59:59Z", "battery_percent": 80},
        {"battery_percent": 80},
        "nonsense",
        {"time": "2026-12-23T11:04:00Z", "battery_percent": 80},
    )
    assert [s.time for s in payload.samples] == [_at(11, 4)]


def test_backfill_drops_implausible_values():
    payload = _bf({"time": "2026-12-23T10:02:00Z", "battery_percent": 180, "speed_kmh": 20})
    assert len(payload.samples) == 1
    assert "battery_percent" not in payload.samples[0].values
    assert payload.samples[0].values["speed_kmh"] == 20


def test_backfill_caps_and_sorts():
    entries = [
        {"time": _at(10, 0, 0).replace(minute=59 - i).isoformat(), "battery_percent": 50}
        for i in range(60)
    ]
    payload = _bf(*entries)
    times = [s.time for s in payload.samples]
    assert len(times) == lw.BACKFILL_MAX_SAMPLES == 50
    assert times == sorted(times)
    assert times[0] == _at(10, 0) and times[-1] == _at(10, 49)


def test_parse_any_tells_the_two_apart():
    assert isinstance(lw.parse_any(json.dumps(EXAMPLE), NOW), lw.LivePayload)
    assert isinstance(lw.parse_any(json.dumps(BACKFILL).encode(), NOW), lw.BackfillPayload)
    try:
        lw.parse_any("x" * (lw.MAX_BODY_BYTES + 1), NOW)
    except lw.PayloadError:
        pass
    else:
        raise AssertionError("oversized body accepted")


def test_old_parser_rejects_backfill():
    # Why a backfill carries no "v": an integration that does not know it
    # answers 400 and changes nothing, instead of reading it as "active".
    try:
        lw.parse_payload(BACKFILL)
    except lw.PayloadError:
        pass
    else:
        raise AssertionError("a backfill must not parse as a live payload")


def test_history_time():
    received = _at(10, 50)
    assert lw.history_time(_at(10, 50), received) == _at(10, 50)
    assert lw.history_time(_at(10, 10), received) == _at(10, 10)
    assert lw.history_time(_at(10, 50, day=15), received) == received
    assert lw.history_time(_at(10, 56), received) == received
    assert lw.history_time(_at(10, 54), received) == _at(10, 54)
    assert lw.history_time(None, received) == received


def test_history_fields():
    assert len(lw.HISTORY_FIELDS) == 10 == len(lw.ALL_HISTORY_KEYS)
    by_field = {f.field: f for f in lw.LIVE_FIELDS}
    for hist in lw.HISTORY_FIELDS:
        assert hist.key.startswith("history_") and hist.key in lw.ALL_HISTORY_KEYS
        assert hist.field != "slope_percent"
        live = by_field[hist.field]
        assert hist.key == "history_" + live.key[len("live_"):]
        assert (hist.kind, hist.minimum, hist.maximum) == (live.kind, live.minimum, live.maximum)


def test_sample_writes():
    writes = lw.sample_writes({"battery_percent": 82, "assist_level": 2}, _at(10, 2))
    assert [(w.key, w.value, w.when, w.force) for w in writes] == [
        ("history_battery_percent", 82, _at(10, 2), False),
        ("history_assist_mode", "2", _at(10, 2), False),
    ]
    assert lw.sample_writes({}, _at(10, 2)) == []


def test_backfill_every_write_is_forced():
    # Every value of a backfill gets its own row: Home Assistant itself may
    # have written "unavailable" somewhere inside the outage (restart, reload),
    # and an equal value after it would otherwise leave the chart blank.
    payload = _bf(
        {"time": "2026-12-23T10:02:00Z", "battery_percent": 82},
        {"time": "2026-12-23T10:02:15Z", "battery_percent": 82, "speed_kmh": 24.1},
        {"time": "2026-12-23T10:02:30Z", "speed_kmh": 25.0},
    )
    writes, marker = lw.backfill_writes(payload.samples, None)
    assert [(w.key, w.value, w.force) for w in writes] == [
        ("history_battery_percent", 82, True),
        ("history_battery_percent", 82, True),
        ("history_speed", 24.1, True),
        ("history_speed", 25.0, True),
    ]
    assert marker == _at(10, 2, 30)


def test_backfill_until_closes_the_stretch():
    # "until" names the next value Home Assistant already has (or the end of
    # the outage). More than ten minutes after the last sample: the line ends.
    def message(until):
        data = {"backfill": 1, "samples": [
            {"time": "2026-12-23T10:19:45Z", "speed_kmh": 38.0},
            {"time": "2026-12-23T10:20:00Z", "speed_kmh": 40.0},
        ]}
        if until is not None:
            data["until"] = until
        return lw.parse_backfill(data, NOW)

    late = message("2026-12-23T10:45:00Z")
    assert late.until == _at(10, 45)
    writes, marker = lw.backfill_writes(late.samples, None, late.until)
    closing = [w for w in writes if w.value is None]
    assert {w.key for w in closing} == set(lw.ALL_HISTORY_KEYS) and len(closing) == 10
    assert all(w.when == _at(10, 20, 1) for w in closing)
    assert writes[-len(closing) - 1].value == 40.0 and marker == _at(10, 20)
    # Ten minutes or less, no "until", an unreadable one or one before the last
    # sample: the line stays open.
    # A time from the future is a wrong clock and counts as none.
    for until in ("2026-12-23T10:30:00Z", None, "soon", 7, "2026-12-23T10:00:00Z", "2026-12-23T11:06:00Z"):
        payload = message(until)
        writes, _ = lw.backfill_writes(payload.samples, None, payload.until)
        assert all(w.value is not None for w in writes), until
    # A packet sent twice writes nothing, not even the end.
    assert lw.backfill_writes(late.samples, _at(10, 20), late.until) == ([], _at(10, 20))


def test_times_outside_the_calendar_are_dropped():
    # Converting such a time to UTC overflows; that must not escape as an
    # exception (Home Assistant would log the webhook id with the traceback).
    for bad in ("0001-01-01T00:00:00+14:00", "9999-12-31T23:59:59-14:00"):
        assert lw.parse_time(bad) is None, bad
        assert _bf({"time": bad, "battery_percent": 80}).samples == []
        live = dict(EXAMPLE, sent_at=bad)
        live["sample"] = dict(EXAMPLE["sample"], time=bad)
        assert lw.parse_payload(live).sample_time is None


def test_backfill_gap_inserts_unavailable():
    payload = _bf(
        {"time": "2026-12-23T10:00:00Z", "battery_percent": 82},
        {"time": "2026-12-23T10:11:00Z", "battery_percent": 81},
    )
    writes, _ = lw.backfill_writes(payload.samples, None)
    gaps = [w for w in writes if w.value is None]
    assert len(gaps) == 10 and {w.key for w in gaps} == set(lw.ALL_HISTORY_KEYS)
    assert all(w.when == _at(10, 0, 1) for w in gaps)
    assert writes[0].value == 82 and writes[-1].value == 81
    assert [w.when for w in writes] == sorted(w.when for w in writes)
    # Ten minutes exactly is no gap.
    close = _bf(
        {"time": "2026-12-23T10:00:00Z", "battery_percent": 82},
        {"time": "2026-12-23T10:10:00Z", "battery_percent": 81},
    )
    assert all(w.value is not None for w in lw.backfill_writes(close.samples, None)[0])


def test_backfill_marker():
    samples = lw.parse_backfill(BACKFILL, NOW).samples
    writes, marker = lw.backfill_writes(samples, _at(10, 2))
    assert {w.when for w in writes} == {_at(10, 2, 15)} and marker == _at(10, 2, 15)
    writes, marker = lw.backfill_writes(samples, _at(10, 5))
    assert writes == [] and marker == _at(10, 5)
    assert lw.backfill_writes([], None) == ([], None)


def test_close_writes():
    writes = lw.close_writes({"history_speed": _at(10, 40)})
    assert [(w.key, w.when, w.value, w.force) for w in writes] == [
        ("history_speed", _at(10, 40, 1), None, False)
    ]


def test_response_body():
    assert lw.response_body(False) == {"ok": True}
    assert lw.response_body(True) == {"ok": True, "accepts": ["backfill"]}
    assert lw.response_body(True, 7) == {"ok": True, "accepts": ["backfill"], "accepted": 7}
    assert lw.response_body(False, 7) == {"ok": True}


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
        # History sensors: a name per key, the second switch and its hint.
        for key in lw.ALL_HISTORY_KEYS:
            assert sensors[key]["name"], (path.name, key)
        assert "{history_support}" in desc, path.name
        for part in ("data", "data_description"):
            assert step["live_webhook"][part][lw.CONF_LIVE_HISTORY], (path.name, part)


def test_history_names_follow_live_names():
    prefixes = {
        "strings.json": ("Live ", "History "),
        "en.json": ("Live ", "History "),
        "de.json": ("Live-", "Verlauf "),
        "nl.json": ("Live ", "Geschiedenis "),
        "cs.json": ("Live ", "Historie "),
    }
    files = [_INTEGRATION / "strings.json", *sorted((_INTEGRATION / "translations").glob("*.json"))]
    for path in files:
        live_prefix, history_prefix = prefixes[path.name]
        sensors = json.loads(path.read_text(encoding="utf-8"))["entity"]["sensor"]
        for hist in lw.HISTORY_FIELDS:
            live_name = sensors["live_" + hist.key[len("history_"):]]["name"]
            assert live_name.startswith(live_prefix), (path.name, live_name)
            expected = history_prefix + live_name[len(live_prefix):]
            assert sensors[hist.key]["name"] == expected, (path.name, hist.key)
    de = json.loads((_INTEGRATION / "translations" / "de.json").read_text(encoding="utf-8"))
    assert de["entity"]["sensor"]["history_battery_percent"]["name"] == "Verlauf Akkustand"
    cs = json.loads((_INTEGRATION / "translations" / "cs.json").read_text(encoding="utf-8"))
    assert cs["entity"]["sensor"]["history_battery_percent"]["name"] == "Historie stav baterie"


if __name__ == "__main__":
    tests = [v for k, v in sorted(globals().items()) if k.startswith("test_")]
    for t in tests:
        t()
    print(f"OK: {len(tests)} tests passed")
