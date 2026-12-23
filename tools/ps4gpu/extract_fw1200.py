#!/usr/bin/env python3
"""Extract Aeolia Liverpool firmware from a flat FW 12.00 kernel memory dump.

The table and image layout follow ps4-kexec-1200/firmware.c. The table offset
comes from the return value of gc_get_fw_info at FW 12.00 kernel offset
0x4baef0. Output stays local; do not commit extracted firmware.
"""

import argparse
import hashlib
from pathlib import Path
import struct
import sys
import zlib

from validate_firmware import RAW_SIZES, validate


TABLE_OFFSET = 0x1A81648
ENTRY_OFFSET = 0x6A410
NAMES = ("rlc", "sdma", "sdma1", "ce", "pfp", "me", "mec", "mec2")
HANDLERS = {
    "pfp": (0xDC120000, 0x31144000, 0x95400009, 0xC4200016,
            0xDC030000, 0xCC000049, 0xCC200013, 0xC424007E,
            0x96400000, 0x7C408001, 0x88000000, 0xD440007F,
            0x7C408001, 0x88000000),
    "ce": (0xDC120000, 0x31144000, 0x95400009, 0xC420000C,
           0xDC030000, 0xCC00002F, 0xCC200012, 0xC424007E,
           0x96400000, 0x7C408001, 0x88000000, 0xD440007F,
           0x7C408001, 0x88000000),
    "mec": (0xDC120000, 0x31144000, 0x95400009, 0xC43C000C,
            0xDC030000, 0xCC00002B, 0xCC3C000D, 0xC424007E,
            0x96400000, 0x7C408001, 0x88000000, 0xD440007F,
            0x7C408001, 0x88000000),
}


def read_base(dump: bytes) -> int:
    if dump[:4] != b"\x7fELF" or dump[4:6] != b"\x02\x01":
        raise ValueError("expected a little-endian ELF64 kernel dump")
    phoff = struct.unpack_from("<Q", dump, 32)[0]
    phentsize, phnum = struct.unpack_from("<HH", dump, 54)
    if phentsize < 56 or phoff + phentsize * phnum > len(dump):
        raise ValueError("invalid ELF program headers")
    bases = []
    for index in range(phnum):
        ptype, _, _, vaddr, _, _, _, _ = struct.unpack_from(
            "<IIQQQQQQ", dump, phoff + index * phentsize)
        if ptype == 1:
            bases.append(vaddr)
    if not bases:
        raise ValueError("no loadable kernel segment")
    base = min(bases)
    entry = struct.unpack_from("<Q", dump, 24)[0]
    if entry - base != ENTRY_OFFSET or len(dump) <= TABLE_OFFSET + 64:
        raise ValueError("dump does not match the FW 12.00 flat memory layout")
    return base


def blob_at(dump: bytes, base: int, address: int, length: int) -> bytes:
    offset = address - base
    if offset < 0 or length < 0 or offset + length > len(dump):
        raise ValueError(f"kernel pointer {address:#x} is outside the dump")
    return dump[offset:offset + length]


def extract_raw(dump: bytes, base: int) -> dict[str, bytes]:
    images = {}
    for index, name in enumerate(NAMES):
        header_ptr = struct.unpack_from("<Q", dump, TABLE_OFFSET + index * 8)[0]
        header = blob_at(dump, base, header_ptr, 40)
        words, ident_ptr, _, image_ptr, _ = struct.unpack("<QQQQQ", header)
        if words * 4 != RAW_SIZES[name]:
            raise ValueError(f"{name}: {words * 4} bytes, expected {RAW_SIZES[name]}")
        ident = blob_at(dump, base, ident_ptr, 4)
        if not (ident.startswith(b"#") and ident[1:2].isdigit()):
            raise ValueError(f"{name}: invalid firmware table identity")
        images[name] = blob_at(dump, base, image_ptr, words * 4)
    if images["mec"] != images["mec2"]:
        raise ValueError("FW 12.00 Aeolia MEC entries unexpectedly differ")
    return images


def patch_commands(data: bytearray, name: str) -> None:
    handler = HANDLERS.get("mec" if name == "mec2" else name)
    if handler is None:
        return
    code_words = (len(data) & ~0xFFF) // 4
    nop_start = code_words - 0x10
    if nop_start < 0 or len(handler) > 0x10:
        raise ValueError(f"{name}: no room for NOP handler")
    struct.pack_into(f"<{len(handler)}I", data, nop_start * 4, *handler)
    branches = 0
    for index in range(code_words, len(data) // 4):
        word = struct.unpack_from("<I", data, index * 4)[0]
        if word >> 16 == 0x10:
            struct.pack_into("<I", data, index * 4, 0x100000 | nop_start)
            branches += 1
    if branches != 1:
        raise ValueError(f"{name}: expected one NOP branch, found {branches}")


def wrap(data: bytes, name: str) -> bytes:
    payload = bytearray(data)
    patch_commands(payload, name)
    header = bytearray(256)
    if name in ("rlc",):
        ip_major, ip_minor, header_size = 7, 2, 52
        struct.pack_into("<IIIII", header, 32, 1, 0x90, 0x3D, 0x270, 0)
    elif name in ("sdma", "sdma1"):
        ip_major, ip_minor, header_size = 2, 1, 48
        struct.pack_into("<IIII", header, 32, 9 if name == "sdma" else 0,
                         0, (len(data) & ~0xFFF) >> 2, (len(data) & 0xFFF) >> 2)
    else:
        ip_major, ip_minor, header_size = 7, 2, 44
        struct.pack_into("<III", header, 32, 21,
                         (len(data) & ~0xFFF) >> 2, (len(data) & 0xFFF) >> 2)
    crc = zlib.crc32(header[32:] + payload)
    struct.pack_into("<IIHHHHIIII", header, 0, 256 + len(data), header_size,
                     1, 0, ip_major, ip_minor, 0x10, len(data), 256, crc)
    wrapped = bytes(header + payload)
    validate(wrapped, name)
    return wrapped


def write_checked(path: Path, data: bytes) -> None:
    if path.exists():
        if path.read_bytes() != data:
            raise ValueError(f"refusing to overwrite differing file {path}")
    else:
        path.write_bytes(data)
    print(f"{path}: {len(data)} bytes sha256 {hashlib.sha256(data).hexdigest()}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dump", type=Path, help="64 MiB flat FW 12.00 kernel dump")
    parser.add_argument("output", type=Path, help="local output directory")
    args = parser.parse_args()
    dump = args.dump.read_bytes()
    base = read_base(dump)
    images = extract_raw(dump, base)
    args.output.mkdir(parents=True, exist_ok=True)
    raw_dir = args.output / "raw"
    raw_dir.mkdir(exist_ok=True)
    for name, data in images.items():
        write_checked(raw_dir / f"LIVERPOOL_{name}.bin", data)
        write_checked(args.output / f"liverpool_{name}.bin", wrap(data, name))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError, struct.error) as exc:
        print(f"extraction failed: {exc}", file=sys.stderr)
        sys.exit(1)
