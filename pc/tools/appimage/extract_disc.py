#!/usr/bin/env python3
"""Copies the few loose files the PC port opens through sceOpen("cdrom0:...")
(SYSTEM.CNF, SLUS_204.69, the OV*.OVL overlays and IOP/*) out of the user's
own disc image. Standard library only: a plain ISO 9660 reader.

    extract_disc.py <disc.iso> <out_dir>
"""
import os
import struct
import sys

SECTOR = 2048
WANTED_ROOT = ("SYSTEM.CNF", "SLUS_204.69")
WANTED_DIRS = ("IOP",)


def records(f, lba, size):
    """Yields (name, lba, size, is_dir) for one directory extent."""
    f.seek(lba * SECTOR)
    data = f.read(size)
    pos = 0
    while pos < len(data):
        length = data[pos]
        if length == 0:                      # rest of this sector is padding
            pos = (pos // SECTOR + 1) * SECTOR
            continue
        rec = data[pos:pos + length]
        ext_lba = struct.unpack_from("<I", rec, 2)[0]
        ext_size = struct.unpack_from("<I", rec, 10)[0]
        flags = rec[25]
        name_len = rec[32]
        name = rec[33:33 + name_len]
        pos += length
        if name in (b"\x00", b"\x01"):
            continue
        name = name.decode("ascii", "replace").split(";")[0]
        yield name, ext_lba, ext_size, bool(flags & 2)


def copy(f, lba, size, dest):
    f.seek(lba * SECTOR)
    with open(dest, "wb") as o:
        left = size
        while left:
            chunk = f.read(min(left, 1 << 20))
            if not chunk:
                raise IOError("disc image ends early")
            o.write(chunk)
            left -= len(chunk)


def main():
    iso, out = sys.argv[1], sys.argv[2]
    with open(iso, "rb") as f:
        f.seek(16 * SECTOR)
        pvd = f.read(SECTOR)
        if pvd[1:6] != b"CD001":
            sys.exit("not an ISO 9660 disc image: " + iso)
        root = pvd[156:156 + 34]
        root_lba = struct.unpack_from("<I", root, 2)[0]
        root_size = struct.unpack_from("<I", root, 10)[0]
        os.makedirs(out, exist_ok=True)
        found = 0
        for name, lba, size, is_dir in records(f, root_lba, root_size):
            up = name.upper()
            if is_dir and up in WANTED_DIRS:
                os.makedirs(os.path.join(out, up), exist_ok=True)
                for sub, slba, ssize, sdir in records(f, lba, size):
                    if not sdir:
                        copy(f, slba, ssize, os.path.join(out, up, sub.upper()))
                        found += 1
            elif not is_dir and (up in WANTED_ROOT or (up.startswith("OV") and up.endswith(".OVL"))):
                copy(f, lba, size, os.path.join(out, up))
                found += 1
        if found < 8:
            sys.exit("this does not look like Xenosaga Episode I (only %d game files found)" % found)
        print("extracted %d files" % found)


if __name__ == "__main__":
    main()
