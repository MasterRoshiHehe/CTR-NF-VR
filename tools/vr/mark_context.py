"""Cuts the player's marks out of the VR log, with the seconds around each one.

Usage: python tools/vr/mark_context.py [vr.log] [-o mark_log_context.txt] [--before 7] [--after 3]
Default input: vr/logs/vr.log beside the port. For each "Mark N:" line the output has a header with
the mark line, then every log line from BEFORE seconds before it to AFTER seconds after it
(windows may overlap). Read this first, then open the full log only to follow a lead.
SPDX-License-Identifier: GPL-2.0-or-later
"""
import argparse
import re
import sys
from pathlib import Path

LINE = re.compile(r'^\[(\d\d):(\d\d):(\d\d)\.(\d{3})\] \[([^\]]*)\] (.*)$')


def parse(path):
    """(seconds since the first line's midnight, raw line, tag, text); midnight wraps add a day."""
    rows, day, last = [], 0.0, None
    for raw in Path(path).read_text(encoding='utf-8', errors='replace').splitlines():
        m = LINE.match(raw)
        if not m:
            if rows:   # a continuation line belongs to the line before it
                rows.append((rows[-1][0], raw, rows[-1][2], raw))
            continue
        h, mi, s, ms = (int(x) for x in m.groups()[:4])
        t = h * 3600 + mi * 60 + s + ms / 1000 + day
        if last is not None and t < last - 3600:
            day += 86400
            t += 86400
        last = t
        rows.append((t, raw, m.group(5), m.group(6)))
    return rows


def main():
    here = Path(__file__).resolve().parents[2]
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument('log', nargs='?', default=str(here / 'vr' / 'logs' / 'vr.log'))
    p.add_argument('-o', '--out', default=None)
    p.add_argument('--before', type=float, default=7.0)
    p.add_argument('--after', type=float, default=3.0)
    a = p.parse_args()
    rows = parse(a.log)
    marks = [r for r in rows if r[2] == 'mark' and r[3].startswith('Mark ')]
    out = Path(a.out) if a.out else Path(a.log).with_name('mark_log_context.txt')
    parts = [f'{len(marks)} mark(s) in {a.log}\n']
    for t, raw, _, _ in marks:
        parts.append('=' * 100)
        parts.append(raw)
        parts.append('-' * 100)
        parts.extend(r[1] for r in rows if t - a.before <= r[0] <= t + a.after)
        parts.append('')
    out.write_text('\n'.join(parts) + '\n', encoding='utf-8')
    print(f'{out}: {len(marks)} mark(s)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
