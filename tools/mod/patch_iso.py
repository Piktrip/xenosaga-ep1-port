#!/usr/bin/env python3
"""Make a patched copy of the game disc image with modded files.

    python3 -B tools/mod/patch_iso.py <original.iso> <output.iso> <file> [<file> ...]

Each <file> replaces the root-directory file of the same name (e.g.
build/xmod/SLUS_204.69). A file that still fits in its original sectors is
written in place; a larger one is appended at the end of the image and its
ISO 9660 directory record (extent and size, both byte orders) is updated.
The PS2 BIOS and the game find files through the ISO 9660 tree, so the UDF
bridge of the disc is left as it is. The volume size in the primary volume descriptor is never changed (see
the note in main). The copy is made with a reflink when the
filesystem supports it (btrfs, XFS), so it costs almost no disk space.
"""
import shutil, struct, subprocess, sys
from pathlib import Path

SECTOR = 2048


def die(msg):
    sys.exit(f'patch_iso: {msg}')


def both32(v):
    return struct.pack('<I', v) + struct.pack('>I', v)


def root_records(f):
    f.seek(16 * SECTOR)
    pvd = f.read(SECTOR)
    if pvd[0:6] != b'\x01CD001':
        die('no ISO 9660 primary volume descriptor')
    root = pvd[156:156 + 34]
    lba, size = struct.unpack_from('<I', root, 2)[0], struct.unpack_from('<I', root, 10)[0]
    records = {}
    pos = 0
    f.seek(lba * SECTOR)
    data = f.read(size)
    while pos < len(data):
        n = data[pos]
        if n == 0:  # records never cross a sector boundary
            pos = (pos // SECTOR + 1) * SECTOR
            continue
        name_len = data[pos + 32]
        name = data[pos + 33:pos + 33 + name_len].decode('ascii', 'replace').split(';')[0]
        records[name.upper()] = (lba * SECTOR + pos, struct.unpack_from('<I', data, pos + 2)[0],
                                 struct.unpack_from('<I', data, pos + 10)[0])
        pos += n
    return records


def main():
    if len(sys.argv) < 4:
        die(__doc__)
    src, dst, files = Path(sys.argv[1]), Path(sys.argv[2]), [Path(p) for p in sys.argv[3:]]
    if dst.resolve() == src.resolve():
        die('refusing to write over the original image')
    subprocess.run(['cp', '--reflink=auto', str(src), str(dst)], check=True)
    with open(dst, 'r+b') as f:
        records = root_records(f)
        for path in files:
            name = path.name.upper()
            if name not in records:
                die(f'{path.name} is not in the root directory of the image')
            rec_off, lba, old_size = records[name]
            data = path.read_bytes()
            capacity = -(-old_size // SECTOR) * SECTOR
            if len(data) <= capacity:
                new_lba, where = lba, 'in place'
            else:
                f.seek(0, 2)
                end = f.tell()
                new_lba = -(-end // SECTOR)
                where = f'moved to sector {new_lba}'
            f.seek(new_lba * SECTOR)
            f.write(data + b'\0' * ((-len(data)) % SECTOR))
            f.seek(rec_off + 2)
            f.write(both32(new_lba) + both32(len(data)))
            print(f'{path.name}: {old_size} -> {len(data)} bytes, {where}')
        # The PVD's volume size is left alone. On a dual-layer disc (Xenosaga
        # Episode I is one) it is the size of layer 0, and PCSX2 finds the
        # layer-1 descriptor at exactly that sector; changing it hides
        # layer 1 and the files on it fail to load. Sectors appended past the
        # end are still read by their address.
    print(f'wrote {dst}')


if __name__ == '__main__':
    main()
