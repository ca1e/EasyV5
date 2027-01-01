#!/usr/bin/env python3
"""Extract every zlib-compressed entry stored in the V5 updater's overlay.

Each file entry in the overlay archive:
    u32 name_len, u32 usize, u32 tag, u32 flags,
    name[name_len],
    u32 usize, u32 csize,
    zlib stream[csize],
    trailer[5]

Writes all entries under OUTPUT_DIR preserving relative paths and a
manifest.tsv describing every entry (archive offset, sizes, flags, SHA-256).
"""

from __future__ import annotations

import argparse
import hashlib
import struct
import sys
import zlib
from pathlib import Path

from extract_v595_firmware import find_default_exe, parse_entry_name, pe_overlay_offset

PROJECT_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_OUTPUT = PROJECT_ROOT / "firmware" / "v595_archive"


def iter_entries(data: bytes):
    """Yield (offset, csize, name, tag, flags, payload) for each zlib entry."""
    start = pe_overlay_offset(data)
    i = start
    n = len(data)
    while i < n - 2:
        if data[i] == 0x78 and data[i + 1] in (0x01, 0x5E, 0x9C, 0xDA):
            try:
                dec = zlib.decompressobj()
                payload = dec.decompress(data[i : i + 8 * 1024 * 1024])
                if dec.eof and not dec.unconsumed_tail and len(payload) >= 16:
                    consumed = len(data[i : i + 8 * 1024 * 1024]) - len(dec.unused_data)
                    name = parse_entry_name(data, i, len(payload))
                    if name:
                        end = i - 8
                        hdr = end - len(name) - 16
                        _nl, _us, tag, flags = struct.unpack_from("<IIII", data, hdr)
                        yield i, consumed, name, tag, flags, payload
                        i += consumed
                        continue
            except Exception:
                pass
        i += 1


def safe_rel(name: str) -> Path:
    parts = [p for p in name.replace("/", "\\").split("\\") if p not in ("", ".", "..")]
    if not parts:
        raise ValueError("empty name")
    return Path(*parts)


def main(argv: list[str] | None = None) -> int:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("exe", nargs="?", help="path to V5.9.5固件.exe")
    ap.add_argument("-o", "--output", default=str(DEFAULT_OUTPUT))
    args = ap.parse_args(argv)

    exe = Path(args.exe) if args.exe else find_default_exe()
    out = Path(args.output)
    data = exe.read_bytes()

    rows = []
    total_u = total_c = 0
    for idx, (off, csize, name, tag, flags, payload) in enumerate(iter_entries(data), 1):
        rel = safe_rel(name)
        dst = out / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(payload)
        rows.append(
            (
                idx,
                f"0x{off:08X}",
                name,
                len(payload),
                csize,
                f"0x{flags:08X}",
                f"0x{tag:08X}",
                hashlib.sha256(payload).hexdigest(),
            )
        )
        total_u += len(payload)
        total_c += csize

    out.mkdir(parents=True, exist_ok=True)
    manifest = out / "manifest.tsv"
    with manifest.open("w", encoding="utf-8", newline="\n") as fh:
        fh.write("index\toffset\tname\tusize\tcsize\tflags\ttag\tsha256\n")
        for r in rows:
            fh.write("\t".join(map(str, r)) + "\n")

    print(f"EXE     : {exe}")
    print(f"Entries : {len(rows)}")
    print(f"Compressed total   : {total_c} bytes")
    print(f"Uncompressed total : {total_u} bytes")
    print(f"Output  : {out.resolve()}")
    print(f"Manifest: {manifest.resolve()}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
