#!/usr/bin/env python3
"""Compare display drivers on the same XP guest: throughput only.

The Linux counterpart of scripts/bench.ps1. Compares this driver on
virtio-vga, the Red Hat QXL driver on qxl-vga, and the guest's std VGA
driver; scripts/latency.py measures what a local window shows.

For each display device: boot the bench disk (a throwaway boot), start
tools/gfxbench in the guest, and watch the screen over QEMU's VNC server
with scripts/vncmarker.py. gfxbench reports, over COM1, how fast each
workload ran in the guest; the VNC client counts how many of those frames
reached the host's display. Both go into one table.

    python3 scripts/bench.py                          # all three, 1024x768, 5 s x 3 passes
    python3 scripts/bench.py --vga virtio,qxl --seconds 3 --passes 1
    python3 scripts/bench.py --qemu-args '-machine kernel-irqchip=split'

Output goes to vm/bench/<time>/: <vga>.serial (gfxbench's lines),
<vga>.vnc.csv (markers the host saw), results.csv (every pass) and
summary.md (medians across passes).

The bench disk is vm/xp-bench.qcow2, made by scripts/bench-setup.py (or
bench-setup.ps1 on Windows): a copy of vm/xp.qcow2 with the free build of
this driver and the Red Hat QXL driver installed, each bound to its own
device. gfxbench.exe comes from --bin or the build output (testlib.py).

What the host-side figure means: QEMU's VNC server sends at most one
update every 30 ms, so "shown fps" tops out near 33 for every device.
"""

from __future__ import annotations

import argparse
import csv
import subprocess
import sys
import time
from datetime import datetime
from pathlib import Path

import testlib
from testlib import ROOT, TestError, log

NAMES = {'virtio': 'virtio-gpu (this driver)', 'qxl': 'QXL (Red Hat)', 'std': 'std VGA'}
COLUMNS = ['Vga', 'Driver', 'Pass', 'Workload', 'Frames', 'Ms', 'GuestFps', 'GuestOpsPerSec',
           'ShownFrames', 'ShownFps', 'ShownPercent', 'Note']
VNC_DISPLAY = 1


def device_list(text: str) -> list[str]:
    devices = [d.strip() for d in text.split(',') if d.strip()]
    for device in devices:
        if device not in NAMES:
            raise argparse.ArgumentTypeError(f'unknown device {device}; use virtio, qxl or std')
    return devices


def fields_of(line: str) -> dict:
    fields = {}
    for token in line.split(' '):
        key, sep, value = token.partition('=')
        if sep and key.isalpha() and key.islower():
            fields[key] = value
    return fields


def read_results(vga: str, serial_path: Path, vnc_path: Path):
    lines = serial_path.read_text(errors='replace').splitlines() if serial_path.is_file() else []

    def first(prefix):
        return next((line[len(prefix):] for line in lines if line.startswith(prefix)), '')
    info = {'Vga': vga, 'Driver': first('DRIVER '), 'Mode': first('GFXBENCH '), 'DDraw': first('DDRAW ')}

    # What the host saw: runs of the same workload id between idle markers.
    segments = []
    current = None
    if vnc_path.is_file():
        for line in vnc_path.read_text(errors='replace').splitlines():
            if line.startswith('#') or not line.strip():
                continue
            workload = int(line.split(',')[1])
            if workload == 15:
                current = None
                continue
            if current is None or current['Id'] != workload:
                current = {'Id': workload, 'Count': 0}
                segments.append(current)
            current['Count'] += 1

    rows = []
    index = 0
    for line in lines:
        if not (line.startswith('RESULT ') or line.startswith('SKIP ')):
            continue
        fields = fields_of(line)
        row = dict.fromkeys(COLUMNS)
        row.update(Vga=vga, Driver=info['Driver'], Pass=int(fields.get('pass', 0)),
                   Workload=fields.get('workload'), Note='')
        if line.startswith('SKIP'):
            row['Note'] = f'skipped: {fields.get("reason")}'
        else:
            row['Frames'] = int(fields['frames'])
            row['Ms'] = float(fields['ms'])
            row['GuestFps'] = float(fields['fps'])
            row['GuestOpsPerSec'] = float(fields['opsps'])
            if line.endswith(' failed'):
                row['Note'] = 'failed part-way'
            # Segments come in the same order as the results; a missing one is left blank.
            if index < len(segments) and segments[index]['Id'] == int(fields['id']):
                row['ShownFrames'] = segments[index]['Count']
                row['ShownFps'] = round(row['ShownFrames'] * 1000.0 / row['Ms'], 1)
                row['ShownPercent'] = round(min(100, row['ShownFrames'] * 100.0 / max(1, row['Frames'])), 1)
                index += 1
            else:
                row['Note'] = (row['Note'] + ' host saw no frames').strip()
        rows.append(row)
    return rows, info


def median(values):
    ordered = sorted(v for v in values if v is not None)
    if not ordered:
        return None
    middle = len(ordered) // 2
    return ordered[middle] if len(ordered) % 2 else (ordered[middle - 1] + ordered[middle]) / 2


def summary_lines(all_rows, infos, devices, qemu_args: str = '', host: str | None = None) -> list[str]:
    """summary.md: medians across passes, one row per workload, one column pair per device."""
    workloads = list(dict.fromkeys(row['Workload'] for row in all_rows))
    md = [f'# gfxbench, {datetime.now():%Y-%m-%d %H:%M}' + (f', QEMU {qemu_args}' if qemu_args else ''), '',
          *([f'Host: {host}', ''] if host else [])]
    for info in infos:
        md.append(f'- **{NAMES[info["Vga"]]}**: driver `{info["Driver"]}`, {info["Mode"]}, DirectDraw: {info["DDraw"]}')
    md += ['', 'Guest = workload frames per second inside the guest (ops/s in brackets for multi-op frames). '
           'Shown = distinct frames the host display received per second, via VNC (capped near 33). '
           'Medians of the passes.', '']
    header, rule = '| workload |', '|---|'
    for device in devices:
        header += f' {device} guest | {device} shown |'
        rule += '---:|---:|'
    md += [header, rule]
    for workload in workloads:
        line = f'| {workload} |'
        for device in devices:
            rows = [r for r in all_rows if r['Vga'] == device and r['Workload'] == workload]
            done = [r for r in rows if r['GuestFps'] is not None]
            if not done:
                note = rows[0]['Note'] if rows else ''
                line += f' {note} | |'
                continue
            fps = median(r['GuestFps'] for r in done)
            ops = median(r['GuestOpsPerSec'] for r in done)
            shown = median(r['ShownFps'] for r in done)
            guest = testlib.number(fps)
            if abs(ops - fps) > 0.5:
                guest += f' ({testlib.number(ops, 0)})'
            line += f' {guest} | {testlib.number(shown) if shown is not None else "n/a"} |'
        md.append(line)
    return md


def run(args) -> int:
    disk = Path(args.disk) if args.disk else ROOT / 'vm' / 'xp-bench.qcow2'
    if not disk.is_file():
        raise TestError(f'No bench disk at {disk}. Make it with scripts/bench-setup.py, or copy it from the Windows host in binary mode.')
    out_dir = Path(args.out_dir) if args.out_dir else ROOT / 'vm' / 'bench' / datetime.now().strftime('%Y%m%d-%H%M%S')
    out_dir.mkdir(parents=True, exist_ok=True)
    accel = args.accel or testlib.default_accel()
    reader_script = Path(__file__).resolve().parent / 'vncmarker.py'

    all_rows, infos = [], []
    for device in args.vga:
        serial = out_dir / f'{device}.serial'
        vnc = out_dir / f'{device}.vnc.csv'
        log(f'== {NAMES[device]}: booting')
        testlib.start_vm(vga=device, disk=disk, config='fre', serial_file=serial, vnc_display=VNC_DISPLAY,
                         extra_args=args.qemu_args, accel=accel, bin_dir=args.bin_dir, require=('gfxbench.exe',))
        # The VNC reader runs in its own process so it keeps up while this one waits.
        reader = subprocess.Popen([sys.executable, str(reader_script), '127.0.0.1', str(5900 + VNC_DISPLAY), str(vnc)])
        try:
            time.sleep(args.boot_seconds)
            testlib.invoke_guest_run(f'e:\\gfxbench.exe {args.width} {args.height} {args.seconds} {args.passes}')
            # Ten workloads a pass, each with a second of idle and some setup; slow
            # drivers overrun their seconds by the length of one frame at most.
            limit = time.monotonic() + 120 + args.passes * 10 * (args.seconds + 4)

            def finished():
                return serial.is_file() and any(line.startswith('DONE') for line in
                                                 serial.read_text(errors='replace').splitlines())
            while time.monotonic() < limit and not finished():
                time.sleep(5)
            if not finished():
                log(f'warning: {device}: gfxbench did not finish; saving a screenshot')
                try:
                    log(str(testlib.save_screenshot(f'bench-{device}-timeout')))
                except TestError as error:
                    log(f'   no screenshot: {error}')
        finally:
            testlib.stop_vm()
            try:
                reader.wait(15)
            except subprocess.TimeoutExpired:
                reader.kill()

        rows, info = read_results(device, serial, vnc)
        infos.append(info)
        all_rows += rows
        log(f'   {sum(1 for r in rows if r["Frames"] is not None)} results')

    with open(out_dir / 'results.csv', 'w', newline='') as f:
        writer = csv.DictWriter(f, COLUMNS, quoting=csv.QUOTE_ALL)
        writer.writeheader()
        writer.writerows({k: ('' if v is None else v) for k, v in row.items()} for row in all_rows)

    md = summary_lines(all_rows, infos, args.vga, args.qemu_args, testlib.host_description(accel))
    (out_dir / 'summary.md').write_text('\n'.join(md) + '\n', encoding='utf-8')
    print('\n'.join(md))
    log(f'\nResults in {out_dir}')
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--vga', type=device_list, default=['virtio', 'qxl', 'std'],
                        help='devices, comma-separated (default: virtio,qxl,std)')
    parser.add_argument('--width', type=int, default=1024)
    parser.add_argument('--height', type=int, default=768)
    parser.add_argument('--seconds', type=int, default=5)
    parser.add_argument('--passes', type=int, default=3)
    parser.add_argument('--disk', help='guest disk (default: vm/xp-bench.qcow2)')
    parser.add_argument('--boot-seconds', type=int, default=75)
    parser.add_argument('--out-dir')
    parser.add_argument('--qemu-args', default='', help='more QEMU arguments for every boot, one string')
    testlib.add_vm_arguments(parser)
    return run(parser.parse_args())


if __name__ == '__main__':
    sys.exit(testlib.main_guard(main))
