#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Safe Chrome CDP attachment helper for connecting Playwright to the user's
already-running Google Chrome instance without closing open tabs or windows.

Supports:
  1. Chrome 144+ live toggle (`chrome://inspect/#remote-debugging` ->
     "Allow remote debugging for this browser instance"), which creates
     `/home/cedric/.config/google-chrome/DevToolsActivePort`.
  2. Explicit CDP HTTP endpoints (`http://127.0.0.1:9222`, `http://127.0.0.1:9223`).

Strict safety rules:
  - Never copies or reads Cookies / Local State files.
  - Never calls `browser.close()` (which would shut down the user's Chrome).
  - Never attempts to solve, click through, wait out, or bypass any CAPTCHA or
    anti-bot challenge; raises `CaptchaBlockedError` (exit code 42) immediately.
"""

from __future__ import annotations

import contextlib
import os
import socket
from pathlib import Path
from typing import Generator, Optional, Tuple

from playwright.sync_api import Browser, BrowserContext, Page, sync_playwright


DEVTOOLS_PORT_FILES = [
    Path("/home/cedric/.config/google-chrome/DevToolsActivePort"),
    Path("/home/cedric/.config/chromium/DevToolsActivePort"),
]

FALLBACK_HTTP_PORTS = (9222, 9223)


class CaptchaBlockedError(RuntimeError):
    """Raised immediately when a CAPTCHA or anti-bot gate is encountered."""


class ChromeCdpUnavailableError(RuntimeError):
    """Raised when Chrome remote debugging is not enabled yet."""


def _is_port_listening(port: int, host: str = "127.0.0.1") -> bool:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.settimeout(0.6)
        return s.connect_ex((host, port)) == 0


def resolve_cdp_endpoint(explicit_endpoint: Optional[str] = None) -> str:
    """Resolve ws:// or http:// CDP endpoint for the user's running Chrome."""
    if explicit_endpoint:
        return explicit_endpoint

    env_ep = os.environ.get("CHROME_CDP_ENDPOINT", "").strip()
    if env_ep:
        return env_ep

    for p in DEVTOOLS_PORT_FILES:
        if p.exists():
            lines = [ln.strip() for ln in p.read_text(encoding="utf-8", errors="replace").splitlines() if ln.strip()]
            if len(lines) >= 2 and lines[0].isdigit():
                port = int(lines[0])
                ws_path = lines[1] if lines[1].startswith("/") else "/" + lines[1]
                if _is_port_listening(port):
                    return f"ws://127.0.0.1:{port}{ws_path}"

    for port in FALLBACK_HTTP_PORTS:
        if _is_port_listening(port):
            return f"http://127.0.0.1:{port}"

    raise ChromeCdpUnavailableError(
        "Chrome remote debugging is not active yet.\n"
        "In your open Google Chrome window:\n"
        "  1. Paste  chrome://inspect/#remote-debugging  in the address bar\n"
        "  2. Tick   'Allow remote debugging for this browser instance'\n"
        "Then re-run the script."
    )


@contextlib.contextmanager
def attach_user_chrome(
    explicit_endpoint: Optional[str] = None,
) -> Generator[Tuple[Browser, BrowserContext], None, None]:
    """Attach Playwright to the user's Chrome and detach safely without closing Chrome."""
    endpoint = resolve_cdp_endpoint(explicit_endpoint)
    pw = sync_playwright().start()
    browser: Optional[Browser] = None
    try:
        browser = pw.chromium.connect_over_cdp(endpoint, timeout=60000)
        if not browser.contexts:
            raise ChromeCdpUnavailableError(f"Connected to {endpoint}, but no browser contexts were exposed.")
        yield browser, browser.contexts[0]
    finally:
        # Never call browser.close() on an attached user browser!
        # Stopping Playwright cleanly detaches the CDP websocket while leaving Chrome open.
        try:
            pw.stop()
        except Exception:
            pass


def check_for_captcha_or_login(page: Page, site_label: str = "site") -> None:
    """Raise CaptchaBlockedError immediately if a CAPTCHA, verification, or login wall is shown."""
    info = page.evaluate(
        """() => {
            const url = window.location.href || '';
            const title = document.title || '';
            const body = document.body ? document.body.innerText.slice(0, 1500) : '';
            const hasChallengeDom = !!(
                document.querySelector('#baxia-dialog-content, .nc-container, #nc_1_n1z') ||
                document.querySelector('iframe[src*="recaptcha"], iframe[src*="hcaptcha"], iframe[src*="turnstile"]') ||
                document.querySelector('.cf-turnstile, .g-recaptcha, .h-captcha')
            );
            const is1688Gate = (
                url.includes('sec.1688.com') ||
                url.includes('punish') ||
                url.includes('login.1688.com') ||
                url.includes('pass.1688.com') ||
                title.includes('验证码') ||
                body.includes('滑动验证') ||
                body.includes('请按住滑块')
            );
            const isGs1Login = (
                url.includes('gs1.fr') &&
                (url.includes('/login') || url.includes('connexion') || url.includes('auth'))
            );
            return { url, title, hasChallengeDom, is1688Gate, isGs1Login };
        }"""
    )
    if info.get("hasChallengeDom") or info.get("is1688Gate"):
        raise CaptchaBlockedError(
            f"[{site_label}] Verification / CAPTCHA or login gate detected at {info.get('url')} "
            f"(title={info.get('title')!r}). Stopping immediately so you can complete it directly in Chrome."
        )
    if info.get("isGs1Login"):
        raise CaptchaBlockedError(
            f"[{site_label}] GS1 France session is on a login page ({info.get('url')}). "
            "Please sign in inside your Chrome window and re-run."
        )
