"""Webhook receiver for the EBikeData live data (experimental).

The parsing lives in live_webhook.py (no Home Assistant imports). This module
registers the webhook of one config entry, keeps the latest live state per
bike, re-arms the 10-minute timeout and tells the "Live ..." entities about
changes through the dispatcher.
"""
from __future__ import annotations

from dataclasses import dataclass
from datetime import datetime
from http import HTTPStatus
import logging
from typing import Any, Callable

from aiohttp import web

from homeassistant.components import webhook
from homeassistant.config_entries import ConfigEntry
from homeassistant.core import CALLBACK_TYPE, HomeAssistant, callback
from homeassistant.helpers.dispatcher import async_dispatcher_send
from homeassistant.helpers.event import async_call_later
from homeassistant.util import dt as dt_util

from .const import DOMAIN
from .live_webhook import (
    PAYLOAD_VERSION,
    TIMEOUT_SECONDS,
    LivePayload,
    PayloadError,
    deep_link,
    parse_body,
    resolve_bike,
    webhook_path,
)

_LOGGER = logging.getLogger(__name__)


@dataclass
class BikeLiveState:
    """What the last messages for one bike said."""

    status: str | None = None
    sample: dict[str, Any] | None = None
    location: dict[str, float] | None = None
    last_received: datetime | None = None
    sent_at: datetime | None = None
    sample_time: datetime | None = None
    app_version: str | None = None
    # Set when TIMEOUT_SECONDS passed without a message, cleared by the next.
    expired: bool = False


def signal_for(entry_id: str, bike_id: str) -> str:
    return f"{DOMAIN}_live_{entry_id}_{bike_id}"


class LiveHub:
    """The webhook of one config entry and the live state of its bikes."""

    def __init__(
        self, hass: HomeAssistant, entry: ConfigEntry, coordinator: Any, webhook_id: str
    ) -> None:
        self.hass = hass
        self.entry = entry
        self.coordinator = coordinator
        self.webhook_id = webhook_id
        self.states: dict[str, BikeLiveState] = {}
        self._timers: dict[str, CALLBACK_TYPE] = {}
        self._registered = False
        self._warned_version = False
        self._warned_guess = False
        self._warned_status = False
        # Set by the device_tracker platform: creates the "Live-Standort"
        # tracker of a bike the first time a location arrives for it.
        self.add_location_tracker: Callable[[str], None] | None = None
        self.trackers: set[str] = set()

    def bike_ids(self) -> list[str]:
        data = self.coordinator.data or {}
        return [b["id"] for b in data.get("bikes", []) or [] if b.get("id")]

    def state(self, bike_id: str) -> BikeLiveState:
        return self.states.get(bike_id) or BikeLiveState()

    @callback
    def async_start(self) -> None:
        webhook.async_register(
            self.hass,
            DOMAIN,
            "Bosch eBike: EBikeData live data",
            self.webhook_id,
            self._async_handle_webhook,
            local_only=False,
            allowed_methods=["POST"],
        )
        self._registered = True

    @callback
    def async_stop(self) -> None:
        if self._registered:
            webhook.async_unregister(self.hass, self.webhook_id)
            self._registered = False
        for cancel in self._timers.values():
            cancel()
        self._timers.clear()

    async def _async_handle_webhook(
        self, hass: HomeAssistant, webhook_id: str, request: Any
    ) -> web.Response:
        try:
            payload = parse_body(await request.text())
        except PayloadError as err:
            _LOGGER.debug("EBikeData webhook: rejected payload (%s)", err)
            return web.json_response(
                {"ok": False, "error": str(err)}, status=HTTPStatus.BAD_REQUEST
            )
        self.async_apply(payload)
        return web.json_response({"ok": True})

    @callback
    def async_apply(self, payload: LivePayload) -> None:
        """Store a parsed payload for its bike and notify the entities."""
        if payload.version > PAYLOAD_VERSION and not self._warned_version:
            self._warned_version = True
            _LOGGER.info(
                "EBikeData sends live data version %s; this version of the "
                "integration understands version %s and uses the fields it knows",
                payload.version, PAYLOAD_VERSION,
            )
        if payload.unknown_status and not self._warned_status:
            self._warned_status = True
            _LOGGER.info(
                "EBikeData sent an unknown live status %r, treated as active",
                payload.unknown_status,
            )
        bike_id, guessed = resolve_bike(payload.bike_id, self.bike_ids())
        if bike_id is None:
            _LOGGER.debug("EBikeData webhook: no bike on this entry, payload dropped")
            return
        if guessed and not self._warned_guess:
            self._warned_guess = True
            _LOGGER.info(
                "EBikeData live data without a matching bike id (%s); "
                "shown on the first bike of the account (%s)",
                payload.bike_id, bike_id,
            )

        state = self.states.setdefault(bike_id, BikeLiveState())
        state.status = payload.status
        state.expired = False
        state.last_received = dt_util.utcnow()
        state.sent_at = payload.sent_at
        state.app_version = payload.app_version
        if payload.sample is not None:
            state.sample = payload.sample
            state.sample_time = payload.sample_time
        if payload.location is not None:
            state.location = payload.location

        self._arm_timeout(bike_id)
        if (
            payload.location is not None
            and bike_id not in self.trackers
            and self.add_location_tracker is not None
        ):
            self.add_location_tracker(bike_id)
        async_dispatcher_send(self.hass, signal_for(self.entry.entry_id, bike_id))

    def _arm_timeout(self, bike_id: str) -> None:
        if cancel := self._timers.pop(bike_id, None):
            cancel()

        @callback
        def _expired(_now: datetime) -> None:
            self._timers.pop(bike_id, None)
            self.states.setdefault(bike_id, BikeLiveState()).expired = True
            async_dispatcher_send(self.hass, signal_for(self.entry.entry_id, bike_id))

        self._timers[bike_id] = async_call_later(self.hass, TIMEOUT_SECONDS, _expired)


async def async_webhook_urls(
    hass: HomeAssistant, webhook_id: str, *, create_cloudhook: bool
) -> dict[str, str | None]:
    """The URLs the app can post to: Home Assistant's own and the cloudhook.

    The cloudhook (Home Assistant Cloud) is optional; every error is silent.
    """
    from homeassistant.helpers.network import NoURLAvailableError, get_url

    local = None
    for kwargs in ({"prefer_external": True}, {"allow_external": False}):
        try:
            local = get_url(hass, **kwargs) + webhook_path(webhook_id)
            break
        except NoURLAvailableError:
            continue

    cloud_url = None
    if create_cloudhook and "cloud" in hass.config.components:
        try:
            from homeassistant.components import cloud

            if cloud.async_active_subscription(hass):
                cloud_url = await cloud.async_get_or_create_cloudhook(hass, webhook_id)
        except Exception as err:  # noqa: BLE001 - optional, never fail the flow
            _LOGGER.debug("EBikeData webhook: no cloudhook (%s)", err)
    return {"url": local, "cloud_url": cloud_url}


async def async_delete_cloudhook(hass: HomeAssistant, webhook_id: str) -> None:
    if "cloud" not in hass.config.components:
        return
    try:
        from homeassistant.components import cloud

        await cloud.async_delete_cloudhook(hass, webhook_id)
    except Exception:  # noqa: BLE001 - nothing to clean up, or no cloud
        pass


def _qr_svg_data_uri(text: str) -> str | None:
    """A QR code as an SVG data URI, if PyQRCode is installed.

    PyQRCode is no requirement of this integration. Home Assistant installs it
    for HomeKit and for two-factor authentication; without it there is no QR.
    """
    try:
        import base64
        import io

        import pyqrcode  # type: ignore[import-not-found]
    except ImportError:
        return None
    try:
        buffer = io.BytesIO()
        pyqrcode.create(text).svg(
            buffer, scale=4, module_color="#000", background="#FFF"
        )
        encoded = base64.b64encode(buffer.getvalue()).decode("ascii")
    except Exception:  # noqa: BLE001
        return None
    return f"data:image/svg+xml;base64,{encoded}"


_NOTIFICATION_TEXT = {
    "de": {
        "title": "Bosch eBike: Live-Daten von EBikeData",
        "intro": "Der Empfang der Live-Daten ist eingeschaltet (experimentell). "
        "Trage diese Adresse in EBikeData ein (Einstellungen, Home Assistant):",
        "cloud": "Über Home Assistant Cloud (auch unterwegs):",
        "link": "Auf dem iPhone in EBikeData öffnen",
        "qr": "Oder scanne den QR-Code in EBikeData:",
        "none": "Home Assistant kennt keine eigene Adresse. Lege unter "
        "Einstellungen, System, Netzwerk eine URL fest und öffne die Optionen erneut.",
    },
    "en": {
        "title": "Bosch eBike: live data from EBikeData",
        "intro": "Receiving live data is switched on (experimental). Enter this "
        "address in EBikeData (Settings, Home Assistant):",
        "cloud": "Through Home Assistant Cloud (also on the road):",
        "link": "Open in EBikeData on the iPhone",
        "qr": "Or scan the QR code in EBikeData:",
        "none": "Home Assistant has no URL of its own. Set one under Settings, "
        "System, Network and open the options again.",
    },
    "nl": {
        "title": "Bosch eBike: livegegevens van EBikeData",
        "intro": "Het ontvangen van livegegevens staat aan (experimenteel). Vul dit "
        "adres in EBikeData in (Instellingen, Home Assistant):",
        "cloud": "Via Home Assistant Cloud (ook onderweg):",
        "link": "Op de iPhone in EBikeData openen",
        "qr": "Of scan de QR-code in EBikeData:",
        "none": "Home Assistant heeft geen eigen URL. Stel er een in onder "
        "Instellingen, Systeem, Netwerk en open de opties opnieuw.",
    },
    "cs": {
        "title": "Bosch eBike: živá data z EBikeData",
        "intro": "Příjem živých dat je zapnutý (experimentální). Zadejte tuto "
        "adresu v EBikeData (Nastavení, Home Assistant):",
        "cloud": "Přes Home Assistant Cloud (i na cestách):",
        "link": "Otevřít v EBikeData na iPhonu",
        "qr": "Nebo naskenujte QR kód v EBikeData:",
        "none": "Home Assistant nemá vlastní URL. Nastavte ji v Nastavení, "
        "Systém, Síť a otevřete možnosti znovu.",
    },
}


def notification_id(entry_id: str) -> str:
    return f"{DOMAIN}_live_webhook_{entry_id}"


def build_notification(language: str | None, urls: dict[str, str | None]) -> tuple[str, str]:
    """Title and markdown of the "here is your URL" notification."""
    texts = _NOTIFICATION_TEXT.get((language or "en")[:2], _NOTIFICATION_TEXT["en"])
    local, cloud_url = urls.get("url"), urls.get("cloud_url")
    best = cloud_url or local
    if not best:
        return texts["title"], texts["none"]
    lines = [texts["intro"], ""]
    if local:
        lines += [f"`{local}`", ""]
    if cloud_url:
        lines += [texts["cloud"], "", f"`{cloud_url}`", ""]
    lines += [f"[{texts['link']}]({deep_link(best)})", ""]
    qr = _qr_svg_data_uri(best)
    if qr:
        lines += [texts["qr"], "", f"![QR]({qr})"]
    return texts["title"], "\n".join(lines).strip()


async def async_show_url_notification(
    hass: HomeAssistant, entry_id: str, webhook_id: str
) -> None:
    from homeassistant.components import persistent_notification

    urls = await async_webhook_urls(hass, webhook_id, create_cloudhook=True)
    title, message = await hass.async_add_executor_job(
        build_notification, hass.config.language, urls
    )
    persistent_notification.async_create(
        hass, message, title=title, notification_id=notification_id(entry_id)
    )


@callback
def async_dismiss_url_notification(hass: HomeAssistant, entry_id: str) -> None:
    from homeassistant.components import persistent_notification

    persistent_notification.async_dismiss(hass, notification_id(entry_id))
