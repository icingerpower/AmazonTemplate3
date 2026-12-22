#!/usr/bin/env python3
"""
Manage and verify per-account SP-API credentials for Amazon UAE (AE) and Saudi Arabia (SA).

Stores LWA refresh tokens in org.freedesktop.secrets (matching AmazonTemplate3's
SecretStore.cpp) and non-sensitive Seller IDs in settings.ini without disturbing
unrelated QSettings lines. Never prints or logs secret values.
"""

from __future__ import annotations

import argparse
import getpass
import os
import re
import sys
from pathlib import Path

sys.path.insert(0, "/home/cedric/Applications/AmazonTemplate3/ai-scripts")
from spapi_auth import (
    DEFAULT_SETTINGS_INI,
    MARKETPLACES,
    SpApiClient,
    load_credentials,
    store_keyring_secret,
)

DEFAULT_KNOWN_SELLER_IDS = {
    "AE": "A2M9G5XGXEXSYW",
    "SA": "AUCP1LWI9M3D1",
}


def upsert_ini_seller_id(settings_ini: str, region: str, seller_id: str) -> None:
    """Safely insert or update `<region>\\sellerId=<seller_id>` inside `[AmazonApi]`."""
    path = Path(settings_ini)
    if not path.exists():
        raise FileNotFoundError(f"settings.ini not found: {settings_ini}")

    key_name = f"{region.lower()}\\sellerId"
    key_pattern = re.compile(rf"^\s*{re.escape(region.lower())}\\sellerid\s*=", re.IGNORECASE)
    lines = path.read_text(encoding="utf-8").splitlines(keepends=True)

    in_section = False
    section_end = None
    replaced = False
    new_lines = []

    for idx, line in enumerate(lines):
        stripped = line.strip()
        if stripped.startswith("[") and stripped.endswith("]"):
            if in_section and not replaced:
                new_lines.append(f"{key_name}={seller_id}\n")
                replaced = True
            in_section = stripped.lower() == "[amazonapi]"
            new_lines.append(line)
            continue
        if in_section and key_pattern.match(line):
            new_lines.append(f"{key_name}={seller_id}\n")
            replaced = True
            continue
        new_lines.append(line)
        if in_section:
            section_end = len(new_lines)

    if not replaced:
        if section_end is not None:
            new_lines.insert(section_end, f"{key_name}={seller_id}\n")
        else:
            if new_lines and not new_lines[-1].endswith("\n"):
                new_lines[-1] += "\n"
            new_lines.append("\n[AmazonApi]\n")
            new_lines.append(f"{key_name}={seller_id}\n")

    tmp = path.with_suffix(".ini.tmp")
    tmp.write_text("".join(new_lines), encoding="utf-8")
    os.replace(tmp, path)


def cmd_store_token(args: argparse.Namespace) -> int:
    region = args.region.upper()
    if region not in ("AE", "SA"):
        print("Error: --region must be AE or SA", file=sys.stderr)
        return 1

    seller_id = (args.seller_id or DEFAULT_KNOWN_SELLER_IDS.get(region, "")).strip()
    if not seller_id:
        print("Error: --seller-id is required", file=sys.stderr)
        return 1

    token = getpass.getpass(f"Paste LWA refresh token for {region} ({seller_id}) [hidden]: ").strip()
    if not token:
        print("Aborted: empty token.", file=sys.stderr)
        return 1

    account = f"AmazonApi/{region.lower()}/lwaRefreshToken"
    store_keyring_secret(account, token)
    upsert_ini_seller_id(args.settings_ini, region, seller_id)
    print(f"Stored keyring secret '{account}' and {region.lower()}\\sellerId={seller_id}.")
    return cmd_check(argparse.Namespace(settings_ini=args.settings_ini, regions=region))


def cmd_check(args: argparse.Namespace) -> int:
    creds = load_credentials(args.settings_ini)
    client = SpApiClient(creds)
    regions = [r.strip().upper() for r in args.regions.split(",") if r.strip()]
    all_ok = True

    for reg in regions:
        has_tok = reg in creds.refresh_tokens
        sid = creds.seller_ids.get(reg, "")
        print(f"\n=== Region {reg} (sellerId={sid or 'MISSING'}, refreshToken={'SET' if has_tok else 'MISSING'}) ===")
        if not has_tok or not sid:
            all_ok = False
            if reg in ("AE", "SA"):
                expected = DEFAULT_KNOWN_SELLER_IDS[reg]
                print(
                    f"  MISSING: Self-authorize your SP-API app in Solution Provider Portal under "
                    f"{reg} account ({expected}), then run:\n"
                    f"    python3 {Path(__file__).resolve()} store-token --region {reg} --seller-id {expected}"
                )
            continue

        try:
            tok = client.get_access_token(reg)
        except Exception as e:
            print(f"  LWA exchange FAILED: {e}")
            all_ok = False
            continue

        host = "sellingpartnerapi-eu.amazon.com"
        if reg == "NA":
            host = "sellingpartnerapi-na.amazon.com"
        elif reg == "JP":
            host = "sellingpartnerapi-fe.amazon.com"

        hdr = {"x-amz-access-token": tok, "accept": "application/json"}
        r_part = client.session.get(
            f"https://{host}/sellers/v1/marketplaceParticipations",
            headers=hdr,
            timeout=25,
        )
        print(f"  marketplaceParticipations: HTTP {r_part.status_code}")
        if r_part.status_code == 200:
            mps = [
                f"{x['marketplace']['countryCode']}({x['marketplace']['id']})"
                for x in r_part.json().get("payload", [])
            ]
            print(f"  Participating marketplaces: {', '.join(mps)}")
        else:
            print(f"  Error body: {r_part.text[:200]}")
            all_ok = False

        if reg in ("AE", "SA"):
            mp_id, _, _, default_lang = MARKETPLACES[reg]
            r_ptd = client.session.get(
                f"https://{host}/definitions/2020-09-01/productTypes/DRESS",
                params={"marketplaceIds": mp_id, "requirements": "LISTING", "locale": default_lang},
                headers=hdr,
                timeout=25,
            )
            print(f"  ProductTypeDefinitions DRESS ({reg}/{default_lang}): HTTP {r_ptd.status_code}")
            if r_ptd.status_code != 200:
                print(f"  Error body: {r_ptd.text[:200]}")
                all_ok = False

    return 0 if all_ok else 2


def main() -> int:
    ap = argparse.ArgumentParser(description="Store and verify AE/SA SP-API credentials.")
    ap.add_argument("--settings-ini", default=DEFAULT_SETTINGS_INI)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_store = sub.add_parser("store-token", help="Securely store AE or SA LWA refresh token & sellerId")
    p_store.add_argument("--region", required=True, choices=["AE", "SA", "ae", "sa"])
    p_store.add_argument("--seller-id", default="", help="Override Seller ID (defaults to verified AE/SA ID)")

    p_check = sub.add_parser("check", help="Verify LWA exchange + SP-API access on configured regions")
    p_check.add_argument("--regions", default="EU,AE,SA", help="Comma-separated regions (default: EU,AE,SA)")

    args = ap.parse_args()
    if args.cmd == "store-token":
        return cmd_store_token(args)
    return cmd_check(args)


if __name__ == "__main__":
    sys.exit(main())
