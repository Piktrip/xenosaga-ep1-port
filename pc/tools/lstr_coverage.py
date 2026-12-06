#!/usr/bin/env python3
"""Compare a pack's strings.json keys with pcfix's per-TU registry reports."""
import argparse
from collections import defaultdict
import json
from pathlib import Path


def key(row):
    return row['file'], row.get('symbol'), None if row.get('symbol') else row.get('function')


def fingerprint(row):
    return key(row), (row['seg_offset'], row['source_crc32'].lower())


def list_missing(missing, reasons):
    groups = defaultdict(list)
    for row in missing:
        groups[reasons(row)].append(row)
    for reason, rows in sorted(groups.items()):
        print(f'  {reason} ({len(rows)})')
        for row in sorted(rows, key=lambda x: (x['file'], x.get('symbol') or '',
                                                x.get('function') or '', x['seg_offset'])):
            location = row.get('symbol') or row.get('function') or '<file scope>'
            print(f'    {row["file"]} {location}+{row["seg_offset"]} [{row["source_crc32"]}]')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('strings', type=Path)
    parser.add_argument('reports', type=Path, nargs='*', default=[Path('build-pc/obj')],
                        help='pcfix reports or directories to search (default: build-pc/obj)')
    parser.add_argument('--fingerprints', action='store_true',
                        help='also report the decoded source CRC estimate (not a runtime check)')
    args = parser.parse_args()
    reports = set()
    for path in args.reports:
        if path.is_dir():
            reports.update(path.rglob('*.pc.i.json'))
        else:
            reports.add(path)
    if not reports:
        parser.error('no pcfix reports found; build game-objs first')
    registry = defaultdict(set)
    skips = defaultdict(set)
    count = 0
    for path in sorted(reports):
        report = json.loads(path.read_text())
        if 'lstr_registry' not in report:
            parser.error(f'{path} predates the language-string rewriter')
        for row in report['lstr_registry']:
            registry[key(row)].update(map(tuple, row['segments']))
            count += 1
        for row in report['lstr_skipped']:
            for segment in row['segments']:
                skips[key(row), tuple(segment)].add(row['reason'])
    entries = json.loads(args.strings.read_text())['strings']

    def reason(row):
        hints = skips.get(fingerprint(row))
        if hints:
            return ' / '.join(sorted(hints))
        return ('key present, decoded byte/CRC mismatch' if key(row) in registry
                else 'no matching source candidate in the reports')

    missing = [row for row in entries if key(row) not in registry]
    print(f'{len(reports)} TUs, {count} registry records, {len(registry)} distinct keys')
    print(f'{len(entries) - len(missing)} of {len(entries)} pack entries have a registry key')
    list_missing(missing, reason)
    if args.fingerprints:
        missing = [row for row in entries if fingerprint(row)[1] not in registry.get(key(row), ())]
        print(f'{len(entries) - len(missing)} of {len(entries)} also match decoded source CRCs')
        list_missing(missing, reason)


if __name__ == '__main__':
    main()
