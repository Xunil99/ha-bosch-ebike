"""Issue #107: the Odometer sensor must not stay on a stale cloud profile value.

Bosch's bike profile (driveUnit.odometer) can stop updating for weeks while
rides keep arriving with a higher startOdometer. The service-due sensors
already use coordinator._bike_current_odometer() (max of profile and the end
of the latest attributed ride); the Odometer sensor has to show the same
best-known value, bounded like the live boost so one bad ride value cannot
raise the persisted floor for good.

sensor.py imports Home Assistant, so BoschEBikeSensor.native_value and the
real coordinator helper are extracted from the source with ast and run
against small stand-ins, as in test_total_rides_outage.py.
"""

from __future__ import annotations

import __future__
import ast
from pathlib import Path
from types import SimpleNamespace
from typing import Any

_ROOT = Path(__file__).resolve().parent.parent
_PKG = _ROOT / "custom_components" / "ha_bosch_ebike"
_SENSOR_TREE = ast.parse((_PKG / "sensor.py").read_text(encoding="utf-8"))
_COORD_TREE = ast.parse((_PKG / "coordinator.py").read_text(encoding="utf-8"))


def _method(tree, cls_name, name):
    cls = next(n for n in tree.body if isinstance(n, ast.ClassDef) and n.name == cls_name)
    found = next(n for n in cls.body if isinstance(n, ast.FunctionDef) and n.name == name)
    found.decorator_list = []
    return found


def _class_constant(tree, cls_name, name):
    cls = next(n for n in tree.body if isinstance(n, ast.ClassDef) and n.name == cls_name)
    for node in cls.body:
        if isinstance(node, ast.Assign) and any(isinstance(t, ast.Name) and t.id == name for t in node.targets):
            return ast.literal_eval(node.value)
    raise AssertionError(f"{cls_name}.{name} not found")


def _coordinator_class_name():
    for n in _COORD_TREE.body:
        if isinstance(n, ast.ClassDef) and any(
            isinstance(m, ast.FunctionDef) and m.name == "_bike_current_odometer" for m in n.body
        ):
            return n.name
    raise AssertionError("coordinator.py no longer defines _bike_current_odometer")


_COORD = _coordinator_class_name()


def _compile(nodes):
    ns: dict[str, Any] = {"Any": Any}
    exec(  # noqa: S102 - our own source
        compile(
            ast.Module(body=nodes, type_ignores=[]),
            "extracted",
            "exec",
            flags=__future__.annotations.compiler_flag,
            dont_inherit=True,
        ),
        ns,
    )
    return ns


_sensor_ns = _compile([_method(_SENSOR_TREE, "BoschEBikeSensor", "native_value")])
_coord_ns = _compile([_method(_COORD_TREE, _COORD, "_bike_current_odometer")])


class Coordinator:
    LIVE_ODOMETER_BOOST_MAX_EXCESS_KM = _class_constant(_COORD_TREE, _COORD, "LIVE_ODOMETER_BOOST_MAX_EXCESS_KM")
    _bike_current_odometer = _coord_ns["_bike_current_odometer"]

    def __init__(self, bike, rides):
        self.data = {"bikes": [bike]}
        self._all_activities = rides
        self._activity_bike = {r["id"]: bike["id"] for r in rides}
        self.floored_with = None

    def _floored_odometer_km(self, bike_id, value_km):
        self.floored_with = value_km
        return value_km


class Sensor:
    native_value = property(_sensor_ns["native_value"])


def _odometer_sensor(profile_m, rides):
    bike = {"id": "bike-1", "driveUnit": {"odometer": profile_m}}
    sensor = Sensor()
    sensor.coordinator = Coordinator(bike, rides)
    sensor._bike_id = "bike-1"
    sensor.entity_description = SimpleNamespace(
        key="odometer",
        is_aggregate=False,
        is_activity=False,
        value_fn=lambda d: round(d["driveUnit"]["odometer"] / 1000, 1),
    )
    return sensor


def _ride(ride_id, start_m, distance_m):
    return {"id": ride_id, "startOdometer": start_m, "distance": distance_m}


def test_a_stale_profile_shows_the_end_of_the_latest_ride():
    # The numbers from issue #107.
    sensor = _odometer_sensor(2_223_255, [_ride("a", 2_302_100, 1_000), _ride("b", 2_310_020, 2_765)])
    assert sensor.native_value == 2312.8
    assert sensor.coordinator.floored_with == 2312.8


def test_a_current_profile_wins_over_older_rides():
    sensor = _odometer_sensor(2_400_000, [_ride("b", 2_310_020, 2_765)])
    assert sensor.native_value == 2400.0


def test_without_rides_the_profile_stays():
    assert _odometer_sensor(2_223_255, []).native_value == 2223.3


def test_an_implausible_ride_value_is_ignored():
    # More than LIVE_ODOMETER_BOOST_MAX_EXCESS_KM above the profile: a glitch, not a ride.
    sensor = _odometer_sensor(2_223_255, [_ride("x", 9_000_000, 1_000)])
    assert sensor.native_value == 2223.3
