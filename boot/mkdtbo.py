#!/usr/bin/env python3
"""Wrap a compiled .dtbo FDT binary in a standard Android DTBO table header."""

import struct
import sys


def main():
    if len(sys.argv) != 3:
        print(f"Usage: {sys.argv[0]} <input.dtbo> <output.img>", file=sys.stderr)
        sys.exit(1)

    in_path, out_path = sys.argv[1], sys.argv[2]
    with open(in_path, "rb") as f:
        fdt = f.read()

    if len(fdt) < 4 or struct.unpack_from(">I", fdt, 0)[0] != 0xD00DFEED:
        raise ValueError(f"{in_path} does not start with valid FDT magic 0xd00dfeed")

    magic = 0xD7B7AB1E
    hdr_size = 32
    entry_size = 32
    entry_cnt = 1
    entries_off = 32
    page_size = 4096
    version = 0
    total_size = hdr_size + entry_size + len(fdt)

    header = struct.pack(
        ">8I",
        magic,
        total_size,
        hdr_size,
        entry_size,
        entry_cnt,
        entries_off,
        page_size,
        version,
    )
    entry = struct.pack(
        ">8I",
        len(fdt),
        hdr_size + entry_size,
        0,
        0,
        0,
        0,
        0,
        0,
    )

    with open(out_path, "wb") as f:
        f.write(header)
        f.write(entry)
        f.write(fdt)

    print(f"Wrote {out_path} ({total_size} bytes, fdt={len(fdt)} bytes)")


if __name__ == "__main__":
    main()
