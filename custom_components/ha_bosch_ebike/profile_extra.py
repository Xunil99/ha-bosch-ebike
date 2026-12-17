"""Pure parsers for additional Bosch Data Act / Smart System fields.

Kept dependency-free and side-effect-free so they can be unit-tested
without a Home Assistant runtime (mirrors range_estimate.py).
"""
from __future__ import annotations

from datetime import datetime
from typing import Any


def _get(d: Any, *keys: str, default: Any = None) -> Any:
    cur = d
    for k in keys:
        if not isinstance(cur, dict):
            return default
        cur = cur.get(k)
    return cur if cur is not None else default


# Bosch returns the assist mode in ``activeAssistModes[].name`` as an internal
# application code (e.g. "A100M00030"), not the name shown on the display.
# Mapping verified against a Bosch DiagnosticTool 3 dealer report
# ("Modes d'assistance", code -> "Désignation complète").
ASSIST_MODE_NAMES: dict[str, str] = {
    # M-series drive units (verified via a Bosch DiagnosticTool 3 report).
    "A100M00040": "ECO",
    "A100ECOP37": "ECO+",
    "A100M00030": "TOUR",
    "A100MAAAA0": "TOUR+",
    "A100M00020": "SPORT",
    "A100M00010": "TURBO",
    "A100M0AUTO": "AUTO",
    "A100EAAAB0": "eMTB",
    "A100MSPIC7": "eMTB+",
    "A100MSPIC8": "eMTB+",
    "A100MAAAB0": "eMTB-shortcrank",
    # G-series drive units (reported by users, issue #37). Note the suffixes
    # do NOT map across series — A100GAAAA0 is TURBO while A100MAAAA0 is TOUR+.
    "A100G0AUTO": "AUTO",
    "A100GAAAA0": "TURBO",
    "A100GAAAD0": "ECO",
    "A100ECOP38": "ECO+",
    "A100GAAAC0": "TOUR",
    "A100GAAAF0": "TOUR+",
    "A100GAAAB0": "eMTB",
    # A100GAAAE0 is intentionally NOT in this table - see the sibling_codes
    # handling in assist_mode_display_name() below (issue #46).
    # E-series Performance Line SX (reported by @surger13, issue #37). "SPRINT"
    # expanded from the tester's "SPRNT" abbreviation (code ...SPNT...).
    "A100E10040": "ECO",
    "A100E1AAA0": "TOUR+",
    "A100ESPNT0": "SPRINT",
    "A100E10010": "TURBO",
    # M3-series drive units (reported by @johnlucajf, issue #37).
    "A100M3AUTO": "AUTO",
    "A100M30020": "TURBO",
    "A100M3AAB0": "eMTB",
    # A100M30010 is intentionally NOT in this table - see the sibling_codes
    # handling in assist_mode_display_name() below (issue #48).
    # Further motor variant codes (reported by @ToPa451, issue #37).
    "A100E34AA0": "TOUR+",
    "A100M40010": "TURBO",
    # More M3-series codes, a different drive unit revision than
    # @johnlucajf's (reported by @YarneThatsMe, issue #48).
    "A100M30040": "ECO",
    "A100M3AAA0": "TOUR+",
    # Same M40 drive unit family as A100M40010 above, Bosch Performance Line
    # (reported by @jeroen011091, issue #37).
    "A100M40040": "ECO",
    # Same M40 drive unit family (reported by @WeirdoJules, issue #37).
    "A100M40020": "SPORT",
    # Bosch Performance Line, drive unit BDU3360 (reported by @rudi159,
    # issue #37).
    "A100M30030": "TOUR",
    # E3-series drive unit, same "...AAB0" eMTB slot as A100M3AAB0 above
    # (reported by @WeirdoJules, issue #37, as "A100E3AABO"; the trailing
    # "O" is a typo for digit "0" - no other code in this table ends in a
    # literal letter "O", and the corrected code fits the established
    # AAB0-for-eMTB pattern exactly).
    "A100E3AAB0": "eMTB",
    # Cargo Line drive unit BDU374Y: the dedicated CARGO mode (reported by
    # @jaakode, issue #37).
    "A100E00009": "CARGO",
}


def assist_mode_display_name(code: Any, sibling_codes: set[str] | None = None) -> Any:
    """Map a Bosch assist-mode application code to its display name.

    The Data Act API exposes only the internal code (no display name), and the
    codes differ across motor generations (M-series, G-series, …), so the table
    above can never be exhaustive (issue #37). After the exact lookup we apply
    two SAFE heuristics for the only codes that literally carry their own name
    (``…AUTO…`` and ``…ECOP…`` -> ECO+); everything else falls back to the raw
    code so an unknown mode still shows something instead of disappearing.

    ``A100GAAAE0`` is a genuinely ambiguous exception (issue #46): one real
    bike reported it as SPORT while its active modes also included the
    distinct eMTB code ``A100GAAAB0``; another real bike reported it as eMTB,
    and that bike's active modes did NOT include ``A100GAAAB0`` at all - the
    same slot is apparently reused for eMTB on tunes that have no separate
    eMTB mode. ``sibling_codes`` (the OTHER codes active on the same bike,
    see :func:`reachable_ranges`) disambiguates: SPORT if a distinct eMTB
    code is also present, eMTB otherwise. Without that context we cannot
    tell, so we fall back to the raw code rather than silently guessing -
    a guess would be wrong for one of the two real reports we already have.

    ``A100M30010`` is the same kind of reused-slot ambiguity (issue #48):
    @johnlucajf's bike (issue #37) had it active alongside the distinct
    TURBO code ``A100M30020``, meaning TOUR there. @YarneThatsMe's bike
    (issue #48) does not have ``A100M30020`` active at all, and confirmed
    via the Bosch Flow app that ``A100M30010`` means TURBO on that drive
    unit revision. Disambiguated the same way as ``A100GAAAE0``: TOUR if
    ``A100M30020`` is also present, TURBO otherwise.
    """
    if not isinstance(code, str):
        return code
    if code == "A100GAAAE0":
        if sibling_codes is not None:
            return "SPORT" if "A100GAAAB0" in sibling_codes else "eMTB"
        return code
    if code == "A100M30010":
        if sibling_codes is not None:
            return "TOUR" if "A100M30020" in sibling_codes else "TURBO"
        return code
    mapped = ASSIST_MODE_NAMES.get(code)
    if mapped is not None:
        return mapped
    upper = code.upper()
    if "AUTO" in upper:
        return "AUTO"
    if "ECOP" in upper:
        return "ECO+"
    return code


def reachable_ranges(bike: dict) -> list[dict]:
    """Bosch per-assist-mode reachable range (in API order), km.

    The API delivers ``reachableRange`` already in KILOMETRES (verified
    against real bike data, issue #35) — the OpenAPI example suggesting
    metres is misleading. The value is therefore used as-is, NOT /1000.

    ``activeAssistModes[].name`` is an internal application code; it is
    mapped to the display name (ECO/TOUR/TURBO/eMTB+ ...) via
    :data:`ASSIST_MODE_NAMES`.
    """
    modes = _get(bike, "driveUnit", "activeAssistModes", default=[]) or []
    sibling_codes = {m.get("name") for m in modes if isinstance(m, dict) and m.get("name")}
    out: list[dict] = []
    for m in modes:
        name = m.get("name")
        rng = m.get("reachableRange")
        if not name or name == "0" or not isinstance(rng, (int, float)):
            continue
        out.append({"name": assist_mode_display_name(name, sibling_codes),
                    "range_km": round(rng, 1)})
    return out


def _km_text(value: float) -> str:
    """62.0 -> "62", 62.5 -> "62.5" (reachable_ranges() rounds to one decimal)."""
    text = f"{value:.1f}"
    return text[:-2] if text.endswith(".0") else text


def reachable_range_band(bike: dict) -> dict | None:
    """Bosch's reachable range across all assist modes as one band, km.

    The Flow app shows it as "40 to 84 km (Turbo to Eco)": the lowest and the
    highest of the per-mode figures from :func:`reachable_ranges`. Without it
    a rider who wants one answer to "how far can I get" has to compare four
    sensors. Like them it follows the bike's last sync, so it can trail the
    app by a few kilometres.

    ``text`` is what the sensor shows ("37\u201380 km", or "60 km" when all modes
    agree). ``min_modes`` / ``max_modes`` name every mode at either end, since
    ties are common (eMTB and Turbo often report the same figure). ``ranges``
    keeps every mode in API order; two modes that share a display name keep
    the higher figure. None when the bike reports no per-mode range (eBike
    System 2, or nothing yet).
    """
    ranges = reachable_ranges(bike)
    if not ranges:
        return None
    by_mode: dict[str, float] = {}
    for r in ranges:
        by_mode[r["name"]] = max(r["range_km"], by_mode.get(r["name"], r["range_km"]))
    lo = min(by_mode.values())
    hi = max(by_mode.values())
    text = (
        f"{_km_text(lo)} km" if lo == hi else f"{_km_text(lo)}\u2013{_km_text(hi)} km"
    )
    return {
        "min_km": lo,
        "max_km": hi,
        "text": text,
        "min_modes": [name for name, km in by_mode.items() if km == lo],
        "max_modes": [name for name, km in by_mode.items() if km == hi],
        "ranges": by_mode,
    }


def next_service_date(bike: dict) -> datetime | None:
    """Parse serviceDue.date (handles trailing Z); None if missing/unparseable."""
    raw = _get(bike, "serviceDue", "date")
    if not raw:
        return None
    try:
        return datetime.fromisoformat(str(raw).replace("Z", "+00:00"))
    except (ValueError, TypeError):
        return None


# ---------------------------------------------------------------------------
# Bike Pass — GET /bike-pass/smart-system/v1/bike-passes
# ---------------------------------------------------------------------------

def theft_status(bike_pass: dict | None) -> dict | None:
    """Theft state from the most recent theftReportLogs entry.

    Returns None when bike_pass is falsy or has no theftReportLogs key
    (unknown / not fetched). Empty list -> not reported. Otherwise reports
    the newest entry (by createdAt) with its location (location optional).
    """
    if not bike_pass or "theftReportLogs" not in bike_pass:
        return None
    logs = [e for e in (bike_pass.get("theftReportLogs") or [])
            if isinstance(e, dict)]
    if not logs:
        return {"reported": False, "since": None, "latitude": None,
                "longitude": None, "address": None, "detected_at": None}
    newest = max(logs, key=lambda e: str(_get(e, "createdAt", default="")))
    loc = newest.get("location")
    loc = loc if isinstance(loc, dict) else {}
    since = newest.get("theftCaseEnteredAt") or newest.get("createdAt")
    return {
        "reported": True,
        "since": str(since) if since is not None else None,
        "latitude": _get(loc, "latitude"),
        "longitude": _get(loc, "longitude"),
        "address": _get(loc, "address"),
        "detected_at": _get(loc, "detectedAt"),
    }


def frame_number(bike_pass: dict | None) -> str | None:
    """First bikePasses[0].frameNumber, else None."""
    passes = _get(bike_pass, "bikePasses", default=[]) or []
    if not passes:
        return None
    return _get(passes[0], "frameNumber")


def bike_label(bike: dict) -> str:
    """Human-readable label for a bike (issue #44: disambiguate per-bike UI).

    Falls back to the drive unit's product name; when a serial number is
    available, its last 4 characters are appended so two identically-modeled
    bikes on the same account are still distinguishable.
    """
    drive = _get(bike, "driveUnit", default={}) or {}
    name = drive.get("productName") or bike.get("productName") or "eBike"
    serial = drive.get("serialNumber")
    if serial:
        return f"{name} (…{serial[-4:]})"
    return name


# ---------------------------------------------------------------------------
# Digital Service Book — GET /service-book/smart-system/{v2,v1}/service-records
# ---------------------------------------------------------------------------

def _newest_record(service_records: dict | None, record_type: str) -> dict | None:
    """Newest serviceRecords entry of the given type by attributes.createdAt."""
    recs = _get(service_records, "serviceRecords", default=[]) or []
    matching = [r for r in recs if isinstance(r, dict)
                and r.get("type") == record_type]
    if not matching:
        return None
    return max(matching,
               key=lambda r: str(_get(r, "attributes", "createdAt", default="")))


# Record type of a dealer's battery capacity measurement. The Data Act
# documentation names it BBP_MEASUREMENT (the v1 appendix and the v2 spec
# alike). Up to 1.19.61 this looked for BATTERY_MEASUREMENT, a name that is in
# neither, so the state of health sensors could never fill. Both are accepted:
# the old name costs nothing.
_BATTERY_MEASUREMENT_TYPES = ("BBP_MEASUREMENT", "BATTERY_MEASUREMENT")


def battery_soh(service_records: dict | None, serial: str) -> dict | None:
    """Newest battery measurement record for the given battery serialNumber."""
    recs = _get(service_records, "serviceRecords", default=[]) or []
    matching = [
        r for r in recs
        if isinstance(r, dict) and r.get("type") in _BATTERY_MEASUREMENT_TYPES
        and _get(r, "attributes", "details", "batteryMeasurement",
                 "battery", "serialNumber") == serial
    ]
    if not matching:
        return None
    rec = max(matching,
              key=lambda r: str(_get(r, "attributes", "createdAt", default="")))
    meas = _get(rec, "attributes", "details", "batteryMeasurement",
                "measurement", default={}) or {}
    return {
        "soh_pct": meas.get("measuredCapacityPercentage"),
        "measured_wh": meas.get("measuredEnergyCapacity"),
        "nominal_wh": meas.get("nominalEnergyCapacity"),
        "full_charge_cycles": meas.get("fullChargeCycles"),
        "measured_at": _get(rec, "attributes", "createdAt"),
    }


def _newest_customer_components(service_records: dict | None) -> list | None:
    """Components of the newest CUSTOMER_REPORT, or None if no report."""
    rec = _newest_record(service_records, "CUSTOMER_REPORT")
    if rec is None:
        return None
    return _get(rec, "attributes", "details", "customerReport",
                "bike", "components", default=[]) or []


def software_update_available(service_records: dict | None) -> bool | None:
    """True if any component in the newest CUSTOMER_REPORT has an update.

    False if a report exists but no component flags one; None if no report.
    """
    components = _newest_customer_components(service_records)
    if components is None:
        return None
    return any(c.get("softwareUpdateAvailable") is True
               for c in components if isinstance(c, dict))


def special_states(service_records: dict | None) -> list[str]:
    """Distinct highestSpecialState values (!= "NONE") from newest report."""
    components = _newest_customer_components(service_records)
    if not components:
        return []
    out: list[str] = []
    for c in components:
        if not isinstance(c, dict):
            continue
        state = c.get("highestSpecialState")
        if state and state != "NONE" and state not in out:
            out.append(state)
    return out


def next_service_info(service_records: dict | None) -> dict | None:
    """nextServiceInformation from the newest CUSTOMER_REPORT, or None."""
    rec = _newest_record(service_records, "CUSTOMER_REPORT")
    if rec is None:
        return None
    info = _get(rec, "attributes", "details", "customerReport",
                "nextServiceInformation")
    if not info:
        return None
    return {
        "days": info.get("daysNextService"),
        "meters": info.get("metersNextService"),
        "updated_at": info.get("updatedAt"),
    }


# ---------------------------------------------------------------------------
# Tier-3 — assist-mode stats, last service, component inventory, max altitude
# ---------------------------------------------------------------------------

def assist_mode_stats(service_records: dict | None) -> list[dict]:
    """Per-assist-mode distance/energy from the newest CUSTOMER_REPORT chart.

    Reads customerReport.bike.statistics.chartData[] as documented in Bosch's
    Data Act overview (1.0.1), else the flat customerReport.statistics path
    read so far: no real report has confirmed either. Returns
    name/distance_km/energy_wh in order, skipping entries without a
    displayName. [] if no report / no chartData.
    """
    rec = _newest_record(service_records, "CUSTOMER_REPORT")
    if rec is None:
        return []
    report = _get(rec, "attributes", "details", "customerReport", default={})
    chart = (_get(report, "bike", "statistics", "chartData", default=None)
             or _get(report, "statistics", "chartData", default=[]) or [])
    out: list[dict] = []
    for entry in chart:
        if not isinstance(entry, dict):
            continue
        name = entry.get("displayName")
        if not name:
            continue
        distance = entry.get("distanceValue")
        distance_km = round(distance / 1000, 1) if isinstance(
            distance, (int, float)) and not isinstance(distance, bool) else None
        out.append({
            "name": name,
            "distance_km": distance_km,
            "energy_wh": entry.get("energyValue"),
        })
    return out


def last_service(service_records: dict | None) -> dict | None:
    """Newest serviceRecords entry (any type) by attributes.createdAt.

    Returns date/dealer/odometer_km, or None if there are no records.
    """
    recs = _get(service_records, "serviceRecords", default=[]) or []
    matching = [r for r in recs if isinstance(r, dict)]
    if not matching:
        return None
    rec = max(matching,
              key=lambda r: str(_get(r, "attributes", "createdAt", default="")))
    odo = _get(rec, "attributes", "odometerValue")
    return {
        "date": _get(rec, "attributes", "createdAt"),
        "dealer": _get(rec, "attributes", "bikeDealer", "name"),
        "odometer_km": round(odo / 1000, 1) if isinstance(odo, (int, float))
        else None,
    }


def component_inventory(bike: dict) -> dict:
    """Component product names + ABS presence from a bike-profile object."""
    abs_systems = bike.get("antiLockBrakeSystems") if isinstance(bike, dict) \
        else None
    return {
        "head_unit": _get(bike, "headUnit", "productName"),
        "remote_control": _get(bike, "remoteControl", "productName"),
        "connect_module": _get(bike, "connectModule", "productName"),
        "has_abs": bool(isinstance(abs_systems, list) and abs_systems),
    }


def max_altitude(details: dict | None) -> float | None:
    """Max numeric altitude (m, 1 decimal) across activity points, or None."""
    if isinstance(details, dict):
        points = details.get("activityDetails") or []
    elif isinstance(details, list):
        points = details
    else:
        return None
    alts = [p.get("altitude") for p in points if isinstance(p, dict)]
    numeric = [a for a in alts if isinstance(a, (int, float))
               and not isinstance(a, bool)]
    if not numeric:
        return None
    return round(max(numeric), 1)
