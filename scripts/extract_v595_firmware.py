#!/usr/bin/env python3
"""Extract the firmware images embedded in the V5 firmware updater .exe.

The Delphi updater carries a zlib-compressed virtual archive in its PE overlay.
Each file entry is laid out as:

    u32 name_len, u32 usize, u32 tag, u32 flags,
    u8  name[name_len],
    u32 usize, u32 csize,
    u8  zlib_stream[csize],
    u8  trailer[5]

Top-level .hex firmware files are extracted and also converted to raw .bin
images (Intel HEX checksums are validated first).

Usage:
    python extract_v595_firmware.py [V5.9.5固件.exe] [-o OUTPUT_DIR]
"""

from __future__ import annotations

import argparse
import hashlib
import re
import struct
import sys
import zlib
from pathlib import Path

STREAM_ID = re.compile(r"[\w.\-]+\.(?:hex|bin)$", re.IGNORECASE)
PROJECT_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_OUTPUT = PROJECT_ROOT / "firmware" / "v595"


def pe_overlay_offset(data: bytes) -> int:
    e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
    if data[e_lfanew : e_lfanew + 4] != b"PE\0\0":
        raise ValueError("not a PE file")
    coff = e_lfanew + 4
    nsec = struct.unpack_from("<H", data, coff + 2)[0]
    opt_size = struct.unpack_from("<H", data, coff + 16)[0]
    sec_off = coff + 20 + opt_size
    end = 0
    for i in range(nsec):
        s = sec_off + i * 40
        raw_size, raw_ptr = struct.unpack_from("<II", data, s + 16)
        if raw_size:
            end = max(end, raw_ptr + raw_size)
    return end


def parse_entry_name(data: bytes, stream_off: int, usize: int) -> str | None:
    usize2, csize = struct.unpack_from("<II", data, stream_off - 8)
    if usize2 != usize:
        return None
    # Header is 16 bytes immediately before the name; name ends right before
    # the duplicated (usize, csize) pair. Try candidate name lengths.
    end = stream_off - 8
    for name_len in range(1, 400):
        start = end - name_len
        hdr = start - 16
        if hdr < 0:
            break
        nl, us = struct.unpack_from("<II", data, hdr)
        if nl == name_len and us == usize:
            raw = data[start:end]
            if all(32 <= c < 127 for c in raw):
                return raw.decode("ascii")
    return None


def extract_files(data: bytes) -> dict[str, bytes]:
    start = pe_overlay_offset(data)
    files: dict[str, bytes] = {}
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
                        files[name] = payload
                        i += consumed
                        continue
            except Exception:
                pass
        i += 1
    return files


def parse_ihex(text: bytes):
    """Return (bytes_by_address, segment_list, start_linear, record_count)."""
    mem: dict[int, int] = {}
    upper = 0
    start_linear = None
    nrec = 0
    for lineno, raw in enumerate(text.splitlines(), 1):
        raw = raw.strip()
        if not raw:
            continue
        if not raw.startswith(b":"):
            raise ValueError(f"line {lineno}: missing ':'")
        rec = bytes.fromhex(raw[1:].decode("ascii"))
        if len(rec) < 5 or rec[0] != len(rec) - 5:
            raise ValueError(f"line {lineno}: bad length")
        if sum(rec) & 0xFF:
            raise ValueError(f"line {lineno}: bad checksum")
        nrec += 1
        count, addr, typ = rec[0], (rec[1] << 8) | rec[2], rec[3]
        payload = rec[4 : 4 + count]
        if typ == 0:
            for k, b in enumerate(payload):
                mem[upper + addr + k] = b
        elif typ == 1:
            break
        elif typ == 2:
            upper = struct.unpack(">H", payload)[0] << 4
        elif typ == 4:
            upper = struct.unpack(">H", payload)[0] << 16
        elif typ == 5:
            start_linear = struct.unpack(">I", payload)[0]
        else:
            raise ValueError(f"line {lineno}: unsupported record type {typ}")
    return mem, start_linear, nrec


def segments_of(addresses: list[int]) -> list[tuple[int, int]]:
    segs: list[list[int]] = []
    for a in addresses:
        if segs and a == segs[-1][1] + 1:
            segs[-1][1] = a
        else:
            segs.append([a, a])
    return [(a, b) for a, b in segs]


def hex_to_bin(hex_path: Path, bin_path: Path) -> dict:
    text = hex_path.read_bytes()
    mem, start_linear, nrec = parse_ihex(text)
    addrs = sorted(mem)
    lo, hi = addrs[0], addrs[-1]
    segs = segments_of(addrs)
    image = bytes(mem.get(a, 0xFF) for a in range(lo, hi + 1))
    bin_path.write_bytes(image)
    sp, reset = struct.unpack_from("<II", image, 0)
    return {
        "records": nrec,
        "start_linear": start_linear,
        "base": lo,
        "end": hi,
        "size": len(image),
        "segments": segs,
        "filled_gaps": len(image) - len(mem),
        "sp": sp,
        "reset": reset,
        "sha256": hashlib.sha256(image).hexdigest(),
    }


def find_default_exe() -> Path:
    downloads = Path.home() / "Downloads"
    cands = sorted(downloads.glob("V5.9.5*.exe"))
    if not cands:
        raise FileNotFoundError(f"V5.9.5*.exe not found in {downloads}")
    return cands[0]


def main(argv: list[str] | None = None) -> int:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("exe", nargs="?", help="path to V5.9.5固件.exe")
    parser.add_argument("-o", "--output", default=str(DEFAULT_OUTPUT), help="output directory")
    args = parser.parse_args(argv)

    exe = Path(args.exe) if args.exe else find_default_exe()
    out = Path(args.output)
    out.mkdir(parents=True, exist_ok=True)

    data = exe.read_bytes()
    print(f"EXE    : {exe}")
    print(f"Size   : {len(data)} bytes")
    print(f"SHA256 : {hashlib.sha256(data).hexdigest()}")
    print(f"Overlay: 0x{pe_overlay_offset(data):X}")

    files = extract_files(data)
    print(f"Archive entries extracted: {len(files)}")

    wanted = [
        name
        for name in files
        if ("\\" not in name and "/" not in name)
        and (STREAM_ID.search(name) or name.lower().startswith("update"))
    ]
    for name in sorted(wanted):
        dst = out / name
        dst.write_bytes(files[name])
        print(f"\n[{name}] {len(files[name])} bytes -> {dst}")
        if name.lower().endswith(".hex"):
            bin_path = out / (Path(name).stem + ".bin")
            info = hex_to_bin(dst, bin_path)
            print(f"  HEX records : {info['records']} (all checksums OK)")
            print(f"  Start linear: 0x{info['start_linear']:08X}")
            print(f"  Segments    : " + ", ".join(f"0x{a:08X}-0x{b:08X}" for a, b in info["segments"]))
            print(f"  Raw BIN     : {bin_path}")
            print(f"  Range       : 0x{info['base']:08X}..0x{info['end']:08X} ({info['size']} bytes)")
            print(f"  Gap fill    : 0xFF ({info['filled_gaps']} bytes)")
            print(f"  Vector      : SP=0x{info['sp']:08X} Reset=0x{info['reset']:08X}")
            print(f"  SHA256      : {info['sha256']}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
