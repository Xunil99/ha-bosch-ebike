"""Every entity name is translatable (issue #106) - run with:
python3 tests/test_entity_name_translations.py

A hard-coded ``_attr_name`` wins over ``translation_key``, so those entities
showed English names whatever language Home Assistant ran in. Now every entity
of the integration gets its name from ``entity.<platform>.<key>.name`` in
strings.json and translations/*.json. Names that carry the battery's product
name or the assist mode keep them through the placeholders ``{battery}`` and
``{mode}``.

The English names are pinned to the literal names the entities had before, so
English installs keep exactly the same names and new English installs get the
same entity IDs as before. Read from the source text and the JSON files, no
Home Assistant import, like the rest of the suite.
"""
import ast
import json
import re
from pathlib import Path

_ROOT = Path(__file__).resolve().parent.parent
_INTEGRATION = _ROOT / "custom_components" / "ha_bosch_ebike"
_LANG_FILES = [_INTEGRATION / "strings.json", *sorted((_INTEGRATION / "translations").glob("*.json"))]

# platform -> key -> the English name, word for word as the literal name was.
FORMER_NAMES = {
    "binary_sensor": {
        "theft_reported": "Theft Reported",
        "software_update_available": "Software Update Available",
    },
    "button": {
        "reset_service_due": "Reset Service Due",
        "import_all_gps_data": "Import All GPS Data",
        "export_track_summary_csv": "Export track summary CSV",
        "import_latest_gps_data": "Import Latest GPS Data",
    },
    "date": {"service_due_date": "Service Due Date"},
    "number": {
        "battery_capacity": "Battery Capacity",
        "service_due_odometer": "Service Due Odometer",
    },
    "device_tracker": {"last_known_location": "Last Known Location"},
    "sensor": {
        "reachable_range": "Reachable Range {mode}",
        "range_band": "Range Band",
        "battery_state_of_health": "{battery} State of Health",
        "battery_measured_capacity": "{battery} Measured Capacity",
        "battery_capacity_test": "{battery} Capacity Test",
        "battery_health_diagnosis": "{battery} Battery Health (Diagnosis Tool)",
        "lifetime_distance": "Lifetime Distance {mode}",
        "lifetime_energy": "Lifetime Energy {mode}",
        "last_service_date": "Last Service Date",
        "last_service_dealer": "Last Service Dealer",
        "last_service_odometer": "Last Service Odometer",
        "components": "Components",
        "last_ride_max_altitude": "Last Ride Max Altitude",
        "battery_wh_lifetime": "{battery} Wh Lifetime",
        "battery_charge_cycles": "{battery} Charge Cycles",
        "battery_cycles_on_bike": "{battery} Cycles On Bike",
        "battery_cycles_off_bike": "{battery} Cycles Off Bike",
    },
}

_PLACEHOLDER = re.compile(r"\{(\w+)\}")


def _sources() -> dict[str, str]:
    return {p.name: p.read_text(encoding="utf-8") for p in sorted(_INTEGRATION.glob("*.py"))}


def _names(path: Path) -> dict[str, dict[str, str]]:
    entity = json.loads(path.read_text(encoding="utf-8")).get("entity", {})
    return {
        platform: {key: value.get("name") for key, value in keys.items() if isinstance(value, dict)}
        for platform, keys in entity.items()
    }


def test_no_entity_hard_codes_its_name() -> None:
    found = []
    for name, text in _sources().items():
        for node in ast.walk(ast.parse(text)):
            if isinstance(node, ast.Assign):
                for target in node.targets:
                    attr = target.attr if isinstance(target, ast.Attribute) else getattr(target, "id", None)
                    if attr == "_attr_name":
                        found.append(f"{name}:{node.lineno}")
    assert not found, f"_attr_name overrides the translation in {found}"


def test_every_former_name_has_a_translation_key_in_the_code() -> None:
    text = "\n".join(_sources().values())
    missing = [key for keys in FORMER_NAMES.values() for key in keys if f'"{key}"' not in text]
    assert not missing, f"no entity uses the translation keys {missing}"


def test_english_names_stay_as_they_were() -> None:
    for path in (_INTEGRATION / "strings.json", _INTEGRATION / "translations" / "en.json"):
        names = _names(path)
        for platform, keys in FORMER_NAMES.items():
            for key, english in keys.items():
                got = names.get(platform, {}).get(key)
                assert got == english, f"{path.name}: entity.{platform}.{key}.name is {got!r}, expected {english!r}"


def test_every_language_names_every_key_with_the_same_placeholders() -> None:
    assert len(_LANG_FILES) >= 5, "strings.json and the four languages were not found"
    for path in _LANG_FILES:
        names = _names(path)
        for platform, keys in FORMER_NAMES.items():
            for key, english in keys.items():
                got = names.get(platform, {}).get(key)
                assert got, f"{path.name} has no name for entity.{platform}.{key}"
                assert set(_PLACEHOLDER.findall(got)) == set(_PLACEHOLDER.findall(english)), (
                    f"{path.name}: entity.{platform}.{key}.name {got!r} must keep the placeholders of {english!r}"
                )


def test_the_code_fills_the_placeholders() -> None:
    text = _sources()["sensor.py"]
    assert text.count('{"battery": bat_name}') >= 7, "the battery sensors must pass translation_placeholders={'battery': bat_name}"
    assert text.count('{"mode": mode_name}') >= 2, "the per-mode sensors must pass translation_placeholders={'mode': mode_name}"


if __name__ == "__main__":
    for _name, _test in sorted(globals().items()):
        if _name.startswith("test_") and callable(_test):
            _test()
            print(f"ok  {_name}")
    print("all entity name translation tests passed")
