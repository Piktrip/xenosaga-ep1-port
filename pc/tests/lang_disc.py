#!/usr/bin/env python3
"""Read back an applied pack through pc_cdvd.c, using the original ISO as oracle.

Pass the directory containing scene/, umn/, font0.tex, etc. With a2t's
pack-apply --out layout this is the data/ subdirectory of the output.
"""
import argparse
from collections import Counter
import ctypes
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile

SECTOR = 2048
PC = Path(__file__).resolve().parents[1]
STUBS = r"""
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
int pc_trace;
void pc_stub_hit(const char *s, const char *f, int *once) {}
void pc_dma_quiesce(void) {}
const char *pc_iso_path(void) { return getenv("XENO_ISO"); }
void pc_log(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}
"""


def u32(data, offset):
    return struct.unpack_from('<I', data, offset)[0]


def sectors(size):
    return (size + SECTOR - 1) // SECTOR


def archives(raw):
    layer1_pvd = u32(raw(16, 1), 80)
    for layer, pvd_lba in enumerate((16, layer1_pvd)):
        pvd = raw(pvd_lba, 1)
        if pvd[1:6] != b'CD001':
            continue
        base = pvd_lba - 16
        root = raw(base + u32(pvd, 158), sectors(u32(pvd, 166)))
        i = 0
        while i < len(root):
            size = root[i]
            if not size:
                i = (i // SECTOR + 1) * SECTOR
                continue
            rec = root[i:i + size]
            name = rec[33:33 + rec[32]].split(b';')[0].decode('ascii').upper()
            if not rec[25] & 2 and name.startswith('XENOSAGA.') and name.endswith('0'):
                yield layer, name, base + u32(rec, 2), u32(rec, 10)
            i += size


def table_records(data):
    dirs = []
    pos = 1
    while data[pos]:
        flag = data[pos]
        end = pos + (flag & 63)
        if flag & 128:
            up = data[pos + 1]
            if up:
                del dirs[max(len(dirs) - up, 0):]
            dirs.append(data[pos + 2:end].decode('latin1'))
            pos = end
        else:
            name = data[pos + 1:end].decode('latin1')
            packed = bool(flag & 64)
            yield '/'.join(dirs + [name]), packed, end
            pos = end + (10 if packed else 7)


def pointer(table, record):
    return int.from_bytes(table[record:record + 3], 'little'), u32(table, record + 3)


def check(lib, iso, pack):
    counts = Counter()
    seen = set()
    added = []
    mix = None
    streams = {}
    raw_checks = set()
    tables = list(archives(lambda lba, n: os.pread(iso, n * SECTOR, lba * SECTOR)))

    def raw(lba, n):
        return os.pread(iso, n * SECTOR, lba * SECTOR)

    def read(lba, n, stream=False):
        if not n:
            return b''
        out = ctypes.create_string_buffer(n * SECTOR)
        if stream:
            assert lib.sceCdStStart(lba, None) == 1
            result = ctypes.c_int(-1)
            assert lib.sceCdStRead(n, out, 0, ctypes.byref(result)) == n
            assert result.value == 0
            lib.sceCdStStop()
        else:
            assert lib.sceCdRead(lba, n, out, None) == 1
        return out.raw

    for layer, name, lba, size in tables:
        file = ctypes.create_string_buffer(32)
        assert lib.sceCdLayerSearchFile(file, name.encode(), layer) == 1
        assert struct.unpack_from('<II', file) == (lba, size)
        old_table = raw(lba, sectors(size))
        table = read(lba, sectors(size))
        expected_table = bytearray(old_table)
        for path, packed, rec in table_records(old_table):
            old_rel, old_size = pointer(old_table, rec)
            rel, new_size = pointer(table, rec)
            loose = pack / path
            if not packed and loose.is_file():
                want = loose.read_bytes()
                seen.add(loose)
                assert new_size == len(want), (path, new_size, len(want))
                where = 'in place' if sectors(new_size) <= sectors(old_size) else 'appended'
                if where == 'in place':
                    assert rel == old_rel, path
                else:
                    assert lba + rel >= sectors(os.fstat(iso).st_size), path
                    added.append((lba + rel, sectors(new_size)))
                got = read(lba + rel, sectors(new_size))
                assert got == want.ljust(len(got), b'\0'), path
                # Exercise a read that begins inside a replacement extent.
                if sectors(new_size) > 1:
                    assert read(lba + rel + 1, 1) == got[SECTOR:2 * SECTOR], path
                if where == 'in place' and sectors(new_size) and mix is None:
                    mix = lba + rel
                expected_table[rec:rec + 7] = rel.to_bytes(3, 'little') + struct.pack('<I', new_size)
                counts[layer, where] += 1
            else:
                assert (rel, new_size) == (old_rel, old_size), path
                if not packed and new_size and layer not in raw_checks:
                    assert read(lba + rel, sectors(new_size)) == raw(lba + rel, sectors(new_size)), path
                    raw_checks.add(layer)
                if path.lower().endswith(('.vag', '.ads', '.pss')) and new_size and layer not in streams:
                    streams[layer] = lba + rel
        assert table == expected_table, name

    assert seen and mix is not None
    off = sectors(os.fstat(iso).st_size)
    for lba, n in sorted(added):
        assert lba == off
        off += n
    assert read(mix - 1, 3) == b''.join(read(lba, 1) for lba in range(mix - 1, mix + 2))
    assert read(mix - 1, 3, stream=True) == read(mix - 1, 3)
    for lba in streams.values():
        assert read(lba, 3, stream=True) == raw(lba, 3)
    print(f'{len(tables)} archive directories, {sum(counts.values())} replacement records, '
          f'{len(seen)} loose files, {len(raw_checks)} unreplaced files, '
          f'{len(streams)} raw streams, mixed and streaming reads passed')
    for (layer, where), n in sorted(counts.items()):
        print(f'layer {layer}: {n} {where}')
    missing = {p for p in pack.rglob('*') if p.is_file()} - seen
    if missing:
        print(f'{len(missing)} loose paths not present as unpacked archive records')


def check_original(lib, iso):
    for _, _, lba, size in archives(lambda start, n: os.pread(iso, n * SECTOR, start * SECTOR)):
        n = sectors(size)
        out = ctypes.create_string_buffer(n * SECTOR)
        assert lib.sceCdRead(lba, n, out, None) == 1
        assert out.raw == os.pread(iso, n * SECTOR, lba * SECTOR)
    print('Original disc directories unchanged with the language folder unset')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('iso', type=Path)
    parser.add_argument('loose_dir', type=Path)
    args = parser.parse_args()
    iso_path = str(args.iso.resolve())
    os.environ['XENO_ISO'] = iso_path
    os.environ['XENO_PC_LANG_DIR'] = str(args.loose_dir.resolve())
    with tempfile.TemporaryDirectory(prefix='pc-test-disc-') as tmp:
        tmp = Path(tmp)
        stub = tmp / 'test.c'
        shared = tmp / 'test.so'
        stub.write_text(STUBS)
        subprocess.run(['gcc', '-shared', '-fPIC', '-O2', '-D_GNU_SOURCE',
                        '-D_FILE_OFFSET_BITS=64', '-pthread', '-I', str(PC / 'include'),
                        str(stub), str(PC / 'src/pc_cdvd.c'), '-o', str(shared)], check=True)
        fd = os.open(iso_path, os.O_RDONLY)
        try:
            unpatched = tmp / 'unpatched.so'
            shutil.copyfile(shared, unpatched)  # Separate pthread_once state.
            del os.environ['XENO_PC_LANG_DIR']
            check_original(ctypes.CDLL(str(unpatched)), fd)
            os.environ['XENO_PC_LANG_DIR'] = str(args.loose_dir.resolve())
            check(ctypes.CDLL(str(shared)), fd, args.loose_dir)
        finally:
            os.close(fd)


if __name__ == '__main__':
    main()
