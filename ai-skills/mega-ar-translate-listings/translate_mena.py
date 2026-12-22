#!/usr/bin/env python3
"""
Bilingual English (en_AE) + Arabic (ar_AE) translator and strict MENA linter
for Amazon.ae and Amazon.sa listings.

Translates once per parent and once per color group (deterministically deriving
every size child's title), caches all AI outputs by content hash inside the
family folder (`translations_mena.json`), sanitizes MENA-sensitive terms, and
writes a human-reviewable `preview_translations.md`.
"""

from __future__ import annotations

import argparse
import configparser
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

import requests

sys.path.insert(0, "/home/cedric/Applications/AmazonTemplate3/ai-scripts")
from spapi_auth import DEFAULT_SETTINGS_INI, get_keyring_secret

ARABIC_RE = re.compile(r"[\u0600-\u06FF]")
MIXED_SCRIPT_RE = re.compile(r"[A-Za-z][\u0600-\u06FF]|[\u0600-\u06FF][A-Za-z]")
LATIN_WORD_RE = re.compile(r"\b[A-Za-z]{2,}\b")
ALLOWED_AR_LATIN_WORDS = {
    "eu", "cm", "mm", "kg", "xs", "xl", "xxl", "xxxl", "2xl", "3xl", "4xl", "5xl",
    "pu", "pvc", "eva", "tpr", "tpe", "spf", "upf",
}

# MENA cultural/policy copy sanitizer (replaces sensitive Western keywords with neutral fashion terms)
MENA_SANITIZE_RULES: List[Tuple[re.Pattern, str]] = [
    (re.compile(r"\bstrippers?\b", re.I), "Platform Evening"),
    (re.compile(r"\bpole\s+danc(?:e|ing|er)\b", re.I), "Evening Performance"),
    (re.compile(r"\bsexy\b", re.I), "Glamorous"),
    (re.compile(r"\berotic\b", re.I), "Evening"),
    (re.compile(r"\bfetish\b", re.I), "Statement"),
    (re.compile(r"\bbdsm\b", re.I), "Buckle-Detail"),
    (re.compile(r"\bsatan(?:ic)?\b", re.I), "Gothic"),
]

# Common brand/technical words allowed verbatim inside Arabic copy
FORBIDDEN_DASHES = ("\u2014", "\u2013")  # em-dash — and en-dash –


def load_openai_key(settings_ini: str = DEFAULT_SETTINGS_INI) -> str:
    key = get_keyring_secret("OpenAI/apiKey")
    if key:
        return key.strip()
    cp = configparser.RawConfigParser()
    if os.path.exists(settings_ini):
        cp.read(settings_ini, encoding="utf-8")
        for sec in cp.sections():
            if sec.lower() == "openai":
                for k, v in cp.items(sec):
                    if k.lower() == "apikey" and v.strip():
                        return v.strip()
    return ""


def sanitize_mena_text(text: str) -> str:
    """Replace em/en-dashes and MENA-sensitive keywords deterministically."""
    if not text:
        return ""
    out = text
    for dash in FORBIDDEN_DASHES:
        out = out.replace(dash, "-")
    for pat, repl in MENA_SANITIZE_RULES:
        out = pat.sub(repl, out)
    out = re.sub(r"[ \t]{2,}", " ", out).strip()
    return out


def trim_utf8_bytes(text: str, max_bytes: int = 249) -> str:
    """Trim space-separated keywords so UTF-8 byte length stays strictly <= max_bytes."""
    words = text.split()
    kept: List[str] = []
    for w in words:
        cand = " ".join(kept + [w])
        if len(cand.encode("utf-8")) <= max_bytes:
            kept.append(w)
        else:
            break
    return " ".join(kept)


def lint_translation_block(
    block: Dict[str, Any],
    lang: str,
    is_parent: bool = False,
    brand: str = "",
) -> List[str]:
    """Return a list of hard validation errors for a translated EN or AR block."""
    errs: List[str] = []
    title = str(block.get("title", "") or "").strip()
    bullets = block.get("bullets") or []
    desc = str(block.get("description", "") or "").strip()
    kw = str(block.get("keywords", "") or "").strip()
    color = str(block.get("color", "") or "").strip()

    if not title:
        errs.append(f"{lang}: empty title")
    elif len(title) > 200:
        errs.append(f"{lang}: title > 200 chars ({len(title)})")
    if any(d in title for d in FORBIDDEN_DASHES):
        errs.append(f"{lang}: title contains em/en-dash")

    if not isinstance(bullets, list) or len(bullets) != 5:
        errs.append(f"{lang}: must have exactly 5 bullets (got {len(bullets) if isinstance(bullets, list) else type(bullets)})")
    else:
        for i, b in enumerate(bullets, start=1):
            bs = str(b or "").strip()
            if not bs:
                errs.append(f"{lang}: bullet #{i} empty")
            elif len(bs) > 500:
                errs.append(f"{lang}: bullet #{i} > 500 chars ({len(bs)})")
            if any(d in bs for d in FORBIDDEN_DASHES):
                errs.append(f"{lang}: bullet #{i} contains em/en-dash")

    if not desc:
        errs.append(f"{lang}: empty description")
    elif len(desc) > 2000:
        errs.append(f"{lang}: description > 2000 chars ({len(desc)})")
    if any(d in desc for d in FORBIDDEN_DASHES):
        errs.append(f"{lang}: description contains em/en-dash")

    if not kw:
        errs.append(f"{lang}: empty keywords")
    elif len(kw.encode("utf-8")) > 249:
        errs.append(f"{lang}: keywords > 249 UTF-8 bytes ({len(kw.encode('utf-8'))})")

    if not is_parent and not color:
        errs.append(f"{lang}: empty localized color name")

    # Sensitive keyword check
    all_text = " ".join([title, desc, kw] + [str(b) for b in (bullets if isinstance(bullets, list) else [])])
    for pat, _ in MENA_SANITIZE_RULES:
        if pat.search(all_text):
            errs.append(f"{lang}: contains MENA-sensitive term matching {pat.pattern}")

    if lang == "ar_AE":
        if not ARABIC_RE.search(title):
            errs.append("ar_AE: title has no Arabic characters")
        if not ARABIC_RE.search(desc):
            errs.append("ar_AE: description has no Arabic characters")
        if isinstance(bullets, list) and any(not ARABIC_RE.search(str(b)) for b in bullets):
            errs.append("ar_AE: one or more bullets lack Arabic characters")
        if not is_parent and color and not ARABIC_RE.search(color):
            errs.append("ar_AE: color has no Arabic characters")
        # Catch hybrid Latin+Arabic gibberish tokens (e.g. "faldة") and stray non-brand Latin words
        ar_fields = [("title", title), ("description", desc), ("keywords", kw), ("color", color)] + [
            (f"bullet#{i}", str(b)) for i, b in enumerate(bullets if isinstance(bullets, list) else [], start=1)
        ]
        brand_tokens = {w.lower() for w in re.findall(r"[A-Za-z]+", brand or "")}
        allowed_latin = ALLOWED_AR_LATIN_WORDS | brand_tokens
        for fname, fval in ar_fields:
            if MIXED_SCRIPT_RE.search(fval):
                errs.append(f"ar_AE: {fname} contains mixed Latin+Arabic token")
            bad_latin = [w for w in LATIN_WORD_RE.findall(fval) if w.lower() not in allowed_latin]
            if bad_latin:
                errs.append(f"ar_AE: {fname} contains stray Latin words {bad_latin[:3]}")

    return errs


def call_cli_json(prompt: str, cli: str = "auto", timeout_s: int = 180) -> Dict[str, Any]:
    """Invoke a free local AI CLI (agy -> codex -> claude) non-interactively and parse JSON."""
    guard = (
        "IMPORTANT: Do NOT use any tools, do NOT read or write files, and do NOT run shell commands. "
        "Output ONLY a single valid JSON object with no markdown fences and no surrounding commentary.\n\n"
    )
    full_prompt = guard + prompt

    candidates = ["agy", "codex", "claude"] if cli == "auto" else [cli]
    errors: List[str] = []

    for name in candidates:
        exe = shutil.which(name)
        if not exe:
            errors.append(f"{name}: not installed")
            continue
        try:
            if name == "agy":
                cmd = [exe, "--print", full_prompt, "--print-timeout", "3m"]
                cp = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout_s)
            elif name == "codex":
                cmd = [exe, "exec", "--skip-git-repo-check", "-"]
                cp = subprocess.run(cmd, input=full_prompt, capture_output=True, text=True, timeout=timeout_s)
            elif name == "claude":
                cmd = [exe, "-p", "-", "--no-session-persistence", "--tools", "", "--output-format", "text"]
                cp = subprocess.run(cmd, input=full_prompt, capture_output=True, text=True, timeout=timeout_s)
            else:
                errors.append(f"{name}: unsupported CLI")
                continue

            out_txt = (cp.stdout or "").strip()
            err_txt = (cp.stderr or "").strip()
            if cp.returncode != 0:
                errors.append(f"{name} rc={cp.returncode}: {(out_txt or err_txt)[:180]}")
                continue
            s0, s1 = out_txt.find("{"), out_txt.rfind("}")
            if s0 < 0 or s1 <= s0:
                errors.append(f"{name}: no JSON in output: {out_txt[:180]}")
                continue
            return json.loads(out_txt[s0 : s1 + 1])
        except json.JSONDecodeError as je:
            # Propagate JSONDecodeError when only 1 CLI was requested or on last fallback so retry loop fixes it
            errors.append(f"{name} JSONDecodeError: {je}")
            if name == candidates[-1]:
                raise
        except Exception as exc:
            errors.append(f"{name} error: {exc}")

    raise RuntimeError("All free AI CLIs failed: " + " | ".join(errors))


def call_openai_json(api_key: str, prompt: str, model: str = "gpt-5.2") -> Dict[str, Any]:
    r = requests.post(
        "https://api.openai.com/v1/responses",
        headers={"Authorization": f"Bearer {api_key}", "Content-Type": "application/json"},
        json={"model": model, "reasoning": {"effort": "low"}, "input": prompt},
        timeout=90,
    )
    if r.status_code != 200:
        raise RuntimeError(f"OpenAI HTTP {r.status_code}: {r.text[:250]}")
    out_txt = ""
    for item in r.json().get("output", []):
        for c in item.get("content", []):
            if c.get("type") == "output_text":
                out_txt += c.get("text", "")
    s0, s1 = out_txt.find("{"), out_txt.rfind("}")
    if s0 < 0 or s1 <= s0:
        raise RuntimeError(f"OpenAI did not return JSON: {out_txt[:200]}")
    return json.loads(out_txt[s0 : s1 + 1])


def build_child_title_with_size(base_title: str, eu_size: str, letter_size: str, lang: str) -> str:
    """Append clean EU size suffix without exceeding 200 chars or duplicating existing suffix."""
    clean = re.sub(r"\s*\([^)]*(?:EU|US|UK|\b[XSML]{1,3}\b|\b\d{2}\b)[^)]*\)\s*$", "", base_title).strip()
    if eu_size and letter_size and letter_size != eu_size:
        suffix = f" ({letter_size} = EU {eu_size})" if lang == "en_AE" else f" (مقاس {letter_size} = أوروبي {eu_size})"
    elif eu_size:
        suffix = f" (EU {eu_size})" if lang == "en_AE" else f" (مقاس أوروبي {eu_size})"
    elif letter_size:
        suffix = f" ({letter_size})" if lang == "en_AE" else f" (مقاس {letter_size})"
    else:
        suffix = ""

    max_base = 200 - len(suffix)
    if len(clean) > max_base:
        clean = clean[: max_base].rsplit(" ", 1)[0].strip()
    return f"{clean}{suffix}"


def _group_prompt(
    brand: str,
    product_type: str,
    is_parent: bool,
    canonical_color: str,
    sample_item: Dict[str, Any],
) -> str:
    titles_str = json.dumps(sample_item.get("titles_by_mp", {}), ensure_ascii=False)
    bullets_str = json.dumps(sample_item.get("bullets_by_mp", {}), ensure_ascii=False)
    desc_str = json.dumps(sample_item.get("desc_by_mp", {}), ensure_ascii=False)
    kw_str = json.dumps(sample_item.get("keywords_by_mp", {}), ensure_ascii=False)
    colors_str = json.dumps(sample_item.get("colors_by_mp", {}), ensure_ascii=False)
    fabric = sample_item.get("fabric_type") or sample_item.get("material") or ""
    gender = sample_item.get("target_gender") or ""

    scope_line = (
        "This is the PARENT variation listing (do NOT include a specific color or size in the title)."
        if is_parent
        else f"This is a CHILD color group with canonical color '{canonical_color}'. Include this color naturally in the title, but do NOT include any size in the title (size suffix will be appended per SKU)."
    )

    return f"""You are a senior Amazon.sa & Amazon.ae (Gulf / MENA) e-commerce copywriter.
Create high-converting, accurate, policy-compliant bilingual Amazon listing copy in BOTH English (en_AE) and natural Gulf/Modern Standard Arabic (ar_AE) from the live EU source data below.

Brand: {brand}
Product Type: {product_type}
Target Gender: {gender}
Material / Fabric: {fabric}
{scope_line}

Source titles by marketplace: {titles_str}
Source colors by marketplace: {colors_str}
Source bullet points by marketplace: {bullets_str}
Source descriptions by marketplace: {desc_str}
Source keywords by marketplace: {kw_str}

STRICT RULES:
1. Never invent features, fabrics, or accessories not supported by the source data.
2. Expand thin descriptions cleanly (400-1200 chars, plain text or <p> paragraphs, strictly <= 2000 chars) grounded strictly in the source attributes/bullets.
3. Produce EXACTLY 5 concise, high-clarity bullet points (each <= 420 chars) for BOTH en_AE and ar_AE.
4. Titles MUST be <= 170 chars (leaving room for EU size suffix), natural Amazon style, brand name '{brand}' preserved in Latin or accurate Arabic+Latin.
5. NEVER use em-dashes (—) or en-dashes (–) anywhere; use plain hyphen (-) or comma instead.
6. NEVER include US/UK size numbers or inches in Arabic; use EU sizing and metric cm only if measurements are mentioned.
7. NEVER use culturally inappropriate words (stripper, pole dance, sexy, fetish, erotic, satan). Use elegant modest/evening fashion wording.
8. Backend keywords (`keywords`): space-separated high-intent search terms with NO commas, NO brand name repetition, strictly <= 230 UTF-8 bytes (remember: Arabic characters are 2 bytes each, so keep Arabic keywords to ~105 characters max!). For `ar_AE.keywords`, use PURE Arabic search terms ONLY (ZERO English/Latin words).
9. For `color`: provide the clean English color name for `en_AE` and clean Arabic color name for `ar_AE` (empty string if parent).
10. CRITICAL FOR `ar_AE`: Write ONLY natural Arabic script in title, color, bullets, description, and keywords. NEVER leave English words (like Slingback, UV, Pumps, Rainbow, Kaftan, Thobe, Djellaba, Heels) in Arabic fields — translate them cleanly into natural Gulf/MSA Arabic. Keep the Latin brand name '{brand}' separated by spaces (NEVER attach Arabic prefixes like بـ or لـ directly to Latin letters).

Return ONLY valid JSON with this exact schema (no markdown fences):
{{
  "en_AE": {{
    "title": "...",
    "color": "...",
    "bullets": ["...", "...", "...", "...", "..."],
    "description": "...",
    "keywords": "..."
  }},
  "ar_AE": {{
    "title": "...",
    "color": "...",
    "bullets": ["...", "...", "...", "...", "..."],
    "description": "...",
    "keywords": "..."
  }}
}}"""


def translate_with_validation(
    api_key: str,
    prompt: str,
    is_parent: bool,
    brand: str = "",
    max_attempts: int = 3,
    backend: str = "cli",
    cli: str = "auto",
) -> Dict[str, Any]:
    last_errors: List[str] = []
    for attempt in range(max_attempts):
        model = "gpt-5.2"
        full_prompt = prompt
        if last_errors:
            full_prompt += "\n\nPREVIOUS ATTEMPT FAILED THESE CHECKS — FIX EVERY ONE:\n- " + "\n- ".join(last_errors)
        try:
            if backend == "openai":
                raw = call_openai_json(api_key, full_prompt, model=model)
            else:
                raw = call_cli_json(full_prompt, cli=cli)
        except json.JSONDecodeError as je:
            last_errors = [f"Return strictly valid JSON with properly escaped quotes (previous parse error: {je})"]
            print(f"    [JSON RETRY {attempt + 1}/{max_attempts}] {je}")
            continue
        # Deterministically sanitize & enforce UTF-8 byte trim on keywords
        for lang in ("en_AE", "ar_AE"):
            blk = raw.get(lang) or {}
            def _clean_field(s: str) -> str:
                s = sanitize_mena_text(s)
                if lang == "ar_AE":
                    # Separate accidentally glued Latin+Arabic tokens (e.g. "بـMusuly" or "Musuly،")
                    s = re.sub(r"([A-Za-z])([\u0600-\u06FF])", r"\1 \2", s)
                    s = re.sub(r"([\u0600-\u06FF])([A-Za-z])", r"\1 \2", s)
                    s = re.sub(r"\s{2,}", " ", s).strip()
                return s
            blk["title"] = _clean_field(str(blk.get("title", "")))
            blk["color"] = _clean_field(str(blk.get("color", ""))) if not is_parent else ""
            blk["bullets"] = [_clean_field(str(b)) for b in (blk.get("bullets") or [])]
            blk["description"] = _clean_field(str(blk.get("description", "")))
            kw_raw = sanitize_mena_text(str(blk.get("keywords", ""))).replace(",", " ")
            if lang == "ar_AE":
                kw_raw = " ".join(w for w in kw_raw.split() if not re.search(r"[A-Za-z]", w))
            blk["keywords"] = trim_utf8_bytes(kw_raw, 245)
            raw[lang] = blk

        errs = lint_translation_block(raw.get("en_AE", {}), "en_AE", is_parent=is_parent, brand=brand) + lint_translation_block(
            raw.get("ar_AE", {}), "ar_AE", is_parent=is_parent, brand=brand
        )
        if not errs:
            return raw
        last_errors = errs
        print(f"    [LINT RETRY {attempt + 1}/{max_attempts}] {errs}")
    raise RuntimeError(f"Translation failed validation after {max_attempts} attempts: {last_errors}")


def render_preview_markdown(family: Dict[str, Any], trans: Dict[str, Any]) -> str:
    lines: List[str] = []
    parent = family.get("parent")
    pid = parent["sku"] if parent else family["seed_sku"]
    lines.append(f"# Bilingual MENA Translation Preview — `{pid}`\n")
    lines.append(f"- **Brand:** {(parent or family['children'][0]).get('brand', '')}")
    lines.append(f"- **Product Type:** {(parent or family['children'][0]).get('product_type', '')}")
    lines.append(f"- **Children:** {len(family['children'])} SKUs\n")

    if parent and "parent" in trans:
        lines.append("## Parent Listing\n")
        for lang in ("en_AE", "ar_AE"):
            blk = trans["parent"][lang]
            lines.append(f"### `{lang}`")
            lines.append(f"- **Title ({len(blk['title'])} ch):** {blk['title']}")
            for idx, b in enumerate(blk["bullets"], start=1):
                lines.append(f"- **Bullet {idx}:** {b}")
            lines.append(f"- **Description ({len(blk['description'])} ch):** {blk['description']}")
            lines.append(f"- **Keywords ({len(blk['keywords'].encode('utf-8'))} B):** `{blk['keywords']}`\n")

    lines.append("## Color Groups & Child Titles\n")
    for color_key, grp in trans.get("colors", {}).items():
        lines.append(f"### Color: `{color_key}`")
        for lang in ("en_AE", "ar_AE"):
            blk = grp[lang]
            lines.append(f"#### `{lang}` — Color label: `{blk['color']}`")
            lines.append(f"- **Base Title:** {blk['title']}")
            for idx, b in enumerate(blk["bullets"], start=1):
                lines.append(f"- **Bullet {idx}:** {b}")
            lines.append(f"- **Description ({len(blk['description'])} ch):** {blk['description']}")
            lines.append(f"- **Keywords ({len(blk['keywords'].encode('utf-8'))} B):** `{blk['keywords']}`")
        lines.append("\n**Sample Child Titles (all sizes in this color):**")
        for ch in family["children"]:
            if ch["canonical_color"] == color_key:
                sku = ch["sku"]
                ct = trans["children_titles"][sku]
                lines.append(f"- `{sku}` ({ch['asin']}, EU {ch['eu_size_display'] or '?'}): `{ct['en_AE']}` | `{ct['ar_AE']}`")
        lines.append("")
    return "\n".join(lines)


def main() -> int:
    ap = argparse.ArgumentParser(description="Translate extracted family into bilingual en_AE + ar_AE MENA copy.")
    ap.add_argument("--family-dir", required=True, help="Directory containing source_family.json")
    ap.add_argument("--force", action="store_true", help="Ignore cached translations and regenerate")
    ap.add_argument(
        "--backend",
        choices=("cli", "openai"),
        default=os.environ.get("MENA_AI_BACKEND", "cli"),
        help="AI backend: 'cli' (default, FREE local agy/codex/claude CLI) or 'openai' (paid API, opt-in only)",
    )
    ap.add_argument(
        "--cli",
        choices=("auto", "agy", "codex", "claude"),
        default=os.environ.get("MENA_AI_CLI", "auto"),
        help="Local CLI to use when --backend=cli (default: auto -> agy, codex, claude)",
    )
    args = ap.parse_args()

    fdir = Path(args.family_dir)
    src_path = fdir / "source_family.json"
    if not src_path.exists():
        print(f"Missing {src_path}. Run extract_family.py first.", file=sys.stderr)
        return 1

    family = json.loads(src_path.read_text(encoding="utf-8"))
    out_path = fdir / "translations_mena.json"
    cache = json.loads(out_path.read_text(encoding="utf-8")) if (out_path.exists() and not args.force) else {}
    cache.setdefault("hashes", {})
    cache.setdefault("colors", {})
    cache.setdefault("children_titles", {})

    api_key = ""
    if args.backend == "openai":
        api_key = load_openai_key()
        if not api_key:
            print("Missing OpenAI API key in keyring/settings.ini.", file=sys.stderr)
            return 1

    children = family.get("children") or []
    parent = family.get("parent")
    brand = (parent or children[0]).get("brand", "")
    pt = (parent or children[0]).get("product_type", "DRESS")

    # 1. Translate Parent (using richest child's bullets/desc as grounding since parent rows often lack bullets)
    if parent:
        richest_child = max(children, key=lambda c: len(c.get("bullets_by_mp", {}).get("FR", [])) + len(c.get("desc_by_mp", {}).get("FR", "")))
        parent_grounding = dict(richest_child)
        parent_grounding["titles_by_mp"] = parent.get("titles_by_mp") or richest_child.get("titles_by_mp", {})
        p_hash = hashlib.sha256(json.dumps(parent_grounding, sort_keys=True, ensure_ascii=False).encode("utf-8")).hexdigest()[:16]
        if cache.get("parent") and cache["hashes"].get("parent") == p_hash:
            print("  [CACHE HIT] Parent translation")
        else:
            print(f"  [TRANSLATING via {args.backend}:{args.cli}] Parent {parent['sku']}...")
            prompt = _group_prompt(brand, pt, True, "", parent_grounding)
            cache["parent"] = translate_with_validation(
                api_key, prompt, is_parent=True, brand=brand, backend=args.backend, cli=args.cli
            )
            cache["hashes"]["parent"] = p_hash
            out_path.write_text(json.dumps(cache, ensure_ascii=False, indent=2), encoding="utf-8")

    # 2. Translate once per canonical color group
    by_color: Dict[str, List[Dict[str, Any]]] = {}
    for ch in children:
        by_color.setdefault(ch["canonical_color"], []).append(ch)

    for color_key, grp in sorted(by_color.items()):
        rep = max(grp, key=lambda c: len(c.get("bullets_by_mp", {}).get("FR", [])) + len(c.get("desc_by_mp", {}).get("FR", "")))
        c_hash = hashlib.sha256(json.dumps({
            "color": color_key,
            "titles": rep.get("titles_by_mp"),
            "bullets": rep.get("bullets_by_mp"),
            "desc": rep.get("desc_by_mp"),
            "kw": rep.get("keywords_by_mp"),
            "fabric": rep.get("fabric_type"),
        }, sort_keys=True, ensure_ascii=False).encode("utf-8")).hexdigest()[:16]
        if color_key in cache["colors"] and cache["hashes"].get(f"color:{color_key}") == c_hash:
            print(f"  [CACHE HIT] Color '{color_key}'")
        else:
            print(f"  [TRANSLATING via {args.backend}:{args.cli}] Color '{color_key}' ({len(grp)} sizes)...")
            prompt = _group_prompt(brand, pt, False, color_key, rep)
            cache["colors"][color_key] = translate_with_validation(
                api_key, prompt, is_parent=False, brand=brand, backend=args.backend, cli=args.cli
            )
            cache["hashes"][f"color:{color_key}"] = c_hash
            out_path.write_text(json.dumps(cache, ensure_ascii=False, indent=2), encoding="utf-8")

        for ch in grp:
            cache["children_titles"][ch["sku"]] = {
                "en_AE": build_child_title_with_size(cache["colors"][color_key]["en_AE"]["title"], ch["eu_size_display"], ch["letter_size"], "en_AE"),
                "ar_AE": build_child_title_with_size(cache["colors"][color_key]["ar_AE"]["title"], ch["eu_size_display"], ch["letter_size"], "ar_AE"),
            }

    out_path.write_text(json.dumps(cache, ensure_ascii=False, indent=2), encoding="utf-8")
    preview_path = fdir / "preview_translations.md"
    preview_path.write_text(render_preview_markdown(family, cache), encoding="utf-8")
    print(f"\nSaved {out_path}")
    print(f"Saved {preview_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
