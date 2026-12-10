#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Persistent single-connection Chrome CDP session daemon.

Connects to the user's Chrome ONCE (so the user only clicks Chrome's native
'Allow' prompt ONE TIME for the entire workflow) and serves sequential automation
commands over a private 0600 Unix domain socket until shut down cleanly.
Never calls `browser.close()`.
"""

from __future__ import annotations

import contextlib
import io
import json
import os
import socket
import sys
import traceback
from pathlib import Path
from typing import Any, Dict

from playwright.sync_api import sync_playwright

from chrome_cdp import resolve_cdp_endpoint

SOCK_PATH = "/tmp/create_page_chrome_daemon.sock"
READY_FILE = "/tmp/create_page_chrome_daemon.ready"


def send_cmd(payload: Dict[str, Any], timeout: float = 120.0) -> Dict[str, Any]:
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(timeout)
    s.connect(SOCK_PATH)
    try:
        data = (json.dumps(payload, ensure_ascii=False) + "\n").encode("utf-8")
        s.sendall(data)
        s.shutdown(socket.SHUT_WR)
        chunks = []
        while True:
            buf = s.recv(65536)
            if not buf:
                break
            chunks.append(buf)
        return json.loads(b"".join(chunks).decode("utf-8"))
    finally:
        s.close()


def run_server(connect_timeout_ms: int = 300000, notify_fifo: str | None = None) -> int:
    for p in (SOCK_PATH, READY_FILE):
        try:
            os.unlink(p)
        except FileNotFoundError:
            pass

    endpoint = resolve_cdp_endpoint()
    pw = sync_playwright().start()
    try:
        print(f"DAEMON: Connecting to Chrome CDP ({endpoint}) — click 'Allow' ONCE in Chrome...", flush=True)
        browser = pw.chromium.connect_over_cdp(endpoint, timeout=connect_timeout_ms)
        if not browser.contexts:
            print("DAEMON_ERROR: No browser contexts exposed.", file=sys.stderr, flush=True)
            return 1
        ctx = browser.contexts[0]
        state: Dict[str, Any] = {}

        srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        srv.bind(SOCK_PATH)
        os.chmod(SOCK_PATH, 0o600)
        srv.listen(4)
        Path(READY_FILE).write_text(f"{os.getpid()}\n{endpoint}\n", encoding="utf-8")
        print(f"DAEMON_READY: Connected to Chrome ({len(ctx.pages)} open tabs). Listening on {SOCK_PATH}", flush=True)
        if notify_fifo and os.path.exists(notify_fifo):
            try:
                fd = os.open(notify_fifo, os.O_WRONLY | os.O_NONBLOCK)
                os.write(fd, f"READY tabs={len(ctx.pages)}\n".encode("utf-8"))
                os.close(fd)
            except Exception:
                pass

        while True:
            conn, _ = srv.accept()
            try:
                raw_chunks = []
                while True:
                    b = conn.recv(65536)
                    if not b:
                        break
                    raw_chunks.append(b)
                req = json.loads(b"".join(raw_chunks).decode("utf-8"))
                action = req.get("action")

                if action == "ping":
                    resp = {"ok": True, "pages": [p.url for p in ctx.pages]}
                elif action == "shutdown":
                    resp = {"ok": True, "msg": "shutting down"}
                    conn.sendall(json.dumps(resp).encode("utf-8"))
                    conn.close()
                    break
                elif action == "exec":
                    code = req.get("code", "")
                    buf = io.StringIO()
                    ns: Dict[str, Any] = {
                        "browser": browser,
                        "ctx": ctx,
                        "state": state,
                        "result": None,
                    }
                    try:
                        with contextlib.redirect_stdout(buf):
                            exec(code, ns, ns)
                        resp = {"ok": True, "stdout": buf.getvalue(), "result": ns.get("result")}
                    except Exception as ex:
                        resp = {
                            "ok": False,
                            "stdout": buf.getvalue(),
                            "error": f"{type(ex).__name__}: {ex}",
                            "traceback": traceback.format_exc(),
                        }
                else:
                    resp = {"ok": False, "error": f"Unknown action: {action}"}

                conn.sendall(json.dumps(resp, ensure_ascii=False, default=str).encode("utf-8"))
            except Exception as ex:
                try:
                    conn.sendall(json.dumps({"ok": False, "error": str(ex)}).encode("utf-8"))
                except Exception:
                    pass
            finally:
                conn.close()

        srv.close()
    finally:
        for p in (SOCK_PATH, READY_FILE):
            try:
                os.unlink(p)
            except FileNotFoundError:
                pass
        try:
            pw.stop()
        except Exception:
            pass
    return 0


def main() -> int:
    if len(sys.argv) >= 2 and sys.argv[1] == "serve":
        t_ms = int(sys.argv[2]) if len(sys.argv) >= 3 else 300000
        fifo = sys.argv[3] if len(sys.argv) >= 4 else None
        return run_server(t_ms, fifo)
    if len(sys.argv) >= 2 and sys.argv[1] == "ping":
        print(json.dumps(send_cmd({"action": "ping"}), ensure_ascii=False, indent=2))
        return 0
    if len(sys.argv) >= 2 and sys.argv[1] == "shutdown":
        print(json.dumps(send_cmd({"action": "shutdown"}), ensure_ascii=False, indent=2))
        return 0
    if len(sys.argv) >= 2 and sys.argv[1] == "exec":
        code = sys.stdin.read() if len(sys.argv) == 2 else Path(sys.argv[2]).read_text(encoding="utf-8")
        resp = send_cmd({"action": "exec", "code": code}, timeout=180.0)
        if resp.get("stdout"):
            print(resp["stdout"], end="")
        if not resp.get("ok"):
            print(resp.get("traceback") or resp.get("error"), file=sys.stderr)
            return 1
        if resp.get("result") is not None:
            print(json.dumps(resp["result"], ensure_ascii=False, indent=2))
        return 0
    print("Usage: chrome_daemon.py {serve [timeout_ms]|ping|exec [file.py]|shutdown}", file=sys.stderr)
    return 1


if __name__ == "__main__":
    sys.exit(main())
