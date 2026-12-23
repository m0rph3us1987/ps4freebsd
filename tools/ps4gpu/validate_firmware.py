#!/usr/bin/env python3
"""Check Liverpool microcode before using it with a PS4 Radeon driver.

The legacy raw sizes come from ps4-linux/drivers/gpu/drm/radeon/cik.c and
radeon_ucode.h.  Modern Radeon firmware has a 32-byte common header instead.
This program reads firmware only; it never extracts or installs it.
"""

import argparse
import hashlib
from pathlib import Path
import struct
import sys
import zlib


RAW_SIZES = {
    "pfp": 4192 * 4,
    "me": 4192 * 4,
    "ce": 2144 * 4,
    "mec": 4192 * 4,
    "rlc": 1536 * 4,
    "sdma": 1050 * 4,
    "mec2": 4192 * 4,
    "sdma1": 1050 * 4,
}
HEADER = struct.Struct("<IIHHHHIIII")


def validate(data: bytes, kind: str) -> str:
    if len(data) == RAW_SIZES[kind]:
        return "legacy raw"
    if len(data) < HEADER.size:
        raise ValueError(f"short image ({len(data)} bytes)")
    (total, header_size, major, minor, _ip_major, _ip_minor,
     version, payload_size, payload_offset, crc) = HEADER.unpack_from(data)
    if total != len(data):
        raise ValueError(f"header size {total} != file size {len(data)}")
    if header_size < HEADER.size or header_size > len(data):
        raise ValueError(f"invalid header size {header_size}")
    if payload_offset < header_size or payload_size == 0:
        raise ValueError("invalid payload location or size")
    if payload_size != RAW_SIZES[kind]:
        raise ValueError(f"payload size {payload_size} != expected {RAW_SIZES[kind]}")
    if payload_offset + payload_size > len(data):
        raise ValueError("payload extends beyond file")
    # The PS4 Linux loader computes CRC over the 224-byte subtype header and
    # payload together.  Other AMD headers may cover only the payload.
    loader_crc = zlib.crc32(data[HEADER.size:])
    payload_crc = zlib.crc32(data[payload_offset:payload_offset + payload_size])
    if crc not in (loader_crc, payload_crc):
        raise ValueError(f"CRC32 {crc:08x} matches neither header+payload "
                         f"{loader_crc:08x} nor payload {payload_crc:08x}")
    return f"header v{major}.{minor}, ucode {version}, payload {payload_size} bytes"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path, help="directory containing Radeon firmware")
    args = parser.parse_args()
    errors = 0
    for kind in ("pfp", "me", "ce", "mec", "rlc", "sdma", "mec2", "sdma1"):
        candidates = [args.directory / f"liverpool_{kind}.bin",
                      args.directory / f"LIVERPOOL_{kind}.bin"]
        existing = [path for path in candidates if path.is_file()]
        if len(existing) == 0 and kind in ("mec2", "sdma1"):
            continue
        if len(existing) != 1:
            print(f"{kind}: expected exactly one of {candidates[0].name} or "
                  f"{candidates[1].name}; found {len(existing)}")
            errors += 1
            continue
        path = existing[0]
        data = path.read_bytes()
        try:
            form = validate(data, kind)
        except ValueError as exc:
            print(f"{path.name}: INVALID: {exc}")
            errors += 1
            continue
        print(f"{path.name}: {form}; sha256 {hashlib.sha256(data).hexdigest()}")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
