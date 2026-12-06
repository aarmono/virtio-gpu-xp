#!/usr/bin/env python3
"""Measure display latency as seen in a local QEMU window (SDL or GTK).

The Linux counterpart of scripts/latency.ps1, for each display device:
this driver on virtio-vga, QXL, and std VGA.

Boots the bench disk with a real window, runs "gfxbench latency" in the
guest, and times each change from the moment the guest starts drawing it
to the moment it shows in the window (scripts/latency_probe.py).

    python3 scripts/latency.py                          # all devices, sdl and gtk
    python3 scripts/latency.py --vga virtio --ui sdl --trials 20
    python3 scripts/latency.py --vga virtio --ui sdl --hold-off 0,1,8,16 --burst-max 0
    python3 scripts/latency.py --vga virtio --ui sdl --burst-max 1,8,16
    python3 scripts/latency.py --capture screencast     # what GNOME shows, QEMU on native Wayland

--hold-off and --burst-max run this driver once per combination, with the
miniport's flush hold-off (the first window after idle) and the most it may
grow to during a burst set to those many milliseconds (DESIGN.md section
8); a cap at or below the hold-off keeps it fixed. Leave one out to keep
the driver's own value. QXL and std VGA ignore both and run once. For this
driver the summary also gives the batches and rectangles sent to the host
per trial. --shared 0,1 does the same for the shared flush slots (off:
every flush is an IOCTL).

How the window is read (--capture; latency_probe.py has the details):
  window      (default under Wayland) QEMU's own window, read through X11
              many times a millisecond. QEMU runs on Xwayland for this
              (SDL_VIDEODRIVER=x11, GDK_BACKEND=x11). Leaves out the
              compositor's wait for the next refresh, up to one refresh
              period, which the Windows runs included.
  screen      (default under an X11 session) the screen, through X11: what
              the compositor shows, as on Windows. The window is asked to
              stay on top; leave the screen alone while it runs.
  screencast  the screen, through Mutter's ScreenCast: what GNOME shows, with
              QEMU on its own default backends. GNOME 46 delivers about 30
              frames a second from a 60 Hz screen, so latencies read up to
              a refresh late and the animation's shown fps tops out near 30.

Trials (gfxbench.c, "gfxbench latency"), each from a quiet screen:
    key       one character drawn
    repaint   a dialog-sized repaint, about 110 GDI calls
    scroll    an 800x600 area scrolled by one line
    full      the whole screen redrawn from an application buffer
    anim      320x240 animation paced at 60 fps (5x the trial count)

Output: vm/bench/latency-<time>/<vga>-<ui>.csv (raw events), results.csv
and summary.md. The window must show the guest 1:1: keep display scaling
at 100%.
"""

from __future__ import annotations

import argparse
import csv
import math
import os
import re
import shlex
import subprocess
import sys
import time
from datetime import datetime
from pathlib import Path

import testlib
from testlib import ROOT, TestError, log

SERIAL_PORT = 45460
COLUMNS = ['Driver', 'Trial', 'Count', 'Shown', 'LatMedian', 'LatP90', 'LatMax', 'GuestMedian', 'ShownFps',
           'GapP90', 'GapMax', 'Capture', 'HoldOffMs', 'BurstMaxMs', 'SharedOn', 'RequestsPerTrial',
           'SubmitsPerTrial', 'RectsPerTrial', 'Vga', 'Ui']


def choice_list(choices, kind=str, low=None, high=None):
    def parse(text: str):
        values = []
        for item in (part.strip() for part in text.split(',')):
            if not item:
                continue
            value = kind(item)
            if choices and value not in choices:
                raise argparse.ArgumentTypeError(f'{item}: use {", ".join(choices)}')
            if low is not None and not low <= value <= high:
                raise argparse.ArgumentTypeError(f'{item}: must be {low} to {high}')
            values.append(value)
        return values
    return parse


def percentile(values, p):
    ordered = sorted(values)
    if not ordered:
        return None
    return ordered[min(len(ordered) - 1, math.floor(p * len(ordered)))]


def read_latency(path: Path):
    """One row per trial type from a probe CSV, as latency.ps1's Read-Latency."""
    starts, guest, seen, names = {}, {}, {}, {}
    flush = {}
    driver, note = '', ''
    hold_off = burst_max = shared_on = None
    for line in path.read_text(errors='replace').splitlines():
        if line.startswith('#'):
            if 'captures' in line:
                note = line.lstrip('# ')
            elif any(word in line for word in ('marker not found', 'no QEMU window', 'failed', 'needs', 'no GFXBENCH', 'no connection', 'refused', 'no PipeWire')):
                log(f'warning: {path.name}: {line.lstrip("# ")}')
            continue
        parts = line.split(',', 2)
        if len(parts) < 3:
            continue
        t = float(parts[1])
        if parts[0] == 'V':
            workload, counter = parts[2].split(',')[:2]
            seen.setdefault(f'{int(workload)}/{int(counter)}', t)
        elif parts[0] == 'L':
            text = parts[2]
            if m := re.match(r'^S (\d+) (\d+)', text):
                starts[f'{m[1]}/{m[2]}'] = t
            elif m := re.match(r'^E (\d+) (\d+) (\d+)', text):
                guest[f'{m[1]}/{m[2]}'] = float(m[3]) / 1000
            elif m := re.match(r'^BEGIN id=(\d+) trial=(\S+)', text):
                names[int(m[1])] = m[2]
            elif m := re.match(r'^DRIVER (.*)$', text):
                driver = m[1]
            elif m := re.match(r'^ERROR (.*)$', text):
                log(f'warning: {path.name}: {m[1]}')
            elif m := re.match(r'^FLUSH holdoff=(\d+)(?: burst=(\d+))?(?: shared=(\d+))?', text):
                hold_off = int(m[1])
                if m[2]:
                    burst_max = int(m[2])
                if m[3]:
                    shared_on = int(m[3])
            elif m := re.match(r'^FLUSH id=(\d+) .*trials=(\d+) requests=(\d+) submits=(\d+) rects=(\d+)', text):
                n = float(m[2])
                flush[int(m[1])] = {'Requests': int(m[3]) / n, 'Submits': int(m[4]) / n, 'Rects': int(m[5]) / n}
    rows = []
    for trial_id in sorted(names):
        keys = [key for key in starts if key.startswith(f'{trial_id}/')]
        latencies, guest_times, shown_times = [], [], []
        for key in keys:
            if key in guest:
                guest_times.append(guest[key])
            if key in seen:
                latencies.append(seen[key] - starts[key])
                shown_times.append(seen[key])
        span = [starts[key] for key in keys] if len(keys) > 1 else None
        shown_times.sort()
        intervals = [b - a for a, b in zip(shown_times, shown_times[1:])]
        counts = flush.get(trial_id)
        rows.append({
            'Driver': driver, 'Trial': names[trial_id], 'Count': len(keys), 'Shown': len(latencies),
            'LatMedian': percentile(latencies, 0.5), 'LatP90': percentile(latencies, 0.9),
            'LatMax': max(latencies) if latencies else None,
            'GuestMedian': percentile(guest_times, 0.5),
            'ShownFps': (len(latencies) * 1000 / (max(span) - min(span))) if span and max(span) > min(span) else None,
            'GapP90': percentile(intervals, 0.9), 'GapMax': max(intervals) if intervals else None,
            'Capture': note, 'HoldOffMs': hold_off, 'BurstMaxMs': burst_max, 'SharedOn': shared_on,
            'RequestsPerTrial': counts['Requests'] if counts else None,
            'SubmitsPerTrial': counts['Submits'] if counts else None,
            'RectsPerTrial': counts['Rects'] if counts else None,
        })
    return rows


class SessionGuard:
    """Refuse a locked GNOME screen or one with no monitor, and keep it from idling into the lock while a run lasts."""

    def __init__(self):
        self.bus = self.cookie = None
        try:
            import gi
            from gi.repository import Gio, GLib
            self.Gio, self.GLib = Gio, GLib
            self.bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
        except Exception:                       # no PyGObject or no session bus: nothing to guard
            self.bus = None

    def _call(self, name, path, interface, method, parameters, reply):
        return self.bus.call_sync(name, path, interface, method, parameters, self.GLib.VariantType(reply),
                                  self.Gio.DBusCallFlags.NONE, 5000, None).unpack()

    def assert_unlocked(self) -> None:
        if not self.bus:
            return
        try:
            locked = self._call('org.gnome.ScreenSaver', '/org/gnome/ScreenSaver', 'org.gnome.ScreenSaver',
                                'GetActive', None, '(b)')[0]
        except self.GLib.Error:
            return
        if locked:
            raise TestError('The screen is locked or blanked. Unlock it and keep it on for the run.')
        try:
            state = self._call('org.gnome.Mutter.DisplayConfig', '/org/gnome/Mutter/DisplayConfig',
                               'org.gnome.Mutter.DisplayConfig', 'GetCurrentState', None,
                               '(ua((ssss)a(siiddada{sv})a{sv})a(iiduba(ssss)a{sv})a{sv})')
        except self.GLib.Error:
            return
        if not state[2]:
            # With no display GNOME paints nothing: GTK windows stop updating, a
            # screencast has nothing to record, and only SDL would still give numbers.
            raise TestError('GNOME has no monitor (is the display off, or on another input?). '
                            'Turn it on and keep it on for the run.')

    def inhibit(self) -> None:
        if not self.bus or self.cookie:
            return
        try:
            # flags 8: idle (no screen blanking or lock while the session holds this)
            self.cookie = self._call('org.gnome.SessionManager', '/org/gnome/SessionManager',
                                     'org.gnome.SessionManager', 'Inhibit',
                                     self.GLib.Variant('(susu)', ('virtio-gpu-xp latency', 0,
                                                                  'Measuring display latency', 8)), '(u)')[0]
        except self.GLib.Error:
            self.cookie = None

    def release(self) -> None:
        if self.bus and self.cookie:
            try:
                self._call('org.gnome.SessionManager', '/org/gnome/SessionManager', 'org.gnome.SessionManager',
                           'Uninhibit', self.GLib.Variant('(u)', (self.cookie,)), '()')
            except self.GLib.Error:
                pass
            self.cookie = None


def fmt(value) -> str:
    return 'n/a' if value is None else testlib.number(value)


def summary_lines(results, qemu_args: str = '', host: str | None = None) -> list[str]:
    """summary.md: one table row per trial type and run, then a line per run."""
    md = [f'# Display latency in a local QEMU window, {datetime.now():%Y-%m-%d %H:%M}'
          + (f', QEMU {qemu_args}' if qemu_args else ''), '',
          *([f'Host: {host}', ''] if host else []),
          'Milliseconds from the guest starting a change to it showing in the window. Guest = time the guest spent drawing it.',
          'Hold-off (first window / burst cap, ms), batches and rects: this driver only; batches and rectangles sent to the host per trial (anim: per frame).', '',
          '| device | ui | hold-off | trial | shown | median | p90 | max | guest | batches | rects | anim fps | anim gap p90 / max |',
          '|---|---|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|']
    for r in results:
        anim = r['Trial'] == 'anim'
        gaps = f'{fmt(r["GapP90"])} / {fmt(r["GapMax"])}'
        hold = ''
        if r['HoldOffMs'] is not None:
            hold = str(r['HoldOffMs'])
            if r['BurstMaxMs'] is not None:
                hold += f' / {r["BurstMaxMs"]}'
            if r['SharedOn'] is not None:
                hold += f', shared {"on" if r["SharedOn"] else "off"}'
        md.append(f'| {r["Vga"]} | {r["Ui"]} | {hold} | {r["Trial"]} | {r["Shown"]}/{r["Count"]} | '
                  f'{fmt(r["LatMedian"])} | {fmt(r["LatP90"])} | {fmt(r["LatMax"])} | {fmt(r["GuestMedian"])} | '
                  f'{fmt(r["SubmitsPerTrial"]) if r["SubmitsPerTrial"] is not None else ""} | '
                  f'{fmt(r["RectsPerTrial"]) if r["RectsPerTrial"] is not None else ""} | '
                  f'{fmt(r["ShownFps"]) if anim else ""} | {gaps if anim else ""} |')
    md.append('')
    runs = dict.fromkeys((r['Vga'], r['Ui'], r['HoldOffMs'], r['BurstMaxMs'], r['SharedOn'], r['Driver'], r['Capture'])
                         for r in results)
    for vga, ui, hold, cap, shared, driver, note in runs:
        md.append(f'- {vga}/{ui}' + (f', hold-off {hold} ms' if hold is not None else '')
                  + (f', burst cap {cap} ms' if cap is not None else '')
                  + (f', shared slots {"on" if shared else "off"}' if shared is not None else '')
                  + f': driver `{driver}`; {note}')
    return md


def run(args) -> int:
    disk = Path(args.disk) if args.disk else ROOT / 'vm' / 'xp-bench.qcow2'
    if not disk.is_file():
        raise TestError(f'No bench disk at {disk}. Make it with scripts/bench-setup.py, or copy it from the Windows host in binary mode.')
    out_dir = Path(args.out_dir) if args.out_dir else ROOT / 'vm' / 'bench' / ('latency-' + datetime.now().strftime('%Y%m%d-%H%M%S'))
    out_dir.mkdir(parents=True, exist_ok=True)
    accel = args.accel or testlib.default_accel()
    capture = args.capture or ('screen' if os.environ.get('XDG_SESSION_TYPE') == 'x11' else 'window')
    if capture == 'screen' and os.environ.get('XDG_SESSION_TYPE') == 'wayland':
        raise TestError('--capture screen needs an X11 session (Xwayland\'s root window has no pixels); '
                        'use --capture window or screencast under Wayland.')
    if capture in ('window', 'screen') and not os.environ.get('DISPLAY'):
        raise TestError(f'--capture {capture} needs an X display (DISPLAY is not set); run from the desktop session.')
    if not os.environ.get('DISPLAY') and not os.environ.get('WAYLAND_DISPLAY'):
        raise TestError('No display: run this from the desktop session, not over ssh.')
    # X11 capture reads an X window, so QEMU's window must be an X client;
    # under Wayland that puts it on Xwayland. The screencast reads whatever
    # QEMU shows, so it leaves QEMU on its own default backends.
    qemu_env = {'SDL_VIDEODRIVER': 'x11', 'GDK_BACKEND': 'x11'} if capture != 'screencast' else {}
    probe_script = Path(__file__).resolve().parent / 'latency_probe.py'
    guard = SessionGuard()

    results = []
    try:
        guard.inhibit()
        for device in args.vga:
            # Only this driver has these settings. Each is (hold-off, burst cap,
            # shared slots); None leaves a value at the driver's own.
            hold_offs, caps, shares = [None], [None], [None]
            if device == 'virtio':
                hold_offs = args.hold_off or [None]
                caps = args.burst_max or [None]
                shares = args.shared or [None]
            settings = [(h, m, s) for h in hold_offs for m in caps for s in shares]
            for display in args.ui:
                for h, m, s in settings:
                    suffix, label, arguments = '', '', ''
                    if h is not None:
                        suffix += f'-h{h}'
                        label += f', hold-off {h} ms'
                    if m is not None:
                        suffix += f'-b{m}'
                        label += f', burst cap {m} ms'
                    if s is not None:
                        suffix += f'-s{s}'
                        label += f', shared slots {"on" if s else "off"}'
                    if (h, m, s) != (None, None, None):
                        arguments = ' ' + ' '.join('-' if v is None else str(v) for v in (h, m, s))
                    csv_path = out_dir / f'{device}-{display}{suffix}.csv'
                    guard.assert_unlocked()
                    log(f'== {device} on {display}{label}')
                    # GTK zooms virtio-gpu's screen to fit its window by default (QEMU does
                    # that for devices that take the host's size hints); show it 1:1 like
                    # the others, or the marker is scaled and cannot be read.
                    options = None
                    if display == 'gtk':
                        options = 'zoom-to-fit=off' + (f',{args.gtk_options}' if args.gtk_options else '')
                    qemu = testlib.start_vm(
                        vga=device, disk=disk, config='fre', display=display, display_options=options,
                        extra_args=['-serial', f'tcp:127.0.0.1:{SERIAL_PORT},server=on,wait=off',
                                    *shlex.split(args.qemu_args)],
                        accel=accel, env=qemu_env, bin_dir=args.bin_dir, require=('gfxbench.exe',))
                    timeout = args.boot_seconds + 120 + args.trials * 2
                    probe_args = [sys.executable, str(probe_script), '--pid', str(qemu.pid),
                                  '--serial-port', str(SERIAL_PORT), '--out', str(csv_path),
                                  '--timeout', str(timeout), '--capture', capture]
                    if args.monitor:
                        probe_args += ['--monitor', args.monitor]
                    probe = subprocess.Popen(probe_args)
                    try:
                        time.sleep(args.boot_seconds)
                        testlib.invoke_guest_run(f'e:\\gfxbench.exe latency 1024 768 {args.trials}{arguments}')
                        try:
                            probe.wait(timeout - args.boot_seconds)
                        except subprocess.TimeoutExpired:
                            log(f'warning: {device}/{display}{suffix}: no DONE from the guest')
                            try:
                                log(str(testlib.save_screenshot(f'latency-{device}-{display}{suffix}-timeout')))
                            except TestError as error:
                                log(f'   no screenshot: {error}')
                            probe.kill()
                    finally:
                        if probe.poll() is None:
                            probe.kill()
                        testlib.stop_vm()
                    if not csv_path.is_file():
                        log(f'warning: {csv_path.name}: the probe wrote nothing')
                        continue
                    for row in read_latency(csv_path):
                        row.update(Vga=device, Ui=display)
                        results.append(row)
    finally:
        guard.release()

    with open(out_dir / 'results.csv', 'w', newline='') as f:
        writer = csv.DictWriter(f, COLUMNS, quoting=csv.QUOTE_ALL)
        writer.writeheader()
        writer.writerows({k: ('' if row.get(k) is None else row[k]) for k in COLUMNS} for row in results)

    md = summary_lines(results, args.qemu_args, f'{testlib.host_description(accel)}; capture: {capture}')
    (out_dir / 'summary.md').write_text('\n'.join(md) + '\n', encoding='utf-8')
    print('\n'.join(md))
    log(f'\nResults in {out_dir}')
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--vga', type=choice_list(('virtio', 'qxl', 'std')), default=['virtio', 'qxl', 'std'],
                        help='devices, comma-separated (default: virtio,qxl,std)')
    parser.add_argument('--ui', type=choice_list(('sdl', 'gtk')), default=['sdl', 'gtk'],
                        help='windows, comma-separated (default: sdl,gtk)')
    parser.add_argument('--trials', type=int, default=40)
    parser.add_argument('--hold-off', type=choice_list(None, int, 0, 100), help='ms, comma-separated')
    parser.add_argument('--burst-max', type=choice_list(None, int, 0, 100), help='ms, comma-separated')
    parser.add_argument('--shared', type=choice_list(None, int, 0, 1), help='0, 1 or 0,1')
    parser.add_argument('--capture', choices=('window', 'screen', 'screencast'),
                        help='how to read the window (default: screen under X11, window under Wayland)')
    parser.add_argument('--monitor', help='screencast: the monitor\'s connector, such as HDMI-1 (default: primary)')
    parser.add_argument('--disk', help='guest disk (default: vm/xp-bench.qcow2)')
    parser.add_argument('--boot-seconds', type=int, default=75)
    parser.add_argument('--out-dir')
    parser.add_argument('--qemu-args', default='', help='more QEMU arguments for every boot, one string')
    parser.add_argument('--gtk-options', default='', help='more -display gtk options, such as gl=on')
    testlib.add_vm_arguments(parser)
    return run(parser.parse_args())


if __name__ == '__main__':
    sys.exit(testlib.main_guard(main))
