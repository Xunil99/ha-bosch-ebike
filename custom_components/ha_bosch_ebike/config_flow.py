"""Config flow for the Bosch eBike integration.

Uses Home Assistant's built-in OAuth2 helper with PKCE (public client, no
secret). The user only enters their Client-ID; login happens via the normal
"Authorize" redirect through https://my.home-assistant.io/redirect/oauth - no
manual copying of authorization codes.

Tokens are stored in the same shape the API client/coordinator already expect
(``client_id`` + ``access_token`` + ``refresh_token``), so existing entries
created with the older manual flow keep working without migration.
"""

from __future__ import annotations

import logging
from typing import Any

import voluptuous as vol

from homeassistant.config_entries import (
    SOURCE_REAUTH,
    ConfigEntry,
    ConfigFlowResult,
    OptionsFlow,
)
from homeassistant.core import callback

try:
    from homeassistant.data_entry_flow import section
except ImportError:  # Home Assistant before 2024.8: no collapsible sections
    section = None
from homeassistant.helpers import device_registry as dr
from homeassistant.helpers.config_entry_oauth2_flow import (
    AbstractOAuth2FlowHandler,
    LocalOAuth2ImplementationWithPkce,
)
from homeassistant.helpers.selector import (
    EntitySelector,
    EntitySelectorConfig,
)

from .const import (
    DOMAIN,
    CONF_CLIENT_ID,
    CONF_LIVE_ODOMETER_ENTITY,
    CONF_LIVE_SOC_ENTITY,
    CONF_LIVE_SENSORS,
    CONF_KC_IDP_HINT,
    CONF_SYSTEM,
    SYSTEM_SMART,
    SYSTEM_BES2,
    SYSTEM_COBI,
    AUTH_URL,
    TOKEN_URL,
    OAUTH_SCOPE,
    FLOW_PORTAL_URL,
    BES2_PORTAL_URL,
    authorize_params,
    entry_unique_id,
)
from .device_lookup import device_for_bike
from .entry_title import unique_title
from .live_webhook import (
    CONF_LIVE_HISTORY,
    CONF_LIVE_WEBHOOK,
    CONF_LIVE_WEBHOOK_ID,
    deep_link,
)
from .profile_extra import bike_label

_LOGGER = logging.getLogger(__name__)

# Collapsed section of the COBI credentials step holding the login hint.
CONF_ADVANCED = "advanced"


class BoschPkceImplementation(LocalOAuth2ImplementationWithPkce):
    """PKCE OAuth2 implementation with the scope and hint of the chosen system."""

    @property
    def name(self) -> str:
        return "Bosch eBike"

    @property
    def extra_authorize_data(self) -> dict[str, Any]:
        # Scope and Keycloak hint come from SYSTEM_AUTH in const.py (eBike
        # System 2 logs in through the eBike Connect identity provider, COBI
        # asks for offline_access). Must keep the parent's PKCE params.
        data = dict(getattr(self, "_auth_params", None) or {"scope": OAUTH_SCOPE})
        data.update(super().extra_authorize_data)
        return data


class BoschEBikeConfigFlow(AbstractOAuth2FlowHandler, domain=DOMAIN):
    """Handle the OAuth2 config flow for Bosch eBike."""

    DOMAIN = DOMAIN
    VERSION = 1

    def __init__(self) -> None:
        super().__init__()
        self._client_id: str | None = None
        self._system: str = SYSTEM_SMART
        # COBI only: a login hint the user typed (advanced mode), else None.
        self._kc_idp_hint: str | None = None

    @property
    def logger(self) -> logging.Logger:
        return _LOGGER

    @staticmethod
    @callback
    def async_get_options_flow(config_entry: ConfigEntry) -> OptionsFlow:
        """Return the options flow handler (live BLE sensor wiring)."""
        return BoschEBikeOptionsFlowHandler()

    @property
    def _portal_url(self) -> str:
        """Data Act portal link for the chosen system.

        Smart System users register via SingleKey ID; eBike System 2 users
        register via the eBike Connect login, which is a different URL.
        """
        return BES2_PORTAL_URL if self._system == SYSTEM_BES2 else FLOW_PORTAL_URL

    async def async_step_user(
        self, user_input: dict[str, Any] | None = None
    ) -> ConfigFlowResult:
        """Step 1: choose the eBike system (Smart System or eBike System 2)."""
        # Pass portal_url even though the menu step's own text does not use it:
        # if a stale/cached translation still carries the old {portal_url}
        # description on this step, this prevents a MISSING_VALUE crash.
        return self.async_show_menu(
            step_id="user",
            menu_options=["smart_system", "ebike_system_2", "cobi"],
            description_placeholders={"portal_url": self._portal_url},
        )

    async def async_step_smart_system(
        self, user_input: dict[str, Any] | None = None
    ) -> ConfigFlowResult:
        """Smart System (BES3) selected."""
        self._system = SYSTEM_SMART
        return await self.async_step_credentials()

    async def async_step_ebike_system_2(
        self, user_input: dict[str, Any] | None = None
    ) -> ConfigFlowResult:
        """eBike System 2 (BES2 / eBike Connect) selected."""
        self._system = SYSTEM_BES2
        return await self.async_step_credentials()

    async def async_step_cobi(
        self, user_input: dict[str, Any] | None = None
    ) -> ConfigFlowResult:
        """COBI (SmartphoneHub with the COBI.Bike app) selected."""
        self._system = SYSTEM_COBI
        return await self.async_step_credentials()

    async def async_step_credentials(
        self, user_input: dict[str, Any] | None = None
    ) -> ConfigFlowResult:
        """Enter the Client-ID, then start the OAuth login.

        COBI also offers the Keycloak login hint in a collapsed section, so a
        tester can try another login route without a new release. A section
        rather than "advanced mode": Home Assistant 2026.10 deprecates
        show_advanced_options and always answers True during that period.
        """
        if user_input is not None:
            self._client_id = user_input[CONF_CLIENT_ID].strip()
            if self._system == SYSTEM_COBI:
                advanced = user_input.get(CONF_ADVANCED) or {}
                hint = advanced.get(CONF_KC_IDP_HINT) or user_input.get(CONF_KC_IDP_HINT)
                self._kc_idp_hint = (hint or "").strip() or None
            await self.async_set_unique_id(
                entry_unique_id(self._system, self._client_id)
            )
            self._abort_if_unique_id_configured()
            self._register_impl(self._client_id)
            return await self.async_step_pick_implementation()

        schema: dict[Any, Any] = {vol.Required(CONF_CLIENT_ID): str}
        if self._system == SYSTEM_COBI:
            if section is not None:
                schema[vol.Optional(CONF_ADVANCED)] = section(
                    vol.Schema({vol.Optional(CONF_KC_IDP_HINT): str}),
                    {"collapsed": True},
                )
            else:
                schema[vol.Optional(CONF_KC_IDP_HINT)] = str
        return self.async_show_form(
            step_id="credentials",
            data_schema=vol.Schema(schema),
            description_placeholders={"portal_url": self._portal_url},
        )

    async def async_step_reauth(
        self, entry_data: dict[str, Any]
    ) -> ConfigFlowResult:
        """Re-authenticate an existing entry (e.g. refresh token expired)."""
        self._client_id = entry_data.get(CONF_CLIENT_ID)
        self._system = entry_data.get(CONF_SYSTEM, SYSTEM_SMART)
        # A login hint stored with a COBI entry applies to the new login too.
        self._kc_idp_hint = entry_data.get(CONF_KC_IDP_HINT)
        return await self.async_step_reauth_confirm()

    async def async_step_reauth_confirm(
        self, user_input: dict[str, Any] | None = None
    ) -> ConfigFlowResult:
        """Confirm re-auth, then re-run the OAuth login with the Client-ID shown.

        The stored Client-ID is offered and can be replaced. That matters when
        Bosch no longer knows the app ("Client not found" at the login, issue
        #98): the user registers a new app in the portal and continues with its
        Client-ID, and the entry keeps all its entities.
        """
        errors: dict[str, str] = {}
        if user_input is not None:
            client_id = (user_input.get(CONF_CLIENT_ID) or "").strip() or (
                self._client_id or ""
            ).strip()
            if client_id and self._used_by_another_entry(client_id):
                errors["base"] = "already_configured"
            elif client_id:
                self._client_id = client_id
                self._register_impl(client_id)
                return await self.async_step_pick_implementation()
        suggested = (user_input or {}).get(CONF_CLIENT_ID, self._client_id or "")
        return self.async_show_form(
            step_id="reauth_confirm",
            data_schema=vol.Schema(
                {
                    vol.Required(
                        CONF_CLIENT_ID, description={"suggested_value": suggested}
                    ): str
                }
            ),
            errors=errors,
            description_placeholders={"portal_url": self._portal_url},
        )

    def _used_by_another_entry(self, client_id: str) -> bool:
        """Whether another entry of this integration already uses the Client-ID.

        COBI and the other two systems may share a Client-ID (one portal app
        for one SingleKey ID), so a Client-ID only collides within the same
        group: the unique id says so for current entries, the system stored
        in the data for entries from before unique ids existed.
        """
        own_entry_id = self._get_reauth_entry().entry_id
        wanted = entry_unique_id(self._system, client_id)
        is_cobi = self._system == SYSTEM_COBI
        return any(
            entry.entry_id != own_entry_id
            and (
                entry.unique_id == wanted
                or (
                    entry.data.get(CONF_CLIENT_ID) == client_id
                    and (entry.data.get(CONF_SYSTEM) == SYSTEM_COBI) == is_cobi
                )
            )
            for entry in self.hass.config_entries.async_entries(DOMAIN)
        )

    def _register_impl(self, client_id: str) -> None:
        """Register a fresh PKCE implementation for the given Client-ID.

        The implementation carries scope and Keycloak hint of the chosen
        system (SYSTEM_AUTH in const.py); a hint stored with a COBI entry
        takes precedence.
        """
        impl = BoschPkceImplementation(
            self.hass, DOMAIN, client_id, AUTH_URL, TOKEN_URL
        )
        impl._auth_params = authorize_params(self._system, self._kc_idp_hint)
        self.async_register_implementation(self.hass, impl)

    async def async_oauth_create_entry(
        self, data: dict[str, Any]
    ) -> ConfigFlowResult:
        """Store tokens in the legacy shape so the API client keeps working.

        HA hands us ``data["token"]`` (access_token, refresh_token, expires_at,
        ...). We flatten the bits the existing API client/coordinator read,
        which keeps backward compatibility with entries from the old flow.
        """
        token = data.get("token", {})
        entry_data = {
            CONF_CLIENT_ID: self._client_id,
            CONF_SYSTEM: self._system,
            "access_token": token.get("access_token"),
            "refresh_token": token.get("refresh_token"),
        }
        if self._system == SYSTEM_COBI and self._kc_idp_hint:
            entry_data[CONF_KC_IDP_HINT] = self._kc_idp_hint

        # Re-auth: update the existing entry in place instead of creating a new
        # one. The new values are merged over the old data (data= alone would
        # replace everything else stored there), and the unique id follows the
        # Client-ID, which the user may have replaced.
        if self.source == SOURCE_REAUTH:
            reauth_entry = self._get_reauth_entry()
            return self.async_update_reload_and_abort(
                reauth_entry,
                unique_id=entry_unique_id(self._system, self._client_id),
                data={**reauth_entry.data, **entry_data},
            )

        # The first free "Bosch eBike", "Bosch eBike 2", ...: a second account
        # would otherwise be indistinguishable from the first in device names
        # and in the card's account picker. The user can rename the entry.
        title = unique_title(
            "Bosch COBI" if self._system == SYSTEM_COBI else "Bosch eBike",
            (entry.title for entry in self.hass.config_entries.async_entries(DOMAIN)),
        )
        return self.async_create_entry(title=title, data=entry_data)


class BoschEBikeOptionsFlowHandler(OptionsFlow):
    """Options flow: optional wiring of live BLE sensors for tour enrichment.

    If a bike's odometer/SoC fields are left empty, the integration keeps the
    cloud-derived behavior for that bike. When set, the coordinator queries
    the HA recorder for these sensors at every tour's start and end and uses
    the deltas as ground truth for distance and consumption.

    Multi-bike accounts (issue #44): a single ESP32 LDI bridge can only ever
    be paired to one physical bike, so the account-wide flat option from
    before this fix could not tell two bikes' bridges apart. This flow walks
    every bike on the account as its own step (step_id "bike", reused per
    bike - HA calls the matching ``async_step_<id>`` for whichever step is
    currently shown, regardless of how many times the same id is shown), and
    saves the result nested by bike_id under ``CONF_LIVE_SENSORS``. Existing
    single-bike accounts that already had the old flat option keep working
    unchanged (see ``BoschEBikeCoordinator.live_odometer_entity``/
    ``live_soc_entity`` for the fallback) until they save this flow once,
    which is when they transparently move onto the new per-bike storage.

    Note: we deliberately do NOT override ``__init__`` for ``config_entry``
    - the framework sets that automatically since HA 2024.11. We DO need an
    ``__init__`` for the wizard's own walk-through state.
    """

    def __init__(self) -> None:
        self._bikes: list[dict[str, Any]] = []
        self._bike_index: int = 0
        self._live_sensors: dict[str, dict[str, Any]] = {}
        self._unassigned: list[dict[str, Any]] = []
        self._activity_index: int = 0
        self._activity_assignments: dict[str, str] = {}

    @staticmethod
    def _entity_schema(suggested: dict[str, Any]) -> vol.Schema:
        sensor_selector = EntitySelector(
            EntitySelectorConfig(domain="sensor", multiple=False)
        )
        return vol.Schema(
            {
                vol.Optional(
                    CONF_LIVE_ODOMETER_ENTITY,
                    description={
                        "suggested_value": suggested.get(CONF_LIVE_ODOMETER_ENTITY)
                    },
                ): sensor_selector,
                vol.Optional(
                    CONF_LIVE_SOC_ENTITY,
                    description={
                        "suggested_value": suggested.get(CONF_LIVE_SOC_ENTITY)
                    },
                ): sensor_selector,
            }
        )

    def _store_step_result(self, user_input: dict[str, Any]) -> None:
        bike_id = self._bikes[self._bike_index]["id"]
        cleaned: dict[str, Any] = {}
        for key in (CONF_LIVE_ODOMETER_ENTITY, CONF_LIVE_SOC_ENTITY):
            value = user_input.get(key)
            if isinstance(value, str) and value.strip():
                cleaned[key] = value.strip()
        if cleaned:
            self._live_sensors[bike_id] = cleaned
        else:
            self._live_sensors.pop(bike_id, None)

    async def _async_show_bike_step(self) -> ConfigFlowResult:
        _LOGGER.debug(
            "Options flow show_bike_step: bike_index=%d of %d bike(s)",
            self._bike_index, len(self._bikes),
        )
        if self._bike_index >= len(self._bikes):
            _LOGGER.debug("Options flow finishing (no more bikes to show)")
            # Keep every other option (the EBikeData webhook switch, for
            # one); only the pre-#44 flat keys are dropped, since they now
            # live per bike under CONF_LIVE_SENSORS.
            options = {
                k: v
                for k, v in (self.config_entry.options or {}).items()
                if k not in (CONF_LIVE_ODOMETER_ENTITY, CONF_LIVE_SOC_ENTITY)
            }
            options[CONF_LIVE_SENSORS] = self._live_sensors
            return self.async_create_entry(title="", data=options)
        bike = self._bikes[self._bike_index]
        label = self._display_name_for_bike(bike)
        # Issue #44 follow-up: two bikes sharing the same drive-unit model
        # produced near-identical step titles/descriptions (only a serial
        # suffix differed), which a real multi-bike user described as "the
        # exact same generic description text" - easy to mistake for the
        # form not advancing at all. A step counter makes this unmistakable
        # regardless of naming; only shown when there is more than one bike
        # to walk through.
        if len(self._bikes) > 1:
            label = f"{label} (bike {self._bike_index + 1} of {len(self._bikes)})"
        _LOGGER.debug(
            "Options flow showing step for bike_id=%s label=%r", bike["id"], label
        )
        return self.async_show_form(
            step_id="bike",
            data_schema=self._entity_schema(self._live_sensors.get(bike["id"], {})),
            description_placeholders={"bike_name": label},
        )

    def _display_name_for_bike(self, bike: dict[str, Any]) -> str:
        """Prefer the user's own device name over the generic drive-unit
        label, if they renamed the bike's device (issue #44 follow-up).
        Falls back to bike_label() when the device is not yet registered
        or was never renamed.
        """
        registry = dr.async_get(self.hass)
        device = device_for_bike(
            registry, DOMAIN, bike["id"], self.config_entry.entry_id
        )
        if device and (device.name_by_user or device.name):
            return device.name_by_user or device.name
        return bike_label(bike)

    async def async_step_init(
        self, user_input: dict[str, Any] | None = None
    ) -> ConfigFlowResult:
        """Discover the account's bikes, then start the per-bike wizard."""
        coordinator = self.hass.data.get(DOMAIN, {}).get(self.config_entry.entry_id)
        bikes = coordinator.data.get("bikes", []) if coordinator and coordinator.data else []
        self._bikes = [b for b in bikes if b.get("id")]
        self._bike_index = 0

        # Debug-only (issue #44 follow-up): a report of the wizard not
        # showing a per-bike step despite a confirmed multi-bike account,
        # with clean WARNING-level logs, gave no visibility into how many
        # bikes this discovery actually found. Enable debug logging for
        # custom_components.ha_bosch_ebike.config_flow to see this.
        _LOGGER.debug(
            "Options flow init: coordinator=%s, coordinator.data=%s, "
            "raw bikes=%d, bikes with id=%d, bike ids=%s",
            coordinator is not None,
            coordinator.data is not None if coordinator else None,
            len(bikes),
            len(self._bikes),
            [b.get("id") for b in self._bikes],
        )

        current = self.config_entry.options or {}
        self._live_sensors = {
            bid: dict(cfg)
            for bid, cfg in (current.get(CONF_LIVE_SENSORS) or {}).items()
        }
        # Single-bike account still on the pre-#44 flat option: seed the
        # wizard from it so the field does not appear to have been cleared.
        # Saving the form migrates it onto the per-bike storage below.
        if not self._live_sensors and len(self._bikes) == 1:
            legacy = {
                key: current.get(key)
                for key in (CONF_LIVE_ODOMETER_ENTITY, CONF_LIVE_SOC_ENTITY)
                if current.get(key)
            }
            if legacy:
                self._live_sensors[self._bikes[0]["id"]] = legacy

        # Issue #47 follow-up: offer manual bike-assignment for activities
        # the automatic attribution could not match, capped to keep a single
        # options-flow run from turning into an unbounded step-walk.
        self._unassigned = (
            coordinator.data.get("unassigned_activities", [])
            if coordinator and coordinator.data
            else []
        )[:25]
        self._activity_index = 0
        self._activity_assignments = {}

        menu = ["live_sensors"]
        if self._live_webhook_offered():
            menu.append("live_webhook")
        if self._unassigned:
            menu.append("assign_activities")
        if len(menu) == 1:
            return await self._async_show_bike_step()

        return self.async_show_menu(step_id="init", menu_options=menu)

    def _live_webhook_offered(self) -> bool:
        """EBikeData live data exist for the Smart System only."""
        return (
            self.config_entry.data.get(CONF_SYSTEM, SYSTEM_SMART) == SYSTEM_SMART
            and bool(self.config_entry.data.get(CONF_LIVE_WEBHOOK_ID))
        )

    async def async_step_live_webhook(
        self, user_input: dict[str, Any] | None = None
    ) -> ConfigFlowResult:
        """Switch the EBikeData webhook on or off and show its URL."""
        from .live_hub import (
            async_dismiss_url_notification,
            async_show_url_notification,
            async_webhook_urls,
            history_unsupported_text,
            supports_state_timestamp,
        )

        webhook_id = self.config_entry.data[CONF_LIVE_WEBHOOK_ID]
        current = self.config_entry.options or {}
        enabled_before = bool(current.get(CONF_LIVE_WEBHOOK))
        # The "History ..." sensors: offered only where Home Assistant can
        # write a state with a time of its own; they count only with the
        # live data switched on.
        history_possible = supports_state_timestamp()
        history_before = bool(current.get(CONF_LIVE_HISTORY))
        if user_input is not None:
            enabled = bool(user_input.get(CONF_LIVE_WEBHOOK))
            history = (
                enabled
                and history_possible
                and bool(user_input.get(CONF_LIVE_HISTORY))
            )
            if enabled and not enabled_before:
                await async_show_url_notification(
                    self.hass, self.config_entry.entry_id, webhook_id
                )
            elif not enabled:
                async_dismiss_url_notification(self.hass, self.config_entry.entry_id)
            return self.async_create_entry(
                title="",
                data={
                    **current,
                    CONF_LIVE_WEBHOOK: enabled,
                    CONF_LIVE_HISTORY: history,
                },
            )

        # The cloudhook is only created once the user switched it on.
        urls = await async_webhook_urls(
            self.hass, webhook_id, create_cloudhook=enabled_before
        )
        best = urls["cloud_url"] or urls["url"]
        schema: dict[Any, Any] = {
            vol.Optional(CONF_LIVE_WEBHOOK, default=enabled_before): bool
        }
        if history_possible:
            schema[vol.Optional(CONF_LIVE_HISTORY, default=history_before)] = bool
        return self.async_show_form(
            step_id="live_webhook",
            data_schema=vol.Schema(schema),
            description_placeholders={
                "url": urls["url"] or "-",
                "cloud_url": urls["cloud_url"] or "-",
                "deep_link": deep_link(best) if best else "-",
                "history_support": (
                    ""
                    if history_possible
                    else history_unsupported_text(self.hass.config.language)
                ),
            },
        )

    async def async_step_live_sensors(
        self, user_input: dict[str, Any] | None = None
    ) -> ConfigFlowResult:
        """Menu target: continue into the existing per-bike BLE-sensor wizard."""
        return await self._async_show_bike_step()

    async def async_step_assign_activities(
        self, user_input: dict[str, Any] | None = None
    ) -> ConfigFlowResult:
        """One step per currently-unassigned activity; step_id is reused,
        advancing an internal index, mirroring async_step_bike."""
        if user_input is not None:
            activity = self._unassigned[self._activity_index]
            bike_id = user_input.get("bike_id")
            if bike_id:
                self._activity_assignments[activity["id"]] = bike_id
            self._activity_index += 1
        return await self._async_show_activity_step()

    async def _async_show_activity_step(self) -> ConfigFlowResult:
        if self._activity_index >= len(self._unassigned):
            if self._activity_assignments:
                coordinator = self.hass.data.get(DOMAIN, {}).get(
                    self.config_entry.entry_id
                )
                if coordinator:
                    await coordinator.async_assign_activities(
                        self._activity_assignments
                    )
            return self.async_create_entry(
                title="", data=self.config_entry.options or {}
            )

        activity = self._unassigned[self._activity_index]
        bike_choices = {
            b["id"]: self._display_name_for_bike(b) for b in self._bikes
        }

        return self.async_show_form(
            step_id="assign_activities",
            data_schema=vol.Schema({vol.Optional("bike_id"): vol.In(bike_choices)}),
            description_placeholders={
                "date": str(activity.get("date") or "?"),
                "title": str(activity.get("title") or "Unnamed ride"),
                "position": str(self._activity_index + 1),
                "total": str(len(self._unassigned)),
            },
        )

    async def async_step_bike(
        self, user_input: dict[str, Any] | None = None
    ) -> ConfigFlowResult:
        """One step per bike; step_id is reused, advancing an internal index."""
        if user_input is not None:
            self._store_step_result(user_input)
            self._bike_index += 1
        return await self._async_show_bike_step()
