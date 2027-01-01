#!/usr/bin/env python3
"""Pack a raw EasyCon firmware .bin into an ECFW v1 encrypted container.

ECFW v1 layout (little-endian):
  0x00  4    magic "ECFW"
  0x04  u32  version = 1
  0x08  u32  base address = 0x08000000
  0x0c  u32  plaintext payload length (1..65536)
  0x10  u32  reserved = 0
  0x14  12   AES-GCM nonce
  0x20  32   SHA-256 of plaintext payload
  0x40  N    AES-256-GCM ciphertext
  0x40+N 16  AES-GCM tag (appended to ciphertext)
AAD = header bytes [0x00:0x14].
"""

from __future__ import annotations

import argparse
import hashlib
import os
import struct
import sys
from pathlib import Path

MAGIC = b"ECFW"
VERSION = 1
BASE_ADDRESS = 0x08000000
MAX_PAYLOAD = 0x10000
HEADER_SIZE = 0x40
TAG_SIZE = 0x10
KEY = bytes.fromhex(
    "8c77be4ddb3e112589dbd7d2c4553d585f93aae1ff8d48ab2f52e11ce968a935"
)


def aes_gcm_encrypt(key: bytes, nonce: bytes, aad: bytes, plaintext: bytes) -> bytes:
    """Return ciphertext || 16-byte tag."""
    try:
        from cryptography.hazmat.primitives.ciphers.aead import AESGCM
    except ImportError:
        try:
            from Crypto.Cipher import AES
        except ImportError as exc:
            raise RuntimeError(
                "Need either 'cryptography' or 'pycryptodome' installed"
            ) from exc
        cipher = AES.new(key, AES.MODE_GCM, nonce=nonce)
        cipher.update(aad)
        ciphertext, tag = cipher.encrypt_and_digest(plaintext)
        return ciphertext + tag

    return AESGCM(key).encrypt(nonce, plaintext, aad)


def aes_gcm_decrypt(key: bytes, nonce: bytes, aad: bytes, blob: bytes) -> bytes:
    """blob is ciphertext || 16-byte tag."""
    if len(blob) < TAG_SIZE:
        raise ValueError("ciphertext too short")
    ciphertext, tag = blob[:-TAG_SIZE], blob[-TAG_SIZE:]
    try:
        from cryptography.hazmat.primitives.ciphers.aead import AESGCM
    except ImportError:
        try:
            from Crypto.Cipher import AES
        except ImportError as exc:
            raise RuntimeError(
                "Need either 'cryptography' or 'pycryptodome' installed"
            ) from exc
        cipher = AES.new(key, AES.MODE_GCM, nonce=nonce)
        cipher.update(aad)
        return cipher.decrypt_and_verify(ciphertext, tag)

    return AESGCM(key).decrypt(nonce, ciphertext + tag, aad)


def pack_ecfw(payload: bytes) -> bytes:
    if not (1 <= len(payload) <= MAX_PAYLOAD):
        raise ValueError(
            f"payload size {len(payload)} is outside 1..{MAX_PAYLOAD} bytes"
        )

    nonce = os.urandom(12)
    header = bytearray(HEADER_SIZE)
    header[0:4] = MAGIC
    struct.pack_into(
        "<IIII", header, 4, VERSION, BASE_ADDRESS, len(payload), 0
    )
    header[0x14:0x20] = nonce
    header[0x20:0x40] = hashlib.sha256(payload).digest()

    aad = bytes(header[:0x14])
    blob = aes_gcm_encrypt(KEY, nonce, aad, payload)
    if len(blob) != len(payload) + TAG_SIZE:
        raise RuntimeError("unexpected AES-GCM output size")
    return bytes(header) + blob


def verify_ecfw(package: bytes, expected_payload: bytes | None = None) -> bytes:
    if len(package) < HEADER_SIZE + TAG_SIZE:
        raise ValueError("package too short")
    if package[:4] != MAGIC:
        raise ValueError("bad magic (expected ECFW)")
    version, base, length, reserved = struct.unpack_from("<IIII", package, 4)
    if version != VERSION:
        raise ValueError(f"unsupported version {version}")
    if base != BASE_ADDRESS:
        raise ValueError(f"unexpected base address 0x{base:08X}")
    if reserved != 0:
        raise ValueError(f"reserved field is not zero: 0x{reserved:08X}")
    if not (1 <= length <= MAX_PAYLOAD):
        raise ValueError(f"bad payload length {length}")
    if len(package) != HEADER_SIZE + length + TAG_SIZE:
        raise ValueError(
            f"bad total size {len(package)}, expected {HEADER_SIZE + length + TAG_SIZE}"
        )

    plaintext = aes_gcm_decrypt(
        KEY, package[0x14:0x20], package[:0x14], package[HEADER_SIZE:]
    )
    if len(plaintext) != length:
        raise ValueError("decrypted length mismatch")
    if hashlib.sha256(plaintext).digest() != package[0x20:0x40]:
        raise ValueError("header SHA-256 mismatch")
    if expected_payload is not None and plaintext != expected_payload:
        raise ValueError("decrypted payload differs from input")
    return plaintext


def default_output_for(input_path: Path) -> Path:
    if input_path.name.lower() == "firmware.bin":
        return input_path.with_name("firmware_packed.ecfw")
    return input_path.with_name(input_path.stem + "_packed.ecfw")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Pack a raw firmware .bin into an EasyCon ECFW v1 package."
    )
    parser.add_argument(
        "input",
        nargs="?",
        default="firmware.bin",
        help="raw firmware .bin (default: firmware.bin)",
    )
    parser.add_argument(
        "output",
        nargs="?",
        help="output .ecfw (default: firmware_packed.ecfw for firmware.bin, "
        "otherwise <input>_packed.ecfw)",
    )
    args = parser.parse_args(argv)

    input_path = Path(args.input).expanduser().resolve()
    output_path = (
        Path(args.output).expanduser().resolve()
        if args.output
        else default_output_for(input_path)
    )

    if not input_path.is_file():
        print(f"error: input not found: {input_path}", file=sys.stderr)
        return 1

    payload = input_path.read_bytes()
    try:
        package = pack_ecfw(payload)
        # Self-check exactly the way the EasyCon tool validates a package.
        check = verify_ecfw(package, payload)
        if check != payload:
            raise RuntimeError("internal self-check failed")
    except Exception as exc:  # noqa: BLE001 - command line boundary
        print(f"error: {exc}", file=sys.stderr)
        return 1

    tmp_path = output_path.with_name(output_path.name + ".tmp")
    try:
        tmp_path.write_bytes(package)
        os.replace(tmp_path, output_path)
    except Exception as exc:
        try:
            tmp_path.unlink(missing_ok=True)
        except OSError:
            pass
        print(f"error: cannot write output: {exc}", file=sys.stderr)
        return 1

    print(f"Input  : {input_path}")
    print(f"Size   : {len(payload)} bytes")
    print(f"SHA256 : {hashlib.sha256(payload).hexdigest()}")
    if len(payload) >= 8:
        sp, reset = struct.unpack_from("<II", payload, 0)
        print(f"Vector : SP=0x{sp:08X} Reset=0x{reset:08X}")
    print(f"Output : {output_path}")
    print(f"ECFW   : {len(package)} bytes")
    print(f"SHA256 : {hashlib.sha256(package).hexdigest()}")
    print("Verified: ECFW header, AES-256-GCM tag, payload SHA-256 all OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
