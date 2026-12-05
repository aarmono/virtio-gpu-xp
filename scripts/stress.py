#!/usr/bin/env python3
"""Stress the shared flush slots and check that nothing is stranded in them.

The Linux counterpart of scripts/stress.ps1. Boots the guest headless,
runs "ddtest stress", and for each round takes QEMU's screenshot of the
virtio-gpu scanout while the guest holds still, then checks every cell of
the round's grid against the colour the guest drew. A wrong cell is a
rectangle the driver never sent to the host.

The rounds mix random drawing with random pauses, the slots turned off and
on, mode sets between 1024x768 and 800x600 straight after drawing, and the
guest clock at its default tick and at 1 ms (see ddtest.c).

    python3 scripts/stress.py                       # bench disk, its installed driver
    python3 scripts/stress.py --config chk --install  # install the checked build first

--install reinstalls the driver from the build output (about four minutes)
on a throwaway boot; without it the disk's installed driver is tested, with
ddtest.exe from --bin or the build output of --config.
"""

from __future__ import annotations

import argparse
import re
import sys
import time
from datetime import datetime
from pathlib import Path

import testlib
from testlib import ROOT, TestError, log


def cell_color(round_: int, column: int, row: int) -> tuple[int, int, int]:
    """As StressCellColor in ddtest.c; returns (red, green, blue)."""
    mask = 0xFFFFFFFF
    h = (((round_ + 1) * 0x9E3779B1) & mask) ^ ((column * 0x85EBCA77) & mask) ^ ((row * 0xC2B2AE3D) & mask)
    h ^= h >> 15
    h = (h * 0x2C1B3C6D) & mask
    h ^= h >> 12
    c = h & 0xFFFFFF                                   # a COLORREF, 0x00BBGGRR
    return c & 0xFF, (c >> 8) & 0xFF, (c >> 16) & 0xFF


def read_ppm(path: Path):
    """(width, height, RGB bytes) of a binary PPM, as QEMU's screendump writes it."""
    data = path.read_bytes()
    fields, offset = [], 0
    while len(fields) < 4:
        while data[offset:offset + 1].isspace():
            offset += 1
        if data[offset:offset + 1] == b'#':
            offset = data.index(b'\n', offset) + 1
            continue
        end = offset
        while not data[end:end + 1].isspace():
            end += 1
        fields.append(data[offset:end])
        offset = end
    if fields[0] != b'P6' or fields[3] != b'255':
        raise ValueError(f'{path} is not an 8-bit binary PPM')
    width, height = int(fields[1]), int(fields[2])
    return width, height, data[offset + 1:offset + 1 + width * height * 3]


def check(path: Path, round_: int, width: int, height: int, cell: int, step: int) -> str:
    """Check the grid of one round; returns "ok ..." or a description of what is wrong."""
    shot_width, shot_height, pixels = read_ppm(path)
    if (shot_width, shot_height) != (width, height):
        return f'screen is {shot_width}x{shot_height}, expected {width}x{height}'
    stride = width * 3
    columns, rows = width // cell, height // cell
    count = columns * rows
    order = [0] * count
    for i in range(count):
        order[i * step % count] = i

    bad, first_order, last_order = 0, None, -1
    left = top = right = bottom = None
    example = ''
    for row in range(rows):
        for column in range(columns):
            red, green, blue = cell_color(round_, column, row)
            expected = bytes((red, green, blue)) * cell
            wrong_rows = []
            for dy in range(cell):
                start = (row * cell + dy) * stride + column * cell * 3
                if pixels[start:start + cell * 3] != expected:
                    wrong_rows.append(dy)
            if not wrong_rows:
                continue
            bad += 1
            o = order[row * columns + column]
            first_order = o if first_order is None else min(first_order, o)
            last_order = max(last_order, o)
            left = column * cell if left is None else min(left, column * cell)
            top = row * cell if top is None else min(top, row * cell)
            right = column * cell + cell if right is None else max(right, column * cell + cell)
            bottom = row * cell + cell if bottom is None else max(bottom, row * cell + cell)
            if not example:
                # The last wrong pixel of the cell in reading order, as stress.ps1 reports it.
                seen = 0
                for dy in wrong_rows:
                    for dx in range(cell):
                        p = (row * cell + dy) * stride + (column * cell + dx) * 3
                        if pixels[p:p + 3] != expected[:3]:
                            seen = (pixels[p] << 16) | (pixels[p + 1] << 8) | pixels[p + 2]
                example = (f'cell ({column},{row}) is {seen:06X}, '
                           f'expected {(red << 16) | (green << 8) | blue:06X}')
    if bad == 0:
        return f'ok, {count} cells'
    return (f'{bad} of {count} cells wrong, drawn {first_order + 1}th to {last_order + 1}th of {count}, '
            f'in ({left},{top})-({right},{bottom}); {example}')


def run(args) -> int:
    out_dir = Path(args.out_dir) if args.out_dir else ROOT / 'vm' / 'test' / f'stress-{datetime.now():%Y%m%d-%H%M}'
    out_dir.mkdir(parents=True, exist_ok=True)
    disk = Path(args.disk) if args.disk else ROOT / 'vm' / 'xp-bench.qcow2'
    serial = out_dir / 'serial.txt'
    serial.unlink(missing_ok=True)
    require = ('ddtest.exe',) + (testlib.DRIVER_FILES if args.install else ())
    testlib.start_vm(disk=disk, config=args.config, serial_file=serial, accel=args.accel,
                     bin_dir=args.bin_dir, require=require)
    try:
        time.sleep(75)
        if args.install:
            log('installing the driver')
            testlib.update_driver()
        testlib.invoke_guest_run(f'e:\\ddtest.exe stress {args.rounds}')

        settings = None
        checked = set()
        results = []
        deadline = time.monotonic() + 120 + 15 * args.rounds
        done = False
        while not done and time.monotonic() < deadline:
            time.sleep(0.2)
            if not serial.is_file():
                continue
            text = serial.read_text(errors='replace')
            if settings is None and (m := re.search(r'STRESS rounds=(\d+) cell=(\d+) step=(\d+)[^\n]*', text)):
                settings = {'cell': int(m[2]), 'step': int(m[3])}
                log(m[0])
            for m in re.finditer(r'GRID round=(\d+) width=(\d+) height=(\d+)[^\n]*\n', text):
                round_ = int(m[1])
                if round_ in checked:
                    continue
                checked.add(round_)
                time.sleep(0.5)                 # let the last batch land
                shot = out_dir / f'round-{round_:02d}.ppm'
                try:
                    testlib.screendump(shot, 'ppm')
                except TestError as error:
                    log(f'screendump failed: {error}')
                wait = time.monotonic() + 5
                while not shot.is_file() and time.monotonic() < wait:
                    time.sleep(0.1)
                if not shot.is_file():
                    verdict = 'no screenshot'
                elif settings is None:
                    verdict = 'no STRESS line before the grid'
                else:
                    verdict = check(shot, round_, int(m[2]), int(m[3]), settings['cell'], settings['step'])
                line = f'{m[0].strip()} => {verdict}'
                log(line)
                results.append((round_, verdict.startswith('ok'), line))
            if 'STRESS done' in text:
                done = True
            for m in re.finditer(r'ERROR[^\n]*', text):
                if m[0] not in checked:
                    checked.add(m[0])
                    log(m[0])

        failed = sum(1 for _, ok, _ in results if not ok)
        summary = (f'stress: {len(results)} of {args.rounds} rounds checked, {failed} wrong'
                   + ('' if done else ', guest did not finish'))
        log(summary)
        (out_dir / 'results.txt').write_text('\n'.join(line for _, _, line in results) + '\n' + summary + '\n')
        if args.config == 'chk':
            noisy = re.compile(r'assert|fail|error|timeout|reset')
            for line in [l for l in testlib.driver_log(True) if noisy.search(l)][:40]:
                log(f'log: {line}')
            debug_log = testlib.TEST_DIR / 'debug.log'
            if debug_log.is_file():
                (out_dir / 'debug.log').write_bytes(debug_log.read_bytes())
        log(f'Results in {out_dir}')
        return 0 if failed == 0 and done else 1
    finally:
        testlib.stop_vm()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--config', choices=('chk', 'fre'), default='fre')
    parser.add_argument('--disk', help='guest disk (default: vm/xp-bench.qcow2)')
    parser.add_argument('--install', action='store_true', help='reinstall the driver from the build output first')
    parser.add_argument('--rounds', type=int, default=24)
    parser.add_argument('--out-dir')
    testlib.add_vm_arguments(parser)
    return run(parser.parse_args())


if __name__ == '__main__':
    sys.exit(testlib.main_guard(main))
