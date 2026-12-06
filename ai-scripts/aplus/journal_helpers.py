#!/usr/bin/env python3
"""
Helper utilities for inspecting and recovering A+ batch refresh journals
(`aplus_refresh_journal.json`) produced by `aplus-women-shoes-refresh`.

Subcommands:
  inspect-skipped      Classify `skipped_not_in_catalog` units into ALL_MISSING vs PARTIAL_VALID.
  requeue-partial      Strip missing child ASINs from PARTIAL_VALID units and reset them to `pending`.
  inspect-faq-failures Show `failed_content` units and matching lines in their FAQ files.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import sys

DEFAULT_JOURNAL = os.path.expanduser(
    "~/Dropbox/freelancers/projects/workingDirectory/amazonTemplate3/sizing/aplus_refresh_journal.json"
)

MP_NAMES = {
    "A13V1IB3VIYZZH": "FR", "A1PA6795UKMFR9": "DE", "APJ6JRA9NG5V4": "IT",
    "A1RKKUPIHCS9HS": "ES", "A1F83G8C2ARO7P": "UK", "A1805IZSGTT6HS": "NL",
    "A2NODRKZP88ZB9": "SE", "A1C3SOZRARQ6R3": "PL", "AMEN7PMS3EDWL": "BE",
    "A28R8C7NBKEWEA": "IE", "A33AVAJ2PDY3EV": "TR", "A2VIGQ35RCS4UG": "AE",
    "A17E79C6D8DWNP": "SA", "ATVPDKIKX0DER": "US", "A2EUQ1WTGCTBG2": "CA",
    "A1AM78C64UM0Y8": "MX", "A1VC38T7YXB528": "JP",
}


def parse_missing_asins(err_text: str) -> set[str]:
    m = re.search(r"do not exist in the catalog:\s*([A-Z0-9,\s]+)", err_text or "")
    if not m:
        return set()
    return {x.strip() for x in m.group(1).split(",") if x.strip()}


def cmd_inspect_skipped(journal_path: str) -> int:
    j = json.load(open(journal_path, encoding="utf-8"))
    all_missing = 0
    partial_valid = 0
    for u in j.get("units", []):
        if u.get("status") != "skipped_not_in_catalog":
            continue
        missing = parse_missing_asins(u.get("lastError", ""))
        valid = [a for a in u.get("childAsins", []) if a not in missing and a != u.get("parentAsin")]
        mp = MP_NAMES.get(u.get("marketplaceId", ""), u.get("marketplaceId", ""))
        if not valid:
            all_missing += 1
            tag = "ALL_MISSING"
        else:
            partial_valid += 1
            tag = f"PARTIAL ({len(valid)}/{len(u.get('childAsins', []))} VALID)"
        print(f"{tag:22s} | {mp:2s} | {u['folderName'][:42]:42s} | color={u.get('colorName', '')[:15]:15s} | missing={sorted(missing)}")
    print(f"\nSummary: ALL_MISSING={all_missing}, PARTIAL_VALID={partial_valid}")
    return 0


def cmd_requeue_partial(journal_path: str, dry_run: bool) -> int:
    j = json.load(open(journal_path, encoding="utf-8"))
    requeued = 0
    for u in j.get("units", []):
        if u.get("status") != "skipped_not_in_catalog":
            continue
        missing = parse_missing_asins(u.get("lastError", ""))
        valid = [a for a in u.get("childAsins", []) if a not in missing and a != u.get("parentAsin")]
        if not valid:
            continue
        requeued += 1
        print(f"{'[DRY-RUN] ' if dry_run else ''}Requeue {u['unitId']} with {len(valid)} valid child ASIN(s) (stripped {len(missing)})")
        if not dry_run:
            u["childAsins"] = valid
            u["status"] = "pending"
            u["lastError"] = ""
            u["blockedKeywords"] = []
            u["contentReferenceKey"] = ""
    if not dry_run and requeued > 0:
        tmp = journal_path + ".tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(j, f, indent=4, ensure_ascii=False)
        os.replace(tmp, journal_path)
    print(f"\nTotal requeued: {requeued}")
    return 0


def cmd_inspect_faq_failures(journal_path: str) -> int:
    j = json.load(open(journal_path, encoding="utf-8"))
    count = 0
    for u in j.get("units", []):
        if u.get("status") != "failed_content":
            continue
        count += 1
        kws = u.get("blockedKeywords", [])
        fp = u.get("faqPath", "")
        txt = open(fp, encoding="utf-8").read() if fp and os.path.isfile(fp) else ""
        in_faq = [k for k in kws if k.lower() in txt.lower()]
        print(f"{u['unitId']}\n  blocked={kws} | in_faq={in_faq} | faq={fp}")
        for line in txt.splitlines():
            if any(k.lower() in line.lower() for k in kws):
                print(f"  MATCH: {line}")
    print(f"\nTotal failed_content: {count}")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Inspect and recover A+ batch refresh journals.")
    parser.add_argument("--journal", default=DEFAULT_JOURNAL, help="Path to aplus_refresh_journal.json")
    sub = parser.add_subparsers(dest="cmd", required=True)
    sub.add_parser("inspect-skipped")
    rp = sub.add_parser("requeue-partial")
    rp.add_argument("--dry-run", action="store_true")
    sub.add_parser("inspect-faq-failures")

    args = parser.parse_args()
    if args.cmd == "inspect-skipped":
        return cmd_inspect_skipped(args.journal)
    if args.cmd == "requeue-partial":
        return cmd_requeue_partial(args.journal, args.dry_run)
    if args.cmd == "inspect-faq-failures":
        return cmd_inspect_faq_failures(args.journal)
    return 1


if __name__ == "__main__":
    sys.exit(main())
