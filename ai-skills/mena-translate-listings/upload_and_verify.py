#!/usr/bin/env python3
"""
Pre-flight VALIDATION_PREVIEW, closed-loop PUT uploader, bulk JSON_LISTINGS_FEED
submitter, and post-upload checkListing verifier for Amazon.ae and Amazon.sa.

Crash-safe JSONL journal records every SKU submission and verification result
inside the family working directory.
"""

from __future__ import annotations

import argparse
import json
import re
import sys
import time
import urllib.parse
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Dict, List, Tuple

import requests

sys.path.insert(0, "/home/cedric/Applications/AmazonTemplate3/ai-scripts")
from spapi_auth import MARKETPLACES, SpApiClient, load_credentials

from build_mena_payload import fetch_ptd_schema
from translate_mena import call_cli_json


def _append_journal(journal_path: Path, event: Dict[str, Any]) -> None:
    event = dict(event)
    event["ts_utc"] = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    with journal_path.open("a", encoding="utf-8") as f:
        f.write(json.dumps(event, ensure_ascii=False) + "\n")


def put_listing_item(
    client: SpApiClient,
    mp_code: str,
    sku: str,
    product_type: str,
    attributes: dict,
    requirements: str,
    validation_preview: bool = False,
) -> dict:
    mp_id, region, host, _ = MARKETPLACES[mp_code]
    seller_id = client.creds.seller_ids[region]
    tok = client.get_access_token(region)
    encoded_sku = urllib.parse.quote(sku, safe="")
    url = f"https://{host}/listings/2021-08-01/items/{seller_id}/{encoded_sku}"
    params = {
        "marketplaceIds": mp_id,
        "issueLocale": "en_US",
    }
    if validation_preview:
        params["mode"] = "VALIDATION_PREVIEW"

    for attempt in range(4):
        try:
            resp = client.session.put(
                url,
                params=params,
                headers={
                    "x-amz-access-token": tok,
                    "content-type": "application/json",
                    "accept": "application/json",
                },
                json={
                    "productType": product_type,
                    "requirements": requirements,
                    "attributes": attributes,
                },
                timeout=45,
            )
        except requests.RequestException:
            if attempt < 3:
                time.sleep(2.0 * (2 ** attempt))
                continue
            raise
        if resp.status_code in (429, 500, 502, 503, 504) and attempt < 3:
            time.sleep(2.0 * (2 ** attempt))
            continue
        try:
            data = resp.json()
        except Exception:
            data = {"raw": resp.text[:500]}
        data["_http_status"] = resp.status_code
        return data
    return {"_http_status": 503, "status": "RETRY_EXHAUSTED"}


def patch_listing_item(
    client: SpApiClient,
    mp_code: str,
    sku: str,
    product_type: str,
    patches: List[dict],
) -> dict:
    """Apply secondary-language (ar_AE) PATCH operations after primary en_AE PUT succeeds."""
    mp_id, region, host, _ = MARKETPLACES[mp_code]
    seller_id = client.creds.seller_ids[region]
    tok = client.get_access_token(region)
    encoded_sku = urllib.parse.quote(sku, safe="")
    url = f"https://{host}/listings/2021-08-01/items/{seller_id}/{encoded_sku}"
    params = {"marketplaceIds": mp_id, "issueLocale": "en_US"}

    for attempt in range(4):
        resp = client.session.patch(
            url,
            params=params,
            headers={
                "x-amz-access-token": tok,
                "content-type": "application/json",
                "accept": "application/json",
            },
            json={"productType": product_type, "patches": patches},
            timeout=35,
        )
        if resp.status_code in (429, 500, 502, 503, 504) and attempt < 3:
            time.sleep(2.0 * (2 ** attempt))
            continue
        try:
            data = resp.json()
        except Exception:
            data = {"raw": resp.text[:500]}
        data["_http_status"] = resp.status_code
        return data
    return {"_http_status": 503, "status": "RETRY_EXHAUSTED"}


def auto_fix_from_issues(
    item: dict,
    issues: List[dict],
    schema: dict,
    openai_key: str,
) -> Tuple[bool, List[str]]:
    """Deterministic + OpenAI closed-loop schema repair (preserving bilingual entries & FBA)."""
    attrs = item["attributes"]
    props = schema.get("properties", {})
    changed = False
    notes: List[str] = []

    for iss in issues:
        if iss.get("severity") != "ERROR":
            continue
        code = str(iss.get("code", ""))
        msg = str(iss.get("message", ""))
        attr_names = iss.get("attributeNames") or []

        # Rule 0: ERROR 8541 — Amazon catalog already owns this ASIN/EAN with a locked attribute value
        # e.g. 'item_name' (Merchant [ar_AE: "..."] / Amazon [ar_AE: "برادايز ..."])
        # or   'shapewear_size' (Merchant [as4: "numeric_6"] / Amazon [as4: "numeric_38"])
        # or   'model_number' (Merchant ["..."] / Amazon ["..."])
        if code == "8541" or "contradicts what is already in the amazon catalog" in msg.lower():
            m8541 = re.findall(
                r"'([a-z0-9_]+)'\s*\(Merchant\s*\[[^\]]*\]\s*/\s*Amazon\s*\[(?:([A-Za-z0-9_]+)\s*:\s*)?\"((?:\\.|[^\"])*)\"\]\)",
                msg,
            )
            allowed_8541 = {
                "item_name", "color", "model_name", "model_number", "style",
                "manufacturer", "department", "fabric_type", "material",
                "sole_material", "outer", "target_gender", "brand", "size",
                "shapewear_size", "apparel_size", "footwear_size",
            }
            for conflict_attr, amz_tag, amz_val in m8541:
                amz_val = amz_val.replace('\\"', '"')
                if conflict_attr not in allowed_8541 or conflict_attr not in attrs:
                    continue
                if conflict_attr == "brand":
                    # Only align brand if it's a transliteration/casing of our own brands (Musuly / Pradize)
                    low_b = amz_val.lower()
                    if not any(tok in low_b for tok in ("musuly", "pradize", "موسولي", "برادايز")):
                        continue
                cur_list = attrs.get(conflict_attr)
                if isinstance(cur_list, list) and cur_list and isinstance(cur_list[0], dict):
                    if conflict_attr in ("shapewear_size", "apparel_size", "footwear_size"):
                        cur_list[0]["size"] = amz_val
                        if "size_class" in cur_list[0]:
                            cur_list[0]["size_class"] = "numeric" if amz_val.startswith("numeric_") else "alpha"
                        if amz_tag and "size_system" in cur_list[0]:
                            cur_list[0]["size_system"] = amz_tag
                        changed = True
                        notes.append(f"Aligned catalog-locked '{conflict_attr}' (8541) to {amz_tag}:{amz_val}")
                    elif "value" in cur_list[0]:
                        cur_list[0]["value"] = amz_val
                        if amz_tag and "language_tag" in cur_list[0]:
                            cur_list[0]["language_tag"] = amz_tag
                        changed = True
                        notes.append(f"Aligned catalog-locked '{conflict_attr}' (8541) to Amazon value")
            # Also handle multi-locale 8541 (multiple locales inside Amazon [...]):
            # e.g. 'color' (Merchant [...] / Amazon [en_AE: value "Dark Blue", standardized_values "undefined", ...])
            # or   'size'  (Merchant [...] / Amazon [en_GB: "42", en_CA: "12", sv_SE: "42", ...])
            if not changed and "/ Amazon [" in msg:
                m_attr = re.search(r"'([a-z0-9_]+)'\s*\(Merchant\s*\[", msg)
                target_a = m_attr.group(1) if m_attr else (attr_names[0].split(".")[0] if attr_names else "")
                if target_a in allowed_8541 and target_a in attrs and isinstance(attrs[target_a], list) and attrs[target_a]:
                    amz_sec = msg.split("/ Amazon [", 1)[1].split("])", 1)[0]
                    want_lang = item.get("language_tag", "en_AE")
                    m_val = None
                    for pref_lang in (want_lang, "en_AE", "ar_AE", "en_GB", "fr_FR", "de_DE", "sv_SE", "en_IE", "en_US"):
                        m_val = re.search(rf'\b{pref_lang}:\s*(?:value\s*)?"((?:\\.|[^"])*)"', amz_sec)
                        if m_val:
                            break
                    if not m_val:
                        m_val = re.search(r'(?:value\s*)?"((?:\\.|[^"])*)"', amz_sec)
                    if m_val and isinstance(attrs[target_a][0], dict) and "value" in attrs[target_a][0]:
                        new_v = m_val.group(1).replace('\\"', '"')
                        if new_v != "undefined":
                            attrs[target_a][0]["value"] = new_v
                            if target_a == "color" and 'standardized_values "undefined"' in amz_sec:
                                attrs[target_a][0].pop("standardized_values", None)
                            changed = True
                            notes.append(f"Aligned catalog-locked '{target_a}' (8541 multi-locale) to '{new_v}'")

        # Rule 1: body_type/height_type disallowed on apparel_size (90248)
        if ("body_type" in msg or "height_type" in msg or "apparel_size" in attr_names) and (
            "not allowed" in msg.lower() or code == "90248"
        ):
            for obj in attrs.get("apparel_size", []):
                for fk in ("body_type", "height_type"):
                    if fk in obj:
                        del obj[fk]
                        changed = True
                        notes.append(f"Removed disallowed apparel_size.{fk} ({code})")

        # Rule 2: body_type/height_type required on apparel_size / shapewear_size (99022)
        if ("apparel_size" in attr_names or "shapewear_size" in attr_names or "body_type" in msg or "height_type" in msg) and (
            "not have enough values" in msg.lower() or code == "99022"
        ):
            for comp in ("apparel_size", "shapewear_size"):
                for obj in attrs.get(comp, []):
                    if "body_type" not in obj:
                        obj["body_type"] = "regular"
                        changed = True
                        notes.append(f"Added {comp}.body_type='regular'")
                    if "height_type" not in obj:
                        obj["height_type"] = "regular"
                        changed = True
                        notes.append(f"Added {comp}.height_type='regular'")

        # Rule 3: Remove optional non-required attribute ONLY when explicitly rejected as disallowed
        if code != "90220":
            for aname in attr_names:
                base_a = aname.split(".")[0]
                if base_a in ("occasion_type", "material") and base_a in attrs:
                    if base_a not in schema.get("required", []):
                        del attrs[base_a]
                        changed = True
                        notes.append(f"Removed optional rejected attribute '{base_a}' ({code})")

        # Rule 4: AI-assisted schema repair via FREE local AI CLI (agy/codex/claude — zero OpenAI API cost)
        # Skip 90004205 (out-of-range size enums like kids 152/160 or EU 31) so we don't burn CLI calls per child.
        if openai_key != "DISABLE_AI" and attr_names and not changed and code != "90004205":
            base_a = attr_names[0].split(".")[0]
            if base_a in props and base_a not in ("fulfillment_availability", "purchasable_offer"):
                item_schema = props[base_a].get("items", {})
                prompt = (
                    f"Amazon SP-API returned ERROR {code}: {msg}\n"
                    f"Marketplace: {item['marketplace']} ({item['marketplace_id']}), is_parent={item['is_parent']}\n"
                    f"Attribute: {base_a}\n"
                    f"Current value JSON: {json.dumps(attrs.get(base_a), ensure_ascii=False)}\n"
                    f"Schema (items): {json.dumps(item_schema, ensure_ascii=False)[:6000]}\n\n"
                    f"Use ONLY the single marketplace language_tag ({item.get('language_tag', 'en_AE')}). NEVER mix en_AE and ar_AE on the same SKU.\n"
                    f"Return ONLY JSON: {{\"action\": \"replace\"|\"delete\", \"value\": [...]}}"
                )
                try:
                    fix = call_cli_json(prompt, cli="auto", timeout_s=90)
                    if fix.get("action") == "delete" and base_a in attrs:
                        del attrs[base_a]
                        changed = True
                        notes.append(f"CLI-AI deleted '{base_a}'")
                    elif fix.get("action") == "replace" and isinstance(fix.get("value"), list):
                        attrs[base_a] = fix["value"]
                        changed = True
                        notes.append(f"CLI-AI replaced '{base_a}'")
                except Exception as e:
                    notes.append(f"CLI-AI repair error on {base_a}: {e}")

    return changed, notes


def submit_json_listings_feed(
    client: SpApiClient,
    mp_code: str,
    payloads: List[dict],
    poll_timeout_s: int = 300,
) -> Dict[str, Any]:
    """Submit a batch of parent + child payloads via JSON_LISTINGS_FEED and return processing summary."""
    mp_id, region, host, _ = MARKETPLACES[mp_code]
    seller_id = client.creds.seller_ids[region]
    tok = client.get_access_token(region)
    hdr = {"x-amz-access-token": tok, "content-type": "application/json", "accept": "application/json"}

    messages = []
    for idx, item in enumerate(payloads, start=1):
        messages.append({
            "messageId": idx,
            "sku": item["sku"],
            "operationType": "UPDATE",
            "productType": item["product_type"],
            "requirements": item["requirements"],
            "attributes": item["attributes"],
        })
    feed_doc = {
        "header": {
            "sellerId": seller_id,
            "version": "2.0",
            "issueLocale": "en_US",
        },
        "messages": messages,
    }
    feed_bytes = json.dumps(feed_doc, ensure_ascii=False).encode("utf-8")

    # 1. Create feed document
    r1 = client.session.post(
        f"https://{host}/feeds/2021-06-30/documents",
        headers=hdr,
        json={"contentType": "application/json; charset=UTF-8"},
        timeout=30,
    )
    if r1.status_code not in (200, 201):
        raise RuntimeError(f"createFeedDocument failed ({mp_code}): HTTP {r1.status_code} {r1.text[:250]}")
    doc_info = r1.json()
    feed_doc_id = doc_info["feedDocumentId"]
    upload_url = doc_info["url"]

    # 2. PUT payload to S3 presigned URL
    r2 = requests.put(
        upload_url,
        headers={"Content-Type": "application/json; charset=UTF-8"},
        data=feed_bytes,
        timeout=60,
    )
    if r2.status_code not in (200, 201, 204):
        raise RuntimeError(f"Feed S3 upload failed ({mp_code}): HTTP {r2.status_code}")

    # 3. Create feed
    r3 = client.session.post(
        f"https://{host}/feeds/2021-06-30/feeds",
        headers=hdr,
        json={
            "feedType": "JSON_LISTINGS_FEED",
            "marketplaceIds": [mp_id],
            "inputFeedDocumentId": feed_doc_id,
        },
        timeout=30,
    )
    if r3.status_code not in (200, 201, 202):
        raise RuntimeError(f"createFeed failed ({mp_code}): HTTP {r3.status_code} {r3.text[:250]}")
    feed_id = r3.json()["feedId"]
    print(f"  [{mp_code}] Submitted JSON_LISTINGS_FEED {feed_id} ({len(messages)} messages). Polling...")

    # 4. Poll until terminal status
    deadline = time.time() + poll_timeout_s
    status_obj: Dict[str, Any] = {}
    while time.time() < deadline:
        time.sleep(8)
        r4 = client.session.get(
            f"https://{host}/feeds/2021-06-30/feeds/{feed_id}",
            headers={"x-amz-access-token": tok, "accept": "application/json"},
            timeout=25,
        )
        if r4.status_code == 200:
            status_obj = r4.json()
            st = status_obj.get("processingStatus", "")
            print(f"    feed {feed_id}: {st}")
            if st in ("DONE", "CANCELLED", "FATAL"):
                break

    result_report = {}
    res_doc_id = status_obj.get("resultFeedDocumentId")
    if res_doc_id:
        r5 = client.session.get(
            f"https://{host}/feeds/2021-06-30/documents/{res_doc_id}",
            headers={"x-amz-access-token": tok, "accept": "application/json"},
            timeout=25,
        )
        if r5.status_code == 200:
            res_url = r5.json().get("url", "")
            if res_url:
                r6 = requests.get(res_url, timeout=40)
                if r6.status_code == 200:
                    try:
                        result_report = r6.json()
                    except Exception:
                        result_report = {"raw": r6.text[:2000]}

    return {
        "feedId": feed_id,
        "processingStatus": status_obj.get("processingStatus"),
        "resultReport": result_report,
    }


def verify_market(client: SpApiClient, mp_code: str, payloads: List[dict], journal_path: Path) -> bool:
    print(f"\n=== Live Verification on {mp_code} ({len(payloads)} SKUs) ===")
    all_clean = True
    for item in payloads:
        sku = item["sku"]
        r = client.get_listing(mp_code, sku, included_data="summaries,issues,relationships,attributes,fulfillmentAvailability,offers")
        if r.status_code != 200:
            print(f"  [VERIFY] {sku:22s}: HTTP {r.status_code}")
            _append_journal(journal_path, {"op": "verify", "mp": mp_code, "sku": sku, "http": r.status_code})
            all_clean = False
            continue
        body = r.json()
        sums = body.get("summaries") or []
        asin = sums[0].get("asin", "") if sums else ""
        fn_sku = sums[0].get("fnSku", "") if sums else ""
        st = sums[0].get("status", []) if sums else []
        errs = [x for x in (body.get("issues") or []) if x.get("severity") == "ERROR"]
        attrs = body.get("attributes") or {}
        langs = sorted({x.get("language_tag", "") for x in (attrs.get("item_name") or [])})
        fba_ch = [x.get("fulfillmentChannelCode", "") for x in (body.get("fulfillmentAvailability") or [])]
        off_p = [f"{(o.get('price') or {}).get('amount')} {(o.get('price') or {}).get('currencyCode')}" for o in (body.get("offers") or [])]
        parent_skus = [
            ps
            for rg in (body.get("relationships") or [])
            for rel in (rg.get("relationships") or [])
            for ps in (rel.get("parentSkus") or [])
        ]
        child_cnt = sum(
            len(rel.get("childSkus") or [])
            for rg in (body.get("relationships") or [])
            for rel in (rg.get("relationships") or [])
        )
        rel_str = f"children={child_cnt}" if item["is_parent"] else f"parent={parent_skus}"
        extra_str = "" if item["is_parent"] else f" | fnSku={fn_sku or '-'} | fba={fba_ch} | price={off_p}"
        print(
            f"  [VERIFY] {sku:22s} | ASIN={asin or '?':10s} | status={st} | langs={langs} | {rel_str}{extra_str} | errors={len(errs)}"
        )
        for e in errs:
            print(f"      ERROR [{e.get('code')}] {e.get('attributeNames')}: {e.get('message')}")
            all_clean = False
        _append_journal(journal_path, {
            "op": "verify",
            "mp": mp_code,
            "sku": sku,
            "asin": asin,
            "status": st,
            "langs": langs,
            "errors": len(errs),
        })
        time.sleep(0.3)
    return all_clean


def main() -> int:
    ap = argparse.ArgumentParser(description="Preview, upload, and verify MENA SP-API listing payloads.")
    ap.add_argument("--family-dir", required=True)
    ap.add_argument("--markets", default="AE,SA")
    ap.add_argument("--preview", action="store_true", help="Zero-write SP-API mode=VALIDATION_PREVIEW")
    ap.add_argument("--upload", action="store_true", help="Direct PUT upload with closed-loop repair")
    ap.add_argument("--feed", action="store_true", help="Bulk JSON_LISTINGS_FEED upload")
    ap.add_argument("--verify", action="store_true", help="Read back live summaries/issues/relationships/langs")
    ap.add_argument("--max-rounds", type=int, default=4)
    args = ap.parse_args()

    fdir = Path(args.family_dir)
    journal_path = fdir / "upload_journal.jsonl"
    creds = load_credentials()
    client = SpApiClient(creds)
    openai_key = "CLI_FREE"

    overall_ok = True
    for mp_code in [m.strip().upper() for m in args.markets.split(",") if m.strip()]:
        pfile = fdir / f"spapi_payload_{mp_code}.json"
        if not pfile.exists():
            print(f"Missing {pfile}. Run build_mena_payload.py first.", file=sys.stderr)
            return 1
        payloads = json.loads(pfile.read_text(encoding="utf-8"))
        # Parents always before children
        ordered = [p for p in payloads if p["is_parent"]] + [p for p in payloads if not p["is_parent"]]
        pt = ordered[0]["product_type"]

        if args.preview:
            print(f"\n=== VALIDATION_PREVIEW (ZERO WRITE) on {mp_code} ({len(ordered)} SKUs) ===")
            schema = fetch_ptd_schema(client, mp_code, pt, locale="DEFAULT")
            any_repaired = False
            for item in ordered:
                for rnd in range(1, min(args.max_rounds, 3) + 1):
                    res = put_listing_item(
                        client, mp_code, item["sku"], item["product_type"],
                        item["attributes"], item["requirements"], validation_preview=True,
                    )
                    issues = res.get("issues") or []
                    errs = [x for x in issues if x.get("severity") == "ERROR"]
                    warns = [x for x in issues if x.get("severity") != "ERROR"]
                    print(
                        f"  [PREVIEW r{rnd}] {item['sku']:22s} ({'PARENT' if item['is_parent'] else 'CHILD '}): "
                        f"HTTP {res.get('_http_status')} status={res.get('status')} errors={len(errs)} warnings={len(warns)}"
                    )
                    _append_journal(journal_path, {
                        "op": "preview", "mp": mp_code, "sku": item["sku"], "round": rnd,
                        "http": res.get("_http_status"), "status": res.get("status"), "errors": len(errs),
                    })
                    if not errs:
                        break
                    for e in errs:
                        print(f"      ERROR [{e.get('code')}] {e.get('attributeNames')}: {e.get('message')}")
                    if rnd < min(args.max_rounds, 3):
                        changed, notes = auto_fix_from_issues(item, errs, schema, openai_key)
                        for n in notes:
                            print(f"      -> PREVIEW AUTO-FIX: {n}")
                        if changed:
                            any_repaired = True
                            time.sleep(0.5)
                            continue
                    overall_ok = False
                    break
                time.sleep(0.4)
            if any_repaired:
                pfile.write_text(json.dumps(ordered, ensure_ascii=False, indent=2), encoding="utf-8")
                print(f"  [PREVIEW] Saved auto-repaired payload to {pfile}")

        if args.upload:
            print(f"\n=== Direct PUT Upload on {mp_code} ({len(ordered)} SKUs) ===")
            schema = fetch_ptd_schema(client, mp_code, pt, locale="DEFAULT")
            for item in ordered:
                for rnd in range(1, args.max_rounds + 1):
                    res = put_listing_item(
                        client, mp_code, item["sku"], item["product_type"],
                        item["attributes"], item["requirements"], validation_preview=False,
                    )
                    issues = res.get("issues") or []
                    errs = [x for x in issues if x.get("severity") == "ERROR"]
                    status = res.get("status", "UNKNOWN")
                    print(
                        f"  [PUT r{rnd}] {item['sku']:22s} ({'PARENT' if item['is_parent'] else 'CHILD '}): "
                        f"HTTP {res.get('_http_status')} status={status} errors={len(errs)}"
                    )
                    _append_journal(journal_path, {
                        "op": "put", "mp": mp_code, "sku": item["sku"], "round": rnd,
                        "http": res.get("_http_status"), "status": status, "errors": len(errs),
                    })
                    if not errs and status in ("ACCEPTED", "VALID"):
                        # Pass 2: add secondary Arabic (ar_AE) localization via PATCH
                        sec_patches = item.get("secondary_patches") or []
                        if sec_patches:
                            pres = patch_listing_item(client, mp_code, item["sku"], item["product_type"], sec_patches)
                            perrs = [x for x in (pres.get("issues") or []) if x.get("severity") == "ERROR"]
                            print(
                                f"  [PATCH ar_AE] {item['sku']:18s}: HTTP {pres.get('_http_status')} "
                                f"status={pres.get('status')} errors={len(perrs)}"
                            )
                            for pe in perrs:
                                print(f"      PATCH ERROR [{pe.get('code')}] {pe.get('attributeNames')}: {pe.get('message')}")
                            _append_journal(journal_path, {
                                "op": "patch_ar", "mp": mp_code, "sku": item["sku"],
                                "http": pres.get("_http_status"), "status": pres.get("status"), "errors": len(perrs),
                            })
                        break
                    for e in errs:
                        print(f"      ERROR [{e.get('code')}] {e.get('attributeNames')}: {e.get('message')}")
                    if rnd < args.max_rounds:
                        changed, notes = auto_fix_from_issues(item, errs, schema, openai_key)
                        for n in notes:
                            print(f"      -> AUTO-FIX: {n}")
                        if not changed:
                            overall_ok = False
                            break
                        time.sleep(1.0)
                    else:
                        overall_ok = False
                time.sleep(0.25)
            # Persist any auto-repaired attributes
            (fdir / f"spapi_uploaded_{mp_code}.json").write_text(
                json.dumps(ordered, ensure_ascii=False, indent=2), encoding="utf-8"
            )

        if args.feed:
            print(f"\n=== JSON_LISTINGS_FEED Upload on {mp_code} ({len(ordered)} SKUs) ===")
            res = submit_json_listings_feed(client, mp_code, ordered)
            (fdir / f"feed_result_{mp_code}.json").write_text(
                json.dumps(res, ensure_ascii=False, indent=2), encoding="utf-8"
            )
            _append_journal(journal_path, {
                "op": "feed", "mp": mp_code, "feedId": res.get("feedId"),
                "processingStatus": res.get("processingStatus"),
            })
            if res.get("processingStatus") != "DONE":
                overall_ok = False

        if args.verify:
            if not verify_market(client, mp_code, ordered, journal_path):
                overall_ok = False

    return 0 if overall_ok else 2


if __name__ == "__main__":
    sys.exit(main())
