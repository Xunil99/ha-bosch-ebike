"""Standalone tests for profile_extra.py — run with: python3 tests/test_profile_extra.py

Loads the module file directly via importlib (like test_range_estimate.py /
test_brouter.py): importing the package would pull in
custom_components/ha_bosch_ebike/__init__.py, which needs Home Assistant.
"""
import importlib.util
from pathlib import Path

_path = (
    Path(__file__).resolve().parent.parent
    / "custom_components" / "ha_bosch_ebike" / "profile_extra.py"
)
_spec = importlib.util.spec_from_file_location("profile_extra", _path)
profile_extra = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(profile_extra)

reachable_ranges = profile_extra.reachable_ranges
reachable_range_band = profile_extra.reachable_range_band
next_service_date = profile_extra.next_service_date
theft_status = profile_extra.theft_status
frame_number = profile_extra.frame_number
bike_label = profile_extra.bike_label
battery_soh = profile_extra.battery_soh
software_update_available = profile_extra.software_update_available
special_states = profile_extra.special_states
next_service_info = profile_extra.next_service_info
assist_mode_stats = profile_extra.assist_mode_stats
assist_mode_display_name = profile_extra.assist_mode_display_name
last_service = profile_extra.last_service
component_inventory = profile_extra.component_inventory
max_altitude = profile_extra.max_altitude

BIKE = {
    "serviceDue": {"date": "2026-09-30T14:15:22Z", "odometer": 2000000},
    # reachableRange is delivered by the Bosch API already in KILOMETERS,
    # despite the OpenAPI example suggesting metres (issue #35). The mode
    # name is the internal application code (verified against real bike data
    # and a Bosch DiagnosticTool 3 report) and is mapped to a display name.
    "driveUnit": {"activeAssistModes": [
        {"name": "A100M00040", "reachableRange": 49},
        {"name": "A100M00030", "reachableRange": 36},
        {"name": "A100M0AUTO", "reachableRange": 33},
        {"name": "A100MSPIC7", "reachableRange": 30},
        {"name": "A100M00010", "reachableRange": 27},
    ]},
}


def test_reachable_ranges_maps_codes_to_display_names_in_order():
    out = reachable_ranges(BIKE)
    assert out == [
        {"name": "ECO", "range_km": 49.0},
        {"name": "TOUR", "range_km": 36.0},
        {"name": "AUTO", "range_km": 33.0},
        {"name": "eMTB+", "range_km": 30.0},
        {"name": "TURBO", "range_km": 27.0},
    ]


def _bike_with_ranges(*pairs):
    """A bike whose active modes report the given (code, reachableRange) pairs."""
    return {"driveUnit": {"activeAssistModes": [
        {"name": code, "reachableRange": rng} for code, rng in pairs
    ]}}


def test_range_band_runs_from_the_lowest_to_the_highest_mode():
    # The Flow app shows it as "27 to 49 km (Turbo to Eco)".
    band = reachable_range_band(BIKE)
    assert band["min_km"] == 27.0
    assert band["max_km"] == 49.0
    assert band["text"] == "27\u201349 km"
    assert band["min_modes"] == ["TURBO"]
    assert band["max_modes"] == ["ECO"]
    # every mode, in API order, so nothing has to be looked up elsewhere
    assert list(band["ranges"].items()) == [
        ("ECO", 49.0), ("TOUR", 36.0), ("AUTO", 33.0), ("eMTB+", 30.0), ("TURBO", 27.0),
    ]


def test_range_band_names_every_mode_on_a_tie():
    # A real report (issue #78): ECO 80, TOUR 62, eMTB 37 and TURBO 37, where
    # Flow showed 39 to 83. Both modes at the bottom are named, not just one.
    band = reachable_range_band(_bike_with_ranges(
        ("A100M00040", 80), ("A100M00030", 62), ("A100MSPIC7", 37), ("A100M00010", 37),
    ))
    assert band["text"] == "37\u201380 km"
    assert band["min_modes"] == ["eMTB+", "TURBO"]
    assert band["max_modes"] == ["ECO"]


def test_range_band_collapses_to_one_figure_when_all_modes_agree():
    band = reachable_range_band(_bike_with_ranges(
        ("A100M00040", 60), ("A100M00030", 60), ("A100M00010", 60),
    ))
    assert band["text"] == "60 km"
    assert band["min_km"] == band["max_km"] == 60.0
    assert band["min_modes"] == band["max_modes"] == ["ECO", "TOUR", "TURBO"]


def test_range_band_keeps_a_fraction_and_drops_a_trailing_zero():
    band = reachable_range_band(_bike_with_ranges(("A100M00040", 62.5), ("A100M00010", 40)))
    assert band["text"] == "40\u201362.5 km"


def test_range_band_keeps_the_higher_figure_when_two_modes_share_a_name():
    # Never seen on a real bike, but the band must not contradict its own
    # "ranges": two codes that map to the same display name collapse to the
    # higher figure, and min/max/modes are derived from what is listed.
    band = reachable_range_band(_bike_with_ranges(
        ("A100M0AUTO", 33), ("A100G0AUTO", 40), ("A100M00010", 27),
    ))
    assert band["ranges"] == {"AUTO": 40.0, "TURBO": 27.0}
    assert band["min_km"] == 27.0 and band["max_km"] == 40.0
    assert band["min_modes"] == ["TURBO"] and band["max_modes"] == ["AUTO"]
    assert band["text"] == "27\u201340 km"


def test_range_band_is_none_without_a_readable_range():
    assert reachable_range_band({}) is None
    assert reachable_range_band({"driveUnit": {}}) is None
    assert reachable_range_band({"driveUnit": {"activeAssistModes": []}}) is None
    # modes without a numeric reachableRange are skipped, like reachable_ranges()
    assert reachable_range_band(_bike_with_ranges(("A100M00040", None))) is None
    band = reachable_range_band(_bike_with_ranges(("A100M00040", None), ("A100M00010", 27)))
    assert band["text"] == "27 km"


def test_assist_mode_display_name_mapping_and_fallback():
    assert assist_mode_display_name("A100M00040") == "ECO"
    assert assist_mode_display_name("A100ECOP37") == "ECO+"
    assert assist_mode_display_name("A100MAAAA0") == "TOUR+"
    assert assist_mode_display_name("A100M00020") == "SPORT"
    assert assist_mode_display_name("A100EAAAB0") == "eMTB"
    assert assist_mode_display_name("A100MAAAB0") == "eMTB-shortcrank"
    # unknown code (no AUTO/ECOP substring) is returned unchanged
    assert assist_mode_display_name("A100M99999") == "A100M99999"
    assert assist_mode_display_name(None) is None


def test_assist_mode_display_name_gseries_and_heuristics():
    # Full G-series set (issue #37 + PR #38); suffixes differ from M-series.
    assert assist_mode_display_name("A100G0AUTO") == "AUTO"
    assert assist_mode_display_name("A100GAAAA0") == "TURBO"
    assert assist_mode_display_name("A100GAAAB0") == "eMTB"
    assert assist_mode_display_name("A100GAAAC0") == "TOUR"
    assert assist_mode_display_name("A100GAAAD0") == "ECO"
    assert assist_mode_display_name("A100GAAAF0") == "TOUR+"
    assert assist_mode_display_name("A100ECOP38") == "ECO+"
    assert assist_mode_display_name("A100MSPIC8") == "eMTB+"
    # Safe substring heuristics for unmapped codes that carry their own name.
    assert assist_mode_display_name("A100X0AUTO") == "AUTO"
    assert assist_mode_display_name("A100ECOP99") == "ECO+"
    # An unmapped code without a name substring stays raw (no false labelling).
    assert assist_mode_display_name("A100GZZZZ9") == "A100GZZZZ9"


def test_assist_mode_display_name_gaaae0_is_ambiguous_by_design():
    # issue #46: A100GAAAE0 was reported as SPORT on one real bike whose
    # active modes also included the distinct eMTB code A100GAAAB0, and as
    # eMTB on another real bike whose active modes did NOT include
    # A100GAAAB0 at all. Neither report is wrong - the same slot is reused
    # for eMTB when a bike's tune has no separate eMTB mode - so the result
    # must depend on sibling_codes, not a single fixed table entry.
    assert assist_mode_display_name(
        "A100GAAAE0", sibling_codes={"A100GAAAB0", "A100GAAAA0"}
    ) == "SPORT"
    assert assist_mode_display_name(
        "A100GAAAE0", sibling_codes={"A100GAAAD0", "A100GAAAF0", "A100GAAAA0"}
    ) == "eMTB"
    # Without sibling context we genuinely cannot tell - stay raw rather
    # than silently guess (a guess is wrong for one of the two real bikes).
    assert assist_mode_display_name("A100GAAAE0") == "A100GAAAE0"
    assert assist_mode_display_name("A100GAAAE0", sibling_codes=None) == "A100GAAAE0"


def test_reachable_ranges_resolves_gaaae0_per_bike():
    # The two real, conflicting bikes from issue #46, end to end through
    # reachable_ranges() rather than the unit directly.
    derlangemarkus_bike = {"driveUnit": {"activeAssistModes": [
        {"name": "A100GAAAB0", "reachableRange": 40},  # distinct eMTB present
        {"name": "A100GAAAE0", "reachableRange": 35},
    ]}}
    assert reachable_ranges(derlangemarkus_bike) == [
        {"name": "eMTB", "range_km": 40.0},
        {"name": "SPORT", "range_km": 35.0},
    ]

    crazy_joe28_bike = {"driveUnit": {"activeAssistModes": [
        {"name": "A100GAAAD0", "reachableRange": 60},
        {"name": "A100GAAAF0", "reachableRange": 45},
        {"name": "A100GAAAE0", "reachableRange": 32},  # no A100GAAAB0 sibling
        {"name": "A100GAAAA0", "reachableRange": 20},
    ]}}
    assert reachable_ranges(crazy_joe28_bike) == [
        {"name": "ECO", "range_km": 60.0},
        {"name": "TOUR+", "range_km": 45.0},
        {"name": "eMTB", "range_km": 32.0},
        {"name": "TURBO", "range_km": 20.0},
    ]


def test_assist_mode_display_name_sx_eseries():
    # Performance Line SX (E-series), reported by @surger13 in issue #37.
    assert assist_mode_display_name("A100E10040") == "ECO"
    assert assist_mode_display_name("A100E1AAA0") == "TOUR+"
    assert assist_mode_display_name("A100ESPNT0") == "SPRINT"
    assert assist_mode_display_name("A100E10010") == "TURBO"


def test_assist_mode_display_name_m3series():
    # M3-series drive units, reported by @johnlucajf in issue #37.
    assert assist_mode_display_name("A100M3AUTO") == "AUTO"
    assert assist_mode_display_name("A100M30020") == "TURBO"
    assert assist_mode_display_name("A100M3AAB0") == "eMTB"
    # More M3-series codes, a different drive unit revision than
    # @johnlucajf's (reported by @YarneThatsMe, issue #48).
    assert assist_mode_display_name("A100M30040") == "ECO"
    assert assist_mode_display_name("A100M3AAA0") == "TOUR+"


def test_assist_mode_display_name_m30010_is_ambiguous_by_design():
    # issue #48: A100M30010 was reported as TOUR on @johnlucajf's bike
    # (issue #37), whose active modes also included the distinct TURBO code
    # A100M30020, and as TURBO on @YarneThatsMe's bike, whose active modes
    # did NOT include A100M30020 at all - the same reused-slot pattern as
    # A100GAAAE0 (issue #46), so this must depend on sibling_codes too.
    assert assist_mode_display_name(
        "A100M30010", sibling_codes={"A100M3AUTO", "A100M30020", "A100M3AAB0"}
    ) == "TOUR"
    assert assist_mode_display_name(
        "A100M30010", sibling_codes={"A100M3AUTO", "A100M30040", "A100M3AAA0"}
    ) == "TURBO"
    # Without sibling context we genuinely cannot tell - stay raw rather
    # than silently guess (a guess is wrong for one of the two real bikes).
    assert assist_mode_display_name("A100M30010") == "A100M30010"
    assert assist_mode_display_name("A100M30010", sibling_codes=None) == "A100M30010"


def test_reachable_ranges_resolves_m30010_per_bike():
    # The two real, conflicting bikes from issues #37 and #48, end to end
    # through reachable_ranges() rather than the unit directly.
    johnlucajf_bike = {"driveUnit": {"activeAssistModes": [
        {"name": "A100M3AUTO", "reachableRange": 49},
        {"name": "A100M30020", "reachableRange": 20},  # distinct TURBO present
        {"name": "A100M3AAB0", "reachableRange": 55},
        {"name": "A100M30010", "reachableRange": 40},
    ]}}
    assert reachable_ranges(johnlucajf_bike) == [
        {"name": "AUTO", "range_km": 49.0},
        {"name": "TURBO", "range_km": 20.0},
        {"name": "eMTB", "range_km": 55.0},
        {"name": "TOUR", "range_km": 40.0},
    ]

    yarnethatsme_bike = {"driveUnit": {"activeAssistModes": [
        {"name": "A100M30040", "reachableRange": 64},
        {"name": "A100M3AAA0", "reachableRange": 49},
        {"name": "A100M3AUTO", "reachableRange": 49},
        {"name": "A100M30010", "reachableRange": 31},  # no A100M30020 sibling
    ]}}
    assert reachable_ranges(yarnethatsme_bike) == [
        {"name": "ECO", "range_km": 64.0},
        {"name": "TOUR+", "range_km": 49.0},
        {"name": "AUTO", "range_km": 49.0},
        {"name": "TURBO", "range_km": 31.0},
    ]


def test_assist_mode_display_name_topa451_codes():
    # Further motor variant codes, reported by @ToPa451 in issue #37.
    assert assist_mode_display_name("A100E34AA0") == "TOUR+"
    assert assist_mode_display_name("A100M40010") == "TURBO"


def test_assist_mode_display_name_rudi159_code():
    # BDU3360 Performance Line drive unit, reported by @rudi159 in issue #37.
    assert assist_mode_display_name("A100M30030") == "TOUR"


def test_assist_mode_display_name_weirdojules_code():
    # Same M40 drive unit family as A100M40010/A100M40040, reported by
    # @WeirdoJules in issue #37.
    assert assist_mode_display_name("A100M40020") == "SPORT"


def test_assist_mode_display_name_weirdojules_emtb_code():
    # E3-series drive unit, reported by @WeirdoJules in issue #37 as
    # "A100E3AABO" (trailing "O" corrected to digit "0", matching the
    # A100M3AAB0 eMTB pattern already in the table).
    assert assist_mode_display_name("A100E3AAB0") == "eMTB"


def test_assist_mode_display_name_cargo_line_code():
    # Cargo Line drive unit BDU374Y, reported by @jaakode in issue #37.
    assert assist_mode_display_name("A100E00009") == "CARGO"
    # and it comes through as a named range sensor, not as a raw code
    assert reachable_ranges({"driveUnit": {"activeAssistModes": [
        {"name": "A100E00009", "reachableRange": 55}]}}) == [
            {"name": "CARGO", "range_km": 55.0}]


def test_reachable_ranges_unknown_code_kept_raw():
    assert reachable_ranges({"driveUnit": {"activeAssistModes": [
        {"name": "A100M99999", "reachableRange": 42}]}}) == [
            {"name": "A100M99999", "range_km": 42.0}]


def test_reachable_ranges_skips_placeholder_and_missing():
    assert reachable_ranges({"driveUnit": {"activeAssistModes": [
        {"name": "0", "reachableRange": 1}, {"name": "A100M00040"}]}}) == []
    assert reachable_ranges({}) == []


def test_reachable_ranges_skips_non_numeric_range():
    assert reachable_ranges({"driveUnit": {"activeAssistModes": [
        {"name": "A100M00040", "reachableRange": "abc"}]}}) == []


def test_reachable_ranges_keeps_zero_range():
    assert reachable_ranges({"driveUnit": {"activeAssistModes": [
        {"name": "A100M00040", "reachableRange": 0}]}}) == [
            {"name": "ECO", "range_km": 0.0}]


def test_next_service_date_parses_iso():
    assert next_service_date(BIKE).year == 2026
    assert next_service_date({}) is None
    assert next_service_date({"serviceDue": {"date": "bogus"}}) is None


def test_next_service_date_parses_date_only():
    assert next_service_date({"serviceDue": {"date": "2026-09-15"}}).month == 9


# ---------------------------------------------------------------------------
# Bike Pass — theft_status / frame_number
# ---------------------------------------------------------------------------

def test_theft_status_no_logs_key_is_none():
    assert theft_status(None) is None
    assert theft_status({}) is None
    assert theft_status({"bikePasses": []}) is None


def test_theft_status_empty_list_not_reported():
    assert theft_status({"theftReportLogs": []}) == {
        "reported": False, "since": None, "latitude": None,
        "longitude": None, "address": None, "detected_at": None}


def test_theft_status_with_location_reported_with_coords():
    bp = {"theftReportLogs": [{
        "createdAt": "2026-01-01T10:00:00Z",
        "theftCaseEnteredAt": "2026-01-01T09:30:00Z",
        "location": {"latitude": 52.4, "longitude": 13.3,
                     "address": "Berlin", "detectedAt": "2026-01-01T08:00:00Z",
                     "horizontalAccuracy": 15}}]}
    assert theft_status(bp) == {
        "reported": True, "since": "2026-01-01T09:30:00Z",
        "latitude": 52.4, "longitude": 13.3, "address": "Berlin",
        "detected_at": "2026-01-01T08:00:00Z"}


def test_theft_status_picks_most_recent_by_created_at():
    bp = {"theftReportLogs": [
        {"createdAt": "2026-01-01T10:00:00Z",
         "theftCaseEnteredAt": "2026-01-01T10:00:00Z",
         "location": {"latitude": 1.0, "longitude": 1.0}},
        {"createdAt": "2026-03-01T10:00:00Z",
         "theftCaseEnteredAt": "2026-03-01T10:00:00Z",
         "location": {"latitude": 9.0, "longitude": 9.0}},
    ]}
    out = theft_status(bp)
    assert out["reported"] is True
    assert out["since"] == "2026-03-01T10:00:00Z"
    assert out["latitude"] == 9.0


def test_theft_status_log_without_location_reported_but_no_coords():
    bp = {"theftReportLogs": [{
        "createdAt": "2026-01-01T10:00:00Z",
        "theftCaseEnteredAt": "2026-01-01T09:30:00Z"}]}
    assert theft_status(bp) == {
        "reported": True, "since": "2026-01-01T09:30:00Z",
        "latitude": None, "longitude": None,
        "address": None, "detected_at": None}


def test_theft_status_falls_back_to_created_at_when_no_entered_at():
    bp = {"theftReportLogs": [{"createdAt": "2026-01-01T10:00:00Z"}]}
    assert theft_status(bp)["since"] == "2026-01-01T10:00:00Z"


def test_theft_status_non_list_logs_degrades_to_not_reported():
    assert theft_status({"theftReportLogs": {"weird": "dict"}}) == {
        "reported": False, "since": None, "latitude": None,
        "longitude": None, "address": None, "detected_at": None}


def test_theft_status_list_with_non_dict_elements_not_reported():
    assert theft_status({"theftReportLogs": ["not-a-dict", 123]}) == {
        "reported": False, "since": None, "latitude": None,
        "longitude": None, "address": None, "detected_at": None}


def test_theft_status_logs_key_absent_still_none():
    assert theft_status({"bikePasses": [{"frameNumber": "X"}]}) is None


def test_frame_number_present_and_absent():
    assert frame_number({"bikePasses": [{"frameNumber": "WBK123"}]}) == "WBK123"
    assert frame_number({"bikePasses": []}) is None
    assert frame_number({}) is None
    assert frame_number(None) is None


def test_bike_label_with_serial_disambiguates():
    bike = {"driveUnit": {"productName": "Performance Line CX", "serialNumber": "ABCD1234EF56"}}
    assert bike_label(bike) == "Performance Line CX (…EF56)"


def test_bike_label_without_serial_falls_back_to_name_only():
    assert bike_label({"driveUnit": {"productName": "Performance Line SX"}}) == "Performance Line SX"


def test_bike_label_missing_drive_unit_defaults_to_ebike():
    assert bike_label({}) == "eBike"
    assert bike_label({"driveUnit": None}) == "eBike"


# ---------------------------------------------------------------------------
# Service Book — battery_soh
# ---------------------------------------------------------------------------

def _battery_record(serial, created_at, soh, record_type="BATTERY_MEASUREMENT"):
    return {"id": serial + created_at, "type": record_type,
            "attributes": {"createdAt": created_at,
                "details": {"batteryMeasurement": {
                    "battery": {"serialNumber": serial, "partNumber": "PN",
                                "productName": "PowerTube"},
                    "measurement": {"fullChargeCycles": 100,
                        "measuredEnergyCapacity": 450,
                        "nominalEnergyCapacity": 500,
                        "measuredCapacityPercentage": soh,
                        "onBikeMeasurement": True}}}}}


def test_battery_soh_matching_serial_returns_fields():
    recs = {"serviceRecords": [_battery_record("ABC", "2026-01-01T00:00:00Z", 90)]}
    assert battery_soh(recs, "ABC") == {
        "soh_pct": 90, "measured_wh": 450, "nominal_wh": 500,
        "full_charge_cycles": 100, "measured_at": "2026-01-01T00:00:00Z"}


def test_battery_soh_non_matching_serial_is_none():
    recs = {"serviceRecords": [_battery_record("ABC", "2026-01-01T00:00:00Z", 90)]}
    assert battery_soh(recs, "XYZ") is None


def test_battery_soh_empty_or_none_is_none():
    assert battery_soh(None, "ABC") is None
    assert battery_soh({}, "ABC") is None
    assert battery_soh({"serviceRecords": []}, "ABC") is None


def test_battery_soh_newest_created_at_wins():
    recs = {"serviceRecords": [
        _battery_record("ABC", "2026-01-01T00:00:00Z", 90),
        _battery_record("ABC", "2026-05-01T00:00:00Z", 80),
    ]}
    assert battery_soh(recs, "ABC")["soh_pct"] == 80


def test_battery_soh_accepts_the_documented_bbp_measurement_type():
    # The Data Act documentation (the v1 appendix and the v2 spec alike) names
    # the record BBP_MEASUREMENT; 1.19.61 and earlier only looked for
    # BATTERY_MEASUREMENT, a name that is in neither.
    recs = {"serviceRecords": [
        _battery_record("ABC", "2026-01-01T00:00:00Z", 90, record_type="BBP_MEASUREMENT")]}
    assert battery_soh(recs, "ABC") == {
        "soh_pct": 90, "measured_wh": 450, "nominal_wh": 500,
        "full_charge_cycles": 100, "measured_at": "2026-01-01T00:00:00Z"}


def test_battery_soh_newest_wins_across_both_type_names():
    recs = {"serviceRecords": [
        _battery_record("ABC", "2026-01-01T00:00:00Z", 90, record_type="BATTERY_MEASUREMENT"),
        _battery_record("ABC", "2026-05-01T00:00:00Z", 80, record_type="BBP_MEASUREMENT"),
        _battery_record("ABC", "2026-03-01T00:00:00Z", 85, record_type="BATTERY_MEASUREMENT"),
    ]}
    assert battery_soh(recs, "ABC")["soh_pct"] == 80


def test_battery_soh_ignores_records_of_other_types():
    recs = {"serviceRecords": [
        _battery_record("ABC", "2026-01-01T00:00:00Z", 90, record_type="INSPECTION"),
        _battery_record("ABC", "2026-02-01T00:00:00Z", 91, record_type="CUSTOMER_REPORT"),
    ]}
    assert battery_soh(recs, "ABC") is None


# ---------------------------------------------------------------------------
# Service Book — customer report based functions
# ---------------------------------------------------------------------------

def _customer_record(created_at, components, next_service=None):
    cr = {"bike": {"components": components}}
    if next_service is not None:
        cr["nextServiceInformation"] = next_service
    return {"id": created_at, "type": "CUSTOMER_REPORT",
            "attributes": {"createdAt": created_at,
                "details": {"customerReport": cr}}}


def test_software_update_available_any_true():
    recs = {"serviceRecords": [_customer_record("2026-01-01T00:00:00Z", [
        {"softwareUpdateAvailable": False}, {"softwareUpdateAvailable": True}])]}
    assert software_update_available(recs) is True


def test_software_update_available_none_true_is_false():
    recs = {"serviceRecords": [_customer_record("2026-01-01T00:00:00Z", [
        {"softwareUpdateAvailable": False}, {"softwareUpdateAvailable": False}])]}
    assert software_update_available(recs) is False


def test_software_update_available_no_report_is_none():
    assert software_update_available(None) is None
    assert software_update_available({}) is None
    assert software_update_available({"serviceRecords": []}) is None
    assert software_update_available({"serviceRecords": [
        _battery_record("ABC", "2026-01-01T00:00:00Z", 90)]}) is None


def test_software_update_available_uses_newest_report():
    recs = {"serviceRecords": [
        _customer_record("2026-01-01T00:00:00Z", [{"softwareUpdateAvailable": True}]),
        _customer_record("2026-05-01T00:00:00Z", [{"softwareUpdateAvailable": False}]),
    ]}
    assert software_update_available(recs) is False


def test_special_states_distinct_excluding_none():
    recs = {"serviceRecords": [_customer_record("2026-01-01T00:00:00Z", [
        {"highestSpecialState": "NONE"},
        {"highestSpecialState": "STOLEN"},
        {"highestSpecialState": "LOCKED"},
        {"highestSpecialState": "STOLEN"},
    ])]}
    assert special_states(recs) == ["STOLEN", "LOCKED"]


def test_special_states_no_report_is_empty():
    assert special_states(None) == []
    assert special_states({}) == []
    assert special_states({"serviceRecords": []}) == []
    assert special_states({"serviceRecords": [_customer_record(
        "2026-01-01T00:00:00Z", [{"highestSpecialState": "NONE"}])]}) == []


def test_next_service_info_present():
    recs = {"serviceRecords": [_customer_record("2026-01-01T00:00:00Z", [],
        next_service={"daysNextService": 30, "metersNextService": 500000,
                      "updatedAt": "2026-01-01T00:00:00Z"})]}
    assert next_service_info(recs) == {
        "days": 30, "meters": 500000, "updated_at": "2026-01-01T00:00:00Z"}


def test_next_service_info_absent():
    assert next_service_info(None) is None
    assert next_service_info({}) is None
    assert next_service_info({"serviceRecords": []}) is None
    assert next_service_info({"serviceRecords": [_customer_record(
        "2026-01-01T00:00:00Z", [])]}) is None


# ---------------------------------------------------------------------------
# Tier-3 — assist_mode_stats
# ---------------------------------------------------------------------------

def _customer_report_with_chart(created_at, chart_data):
    return {"id": created_at, "type": "CUSTOMER_REPORT",
            "attributes": {"createdAt": created_at,
                "details": {"customerReport": {
                    "statistics": {"chartData": chart_data}}}}}


def test_assist_mode_stats_two_modes():
    recs = {"serviceRecords": [_customer_report_with_chart(
        "2026-01-01T00:00:00Z", [
            {"distanceValue": 60000, "energyValue": 500, "displayName": "Eco"},
            {"distanceValue": 30000, "energyValue": 800, "displayName": "Turbo"},
        ])]}
    assert assist_mode_stats(recs) == [
        {"name": "Eco", "distance_km": 60.0, "energy_wh": 500},
        {"name": "Turbo", "distance_km": 30.0, "energy_wh": 800},
    ]


def test_assist_mode_stats_skips_missing_display_name_and_non_dict():
    recs = {"serviceRecords": [_customer_report_with_chart(
        "2026-01-01T00:00:00Z", [
            {"distanceValue": 60000, "energyValue": 500, "displayName": "Eco"},
            {"distanceValue": 10000, "energyValue": 100},
            "not-a-dict",
        ])]}
    assert assist_mode_stats(recs) == [
        {"name": "Eco", "distance_km": 60.0, "energy_wh": 500}]


def _customer_report_with_bike_chart(created_at, chart_data, flat_chart=None):
    report = {"bike": {"statistics": {"chartData": chart_data}}}
    if flat_chart is not None:
        report["statistics"] = {"chartData": flat_chart}
    return {"id": created_at, "type": "CUSTOMER_REPORT",
            "attributes": {"createdAt": created_at,
                "details": {"customerReport": report}}}


def test_assist_mode_stats_reads_the_documented_bike_path():
    # Bosch's Data Act overview (1.0.1, 2025-09-05) nests the chart under
    # customerReport.bike.statistics, like the components next to it.
    recs = {"serviceRecords": [_customer_report_with_bike_chart(
        "2026-01-01T00:00:00Z", [
            {"distanceValue": 42000, "energyValue": 300, "displayName": "Tour"},
        ])]}
    assert assist_mode_stats(recs) == [
        {"name": "Tour", "distance_km": 42.0, "energy_wh": 300}]


def test_assist_mode_stats_prefers_the_bike_path_over_the_flat_one():
    recs = {"serviceRecords": [_customer_report_with_bike_chart(
        "2026-01-01T00:00:00Z",
        [{"distanceValue": 1000, "energyValue": 10, "displayName": "Eco"}],
        flat_chart=[{"distanceValue": 9000, "energyValue": 90,
                     "displayName": "Turbo"}])]}
    assert assist_mode_stats(recs) == [
        {"name": "Eco", "distance_km": 1.0, "energy_wh": 10}]


def test_assist_mode_stats_no_report_is_empty():
    assert assist_mode_stats(None) == []
    assert assist_mode_stats({}) == []
    assert assist_mode_stats({"serviceRecords": []}) == []
    assert assist_mode_stats({"serviceRecords": [_customer_report_with_chart(
        "2026-01-01T00:00:00Z", [])]}) == []


def test_assist_mode_stats_non_numeric_distance_is_none():
    recs = {"serviceRecords": [_customer_report_with_chart(
        "2026-01-01T00:00:00Z", [
            {"distanceValue": "oops", "energyValue": 100,
             "displayName": "Eco"},
        ])]}
    assert assist_mode_stats(recs) == [
        {"name": "Eco", "distance_km": None, "energy_wh": 100}]


# ---------------------------------------------------------------------------
# Tier-3 — last_service
# ---------------------------------------------------------------------------

def _service_record(created_at, dealer="Bike Shop", odometer=2000000,
                    rec_type="MAINTENANCE"):
    attrs = {"createdAt": created_at, "bikeDealer": {"name": dealer}}
    if odometer is not None:
        attrs["odometerValue"] = odometer
    return {"id": created_at, "type": rec_type, "attributes": attrs}


def test_last_service_newest_wins_with_fields():
    recs = {"serviceRecords": [
        _service_record("2026-01-01T00:00:00Z", "Old Shop", 1000000),
        _service_record("2026-05-01T00:00:00Z", "New Shop", 2500000,
                        rec_type="CUSTOMER_REPORT"),
    ]}
    assert last_service(recs) == {
        "date": "2026-05-01T00:00:00Z", "dealer": "New Shop",
        "odometer_km": 2500.0}


def test_last_service_missing_odometer_is_none():
    recs = {"serviceRecords": [
        _service_record("2026-01-01T00:00:00Z", "Shop", odometer=None)]}
    assert last_service(recs) == {
        "date": "2026-01-01T00:00:00Z", "dealer": "Shop",
        "odometer_km": None}


def test_last_service_empty_is_none():
    assert last_service(None) is None
    assert last_service({}) is None
    assert last_service({"serviceRecords": []}) is None


# ---------------------------------------------------------------------------
# Tier-3 — component_inventory
# ---------------------------------------------------------------------------

def test_component_inventory_full_bike():
    bike = {
        "headUnit": {"productName": "Kiox 300"},
        "remoteControl": {"productName": "LED Remote"},
        "connectModule": {"productName": "ConnectModule"},
        "antiLockBrakeSystems": [{"productName": "ABS"}],
    }
    assert component_inventory(bike) == {
        "head_unit": "Kiox 300", "remote_control": "LED Remote",
        "connect_module": "ConnectModule", "has_abs": True}


def test_component_inventory_no_abs():
    assert component_inventory({"antiLockBrakeSystems": []}) == {
        "head_unit": None, "remote_control": None,
        "connect_module": None, "has_abs": False}


def test_component_inventory_missing_components():
    assert component_inventory({"headUnit": {"productName": "Kiox"}}) == {
        "head_unit": "Kiox", "remote_control": None,
        "connect_module": None, "has_abs": False}


def test_component_inventory_empty_dict():
    assert component_inventory({}) == {
        "head_unit": None, "remote_control": None,
        "connect_module": None, "has_abs": False}


# ---------------------------------------------------------------------------
# Tier-3 — max_altitude
# ---------------------------------------------------------------------------

def test_max_altitude_list_of_points():
    assert max_altitude([
        {"altitude": 100.2}, {"altitude": 350.7}, {"altitude": 80}]) == 350.7


def test_max_altitude_dict_wrapper():
    assert max_altitude({"activityDetails": [
        {"altitude": 100}, {"altitude": 250.55}]}) == 250.6


def test_max_altitude_skips_non_numeric_and_missing():
    assert max_altitude([
        {"altitude": "high"}, {"foo": "bar"}, {"altitude": 42}]) == 42.0


def test_max_altitude_empty_or_none_is_none():
    assert max_altitude(None) is None
    assert max_altitude([]) is None
    assert max_altitude({"activityDetails": []}) is None
    assert max_altitude([{"altitude": "x"}, {"foo": 1}]) is None


if __name__ == "__main__":
    for name, fn in sorted(globals().items()):
        if name.startswith("test_") and callable(fn):
            fn()
            print(f"PASS {name}")
    print("ALL TESTS PASSED")
