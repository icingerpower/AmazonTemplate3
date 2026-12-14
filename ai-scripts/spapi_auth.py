#!/usr/bin/env python3
"""
Reusable Amazon SP-API LWA authentication helper for AI operational scripts.

Mirrors the credential resolution used by AmazonTemplate3's C++ SettingsTable
and common/secrets/SecretStore:
  1. Sensitive keys (LWA client ID/secret, EU/NA/JP refresh tokens) are read
     from the desktop Secret Service over D-Bus (`org.freedesktop.secrets`)
     under attributes {"application": "AmazonTemplate3", "account": <key>}.
  2. Non-sensitive Seller IDs (and legacy fallback values) are read from
     `~/Dropbox/freelancers/projects/workingDirectory/amazonTemplate3/settings.ini`.

Never prints or logs secret values.
"""

from __future__ import annotations

import configparser
import os
import re
from dataclasses import dataclass
from typing import Dict, Optional

import dbus
import requests


SECRET_APP = "AmazonTemplate3"
DEFAULT_SETTINGS_INI = os.path.expanduser(
    "~/Dropbox/freelancers/projects/workingDirectory/amazonTemplate3/settings.ini"
)
LWA_TOKEN_URL = "https://api.amazon.com/auth/o2/token"

# Marketplace catalog matching AmazonTemplate3/AmazonMarketplace.cpp + TR (EU).
MARKETPLACES = {
    # EU
    "UK": ("A1F83G8C2ARO7P", "EU", "sellingpartnerapi-eu.amazon.com", "en_GB"),
    "DE": ("A1PA6795UKMFR9", "EU", "sellingpartnerapi-eu.amazon.com", "de_DE"),
    "FR": ("A13V1IB3VIYZZH", "EU", "sellingpartnerapi-eu.amazon.com", "fr_FR"),
    "ES": ("A1RKKUPIHCS9HS", "EU", "sellingpartnerapi-eu.amazon.com", "es_ES"),
    "IT": ("APJ6JRA9NG5V4",  "EU", "sellingpartnerapi-eu.amazon.com", "it_IT"),
    "NL": ("A1805IZSGTT6HS", "EU", "sellingpartnerapi-eu.amazon.com", "nl_NL"),
    "SE": ("A2NODRKZP88ZB9", "EU", "sellingpartnerapi-eu.amazon.com", "sv_SE"),
    "PL": ("A1C3SOZRARQ6R3", "EU", "sellingpartnerapi-eu.amazon.com", "pl_PL"),
    "BE": ("AMEN7PMS3EDWL",  "EU", "sellingpartnerapi-eu.amazon.com", "nl_BE"),
    "IE": ("A28R8C7NBKEWEA", "EU", "sellingpartnerapi-eu.amazon.com", "en_IE"),
    "TR": ("A33AVAJ2PDY3EV", "EU", "sellingpartnerapi-eu.amazon.com", "tr_TR"),
    # Middle East (EU SP-API host, separate per-account Seller IDs & LWA refresh tokens)
    "AE": ("A2VIGQ35RCS4UG", "AE", "sellingpartnerapi-eu.amazon.com", "en_AE"),
    "SA": ("A17E79C6D8DWNP", "SA", "sellingpartnerapi-eu.amazon.com", "ar_AE"),
    # NA
    "US": ("ATVPDKIKX0DER",  "NA", "sellingpartnerapi-na.amazon.com", "en_US"),
    "CA": ("A2EUQ1WTGCTBG2", "NA", "sellingpartnerapi-na.amazon.com", "en_CA"),
    "MX": ("A1AM78C64UM0Y8", "NA", "sellingpartnerapi-na.amazon.com", "es_MX"),
    # JP
    "JP": ("A1VC38T7YXB528", "JP", "sellingpartnerapi-fe.amazon.com", "ja_JP"),
}


def get_keyring_secret(account: str, app: str = SECRET_APP) -> Optional[str]:
    """Read a secret from org.freedesktop.secrets over D-Bus without logging it."""
    bus = dbus.SessionBus()
    svc = dbus.Interface(
        bus.get_object("org.freedesktop.secrets", "/org/freedesktop/secrets"),
        "org.freedesktop.Secret.Service",
    )
    _, session = svc.OpenSession("plain", dbus.String("", variant_level=1))
    unlocked, locked = svc.SearchItems({"application": app, "account": account})
    paths = list(unlocked) or list(locked)
    if not paths:
        return None
    if not unlocked:
        svc.Unlock([paths[0]])
    item = dbus.Interface(
        bus.get_object("org.freedesktop.secrets", paths[0]),
        "org.freedesktop.Secret.Item",
    )
    sec = item.GetSecret(session)
    return bytes(sec[2]).decode("utf-8")


def store_keyring_secret(account: str, secret: str, app: str = SECRET_APP) -> None:
    """Store a secret in org.freedesktop.secrets matching common/secrets/SecretStore.cpp."""
    bus = dbus.SessionBus()
    svc = dbus.Interface(
        bus.get_object("org.freedesktop.secrets", "/org/freedesktop/secrets"),
        "org.freedesktop.Secret.Service",
    )
    _, session = svc.OpenSession("plain", dbus.String("", variant_level=1))
    default_path = "/org/freedesktop/secrets/aliases/default"
    svc.Unlock([default_path])
    coll = dbus.Interface(
        bus.get_object("org.freedesktop.secrets", default_path),
        "org.freedesktop.Secret.Collection",
    )
    properties = dbus.Dictionary(
        {
            "org.freedesktop.Secret.Item.Label": dbus.String(f"{app}: {account}"),
            "org.freedesktop.Secret.Item.Attributes": dbus.Dictionary(
                {"application": app, "account": account}, signature="ss"
            ),
        },
        signature="sv",
    )
    sec_struct = dbus.Struct(
        (
            dbus.ObjectPath(session),
            dbus.ByteArray(b""),
            dbus.ByteArray(secret.encode("utf-8")),
            dbus.String("text/plain; charset=utf8"),
        ),
        signature=None,
    )
    coll.CreateItem(properties, sec_struct, dbus.Boolean(True))


@dataclass
class SpApiCredentials:
    lwa_client_id: str
    lwa_client_secret: str
    refresh_tokens: Dict[str, str]   # region ("EU","NA","JP") -> refresh token
    seller_ids: Dict[str, str]       # region ("EU","NA","JP") -> seller ID


def load_credentials(
    settings_ini: str = DEFAULT_SETTINGS_INI,
    seller_id_overrides: Optional[Dict[str, str]] = None,
) -> SpApiCredentials:
    """Load LWA credentials from OS keyring and Seller IDs from settings.ini."""
    cp = configparser.RawConfigParser()
    if os.path.exists(settings_ini):
        cp.read(settings_ini, encoding="utf-8")

    def ini_val(section: str, key: str) -> str:
        return cp.get(section, key, fallback="").strip()

    client_id = get_keyring_secret("AmazonApi/lwaClientId") or ini_val("AmazonApi", "lwaclientid")
    client_secret = get_keyring_secret("AmazonApi/lwaClientSecret") or ini_val("AmazonApi", "lwaclientsecret")
    if not client_id or not client_secret:
        raise RuntimeError("Missing LWA client ID or client secret in keyring/settings.ini")

    refresh_tokens: Dict[str, str] = {}
    seller_ids: Dict[str, str] = {}
    for reg in ("EU", "NA", "JP", "AE", "SA"):
        rlow = reg.lower()
        rt = get_keyring_secret(f"AmazonApi/{rlow}/lwaRefreshToken") or ini_val(
            "AmazonApi", f"{rlow}\\lwarefreshtoken"
        )
        if rt:
            refresh_tokens[reg] = rt
        sid = ini_val("AmazonApi", f"{rlow}\\sellerid")
        if sid:
            seller_ids[reg] = sid

    if seller_id_overrides:
        for reg, sid in seller_id_overrides.items():
            if sid:
                seller_ids[reg.upper()] = sid.strip()

    return SpApiCredentials(
        lwa_client_id=client_id,
        lwa_client_secret=client_secret,
        refresh_tokens=refresh_tokens,
        seller_ids=seller_ids,
    )


class SpApiClient:
    """Minimal LWA-authenticated SP-API client (no SigV4 since 2023-10-02)."""

    def __init__(self, creds: SpApiCredentials):
        self.creds = creds
        self._access_tokens: Dict[str, str] = {}
        self.session = requests.Session()

    def get_access_token(self, region: str) -> str:
        region = region.upper()
        if region in self._access_tokens:
            return self._access_tokens[region]
        rt = self.creds.refresh_tokens.get(region)
        if not rt:
            raise RuntimeError(f"No LWA refresh token configured for region {region}")
        resp = self.session.post(
            LWA_TOKEN_URL,
            data={
                "grant_type": "refresh_token",
                "refresh_token": rt,
                "client_id": self.creds.lwa_client_id,
                "client_secret": self.creds.lwa_client_secret,
            },
            timeout=25,
        )
        if resp.status_code != 200:
            raise RuntimeError(f"LWA token exchange failed for {region}: HTTP {resp.status_code}")
        tok = resp.json().get("access_token", "")
        if not tok:
            raise RuntimeError(f"LWA token response missing access_token for {region}")
        self._access_tokens[region] = tok
        return tok

    def resolve_seller_id(self, region: str, host: str) -> str:
        """Return configured seller ID; if JP returns 400 Invalid accountId, auto-probe via /sellers/v1/account."""
        region = region.upper()
        return self.creds.seller_ids.get(region, "")

    def probe_account_seller_id(self, region: str, host: str) -> Optional[str]:
        """Fallback helper: Amazon's /sellers/v1/account 404 message includes the token's seller ID."""
        tok = self.get_access_token(region)
        r = self.session.get(
            f"https://{host}/sellers/v1/account",
            headers={"x-amz-access-token": tok, "accept": "application/json"},
            timeout=20,
        )
        m = re.search(r"\b(A[A-Z0-9]{10,16})\b", r.text)
        return m.group(1) if m else None

    def get_listing(
        self, mp_code: str, sku: str, included_data: str = "summaries,attributes,issues"
    ) -> requests.Response:
        mp_id, region, host, _ = MARKETPLACES[mp_code]
        seller_id = self.creds.seller_ids[region]
        tok = self.get_access_token(region)
        url = f"https://{host}/listings/2021-08-01/items/{seller_id}/{sku}"
        return self.session.get(
            url,
            params={"marketplaceIds": mp_id, "includedData": included_data},
            headers={"x-amz-access-token": tok, "accept": "application/json"},
            timeout=25,
        )

    def patch_bullet_points(
        self,
        mp_code: str,
        sku: str,
        product_type: str,
        bullets: list[str],
        language_tag: str,
    ) -> requests.Response:
        mp_id, region, host, _ = MARKETPLACES[mp_code]
        seller_id = self.creds.seller_ids[region]
        tok = self.get_access_token(region)
        url = f"https://{host}/listings/2021-08-01/items/{seller_id}/{sku}"

        attr_values = [
            {
                "value": b.strip(),
                "language_tag": language_tag,
                "marketplace_id": mp_id,
            }
            for b in bullets
            if b.strip()
        ]
        body = {
            "productType": product_type,
            "patches": [
                {
                    "op": "replace",
                    "path": "/attributes/bullet_point",
                    "value": attr_values,
                }
            ],
        }
        return self.session.patch(
            url,
            params={"marketplaceIds": mp_id},
            headers={
                "x-amz-access-token": tok,
                "content-type": "application/json",
                "accept": "application/json",
            },
            json=body,
            timeout=25,
        )
