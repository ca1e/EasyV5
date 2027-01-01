#!/usr/bin/env python3
"""Assemble web_flasher.html from the pieces in web_flasher/.

  web_flasher/core.c      -> core.wasm (zig cc, done before this script)
  web_flasher/ui.css      -> inline <style>
  web_flasher/ui_body.html-> inline <body>
  web_flasher/app_core.js -> inline <script>
  web_flasher/app_flash.js-> inline <script>
  web_flasher/shell.html  -> document skeleton with placeholders

The resulting HTML is completely self-contained: no <script src>, no <link>
stylesheet, no @import, no fetch/XHR, no CDN, no fonts.  The wasm module is
embedded as base64 in <script id="wasm-b64" type="application/octet-stream">.
"""
from __future__ import annotations

import base64
import hashlib
import re
import sys
from pathlib import Path

sys.stdout.reconfigure(encoding="utf-8")

ROOT = Path(__file__).resolve().parent
SRC = ROOT / "web_flasher"
SITE = ROOT.parent / "docs"
OUT = SITE / "web_flasher.html"


def read(name: str) -> str:
    return (SRC / name).read_text(encoding="utf-8")


def main() -> int:
    wasm = (SRC / "core.wasm").read_bytes()
    if wasm[:4] != b"\x00asm":
        print("core.wasm is missing or not a wasm module; run zig cc first", file=sys.stderr)
        return 1
    b64 = base64.b64encode(wasm).decode("ascii")

    # Guard against accidental early </script> termination from the payload.
    assert "<" not in b64 and "</" not in b64

    html = read("shell.html")
    parts = {
        "/*__CSS__*/": read("ui.css").rstrip(),
        "<!--__BODY__-->": read("ui_body.html").rstrip(),
        "__WASM_BASE64__": b64,
        "/*__CORE_JS__*/": read("app_core.js").rstrip(),
        "/*__FLASH_JS__*/": read("app_flash.js").rstrip(),
    }
    for marker, value in parts.items():
        if marker not in html:
            print(f"shell.html is missing placeholder {marker}", file=sys.stderr)
            return 1
        html = html.replace(marker, value)

    # ---- offline / self-contained checks -----------------------------------
    errors: list[str] = []
    # No external script/style/asset references.
    for m in re.finditer(r"<script\b([^>]*)>(.*?)</script>", html, re.S | re.I):
        attrs, body = m.group(1), m.group(2)
        if re.search(r"\bsrc\s*=", attrs, re.I):
            errors.append(f"external <script src> found: {attrs.strip()[:80]}")
        if not (attrs.strip() == 'id="wasm-b64" type="application/octet-stream"' or attrs.strip() == ""):
            errors.append(f"unexpected <script> attributes: {attrs.strip()[:80]}")
        if "wasm-b64" not in attrs:
            for u in re.findall(r"https?://[^\s\"'<>)]+", body):
                if not u.startswith("http://localhost"):
                    errors.append(f"inline JS contains an external URL: {u}")
    for m in re.finditer(r"<link\b([^>]*)>", html, re.I):
        if not re.search(r'href\s*=\s*"data:,"', m.group(1)):
            errors.append(f"unexpected <link>: {m.group(0)[:80]}")
    if re.search(r"@import\b", html, re.I):
        errors.append("CSS @import found")
    if re.search(r"url\(\s*['\"]?https?:", html, re.I):
        errors.append("external CSS url() found")
    if re.search(r"\b(fetch|XMLHttpRequest|WebSocket|EventSource|importScripts|sendBeacon)\s*\(", html):
        errors.append("network API call found in page")
    # Only textual localhost hint and the GitHub badge link may mention http(s)://.
    allowed_urls = ("http://localhost", "https://github.com/ca1e/EasyV5/")
    for m in re.finditer(r"https?://[^\s\"'<>)]+", html):
        if not m.group(0).startswith(allowed_urls):
            errors.append(f"unexpected external URL in page text: {m.group(0)}")
    leftover = re.findall(r"/\*__[A-Z0-9_]+__\*/|<!--__[A-Z0-9_]+__-->|__WASM_BASE64__", html)
    if leftover:
        errors.append(f"unresolved placeholders: {sorted(set(leftover))}")
    if errors:
        for e in errors:
            print("CHECK FAILED:", e, file=sys.stderr)
        return 1

    SITE.mkdir(parents=True, exist_ok=True)
    OUT.write_text(html, encoding="utf-8", newline="\n")
    data = OUT.read_bytes()
    print(f"wasm  : {len(wasm)} bytes, imports=0, base64={len(b64)} chars")
    print(f"output: {OUT} ({len(data)} bytes)")
    print(f"sha256: {hashlib.sha256(data).hexdigest()}")
    print("checks: no external script/style/asset/network API references")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
