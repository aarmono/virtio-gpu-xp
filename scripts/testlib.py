#!/usr/bin/env python3
"""Helpers for driving the XP test guest on a Linux host without touching it.

The Linux counterpart of scripts/testlib.ps1, for QEMU with KVM. The
benchmark scripts (bench.py, latency.py, stress.py, bench-setup.py) import
it; from a shell, its subcommands do the same by hand:

    python3 scripts/testlib.py start                 # throwaway boot: guest writes are discarded
    sleep 120                                        # XP takes about two minutes to reach the desktop
    python3 scripts/testlib.py update-driver         # reinstall the driver from E: and reboot
    python3 scripts/testlib.py run 'cmd /k e:\\ddtest.exe'
    python3 scripts/testlib.py screenshot ddtest     # vm/test/ddtest.png, from the virtio-gpu scanout
    python3 scripts/testlib.py log --brief           # port 0xE9 output of the checked drivers
    python3 scripts/testlib.py stop

The guest is the same disk image the Windows scripts use, vm/xp.qcow2 by
default. QEMU runs with -snapshot unless --persist is given, so nothing a
test does is kept.

QEMU is controlled through QMP on 127.0.0.1:45455 (keystrokes, mouse,
screenshots); a human monitor listens on 127.0.0.1:45454 for use by hand.
Its process id is kept in vm/test/qemu.pid, so only the guest this file
started is ever stopped.

Guest programs. The drivers and tools build only on Windows (WDK 7.1). The
USB stick (drive E: in the guest) is filled from, in order:
    --bin DIR (or $VIOGPU_BIN)   a folder of built files, such as an unpacked
                                 CI artifact (its debug/ folder is searched too)
    the build output in the tree (obj{chk,fre}_wxp_x86/i386), if any
    what is already on the stick (vm/test/share), with a note giving its date
.inf files are written with CRLF line ends, as a Windows checkout has them.

Output goes to vm/test/, which git ignores:
    debug.log   driver log (checked builds only)
    trace.log   QEMU's virtio_gpu_update_cursor trace
    qemu.err    QEMU's stderr
    *.png       screenshots

Limits worth knowing:
  - Screenshots do not include the hardware cursor.
  - Timings (the sleeps in update_driver and the like) were tuned for TCG on
    Windows; under KVM they are generous, not exact.
  - send_text knows US-layout keys for the characters listed in its map.
  - There is no Resize-TestVmWindow: GNOME on Wayland does not let one
    client resize another's window.
"""

from __future__ import annotations

import argparse
import json
import os
import shlex
import shutil
import signal
import socket
import subprocess
import sys
import time
from datetime import datetime
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TEST_DIR = ROOT / 'vm' / 'test'
SHARE_DIR = TEST_DIR / 'share'
PID_FILE = TEST_DIR / 'qemu.pid'
DEFAULT_DISK = ROOT / 'vm' / 'xp.qcow2'
MONITOR_PORT = 45454
QMP_PORT = 45455

# Files the guest can read from the USB stick, and where a build puts them.
GUEST_FILES = {
    'viogpu.inf': 'miniport/viogpu.inf',
    'viogpu.sys': 'miniport/obj{config}_wxp_x86/i386/viogpu.sys',
    'viogpud.dll': 'display/obj{config}_wxp_x86/i386/viogpud.dll',
    'drvinst.exe': 'tools/drvinst/obj{config}_wxp_x86/i386/drvinst.exe',
    'viogpusvc.exe': 'tools/viogpusvc/obj{config}_wxp_x86/i386/viogpusvc.exe',
    'ddtest.exe': 'tools/ddtest/obj{config}_wxp_x86/i386/ddtest.exe',
    'gfxbench.exe': 'tools/gfxbench/obj{config}_wxp_x86/i386/gfxbench.exe',
}
# What drvinst.exe installs (update_driver, install_driver).
DRIVER_FILES = ('viogpu.inf', 'viogpu.sys', 'viogpud.dll', 'drvinst.exe', 'viogpusvc.exe')


class TestError(Exception):
    """A problem with the host setup or the guest, reported without a traceback."""


def log(message: str) -> None:
    print(message, flush=True)


# ---- QEMU process ----------------------------------------------------------

def qemu_binary() -> str:
    path = os.environ.get('QEMU') or shutil.which('qemu-system-x86_64')
    if not path:
        raise TestError('qemu-system-x86_64 not found. Install qemu-system-x86 (and qemu-system-gui for '
                        'SDL and GTK windows), or set QEMU to its path.')
    return path


def qemu_version() -> str:
    try:
        out = subprocess.run([qemu_binary(), '--version'], capture_output=True, text=True, timeout=10).stdout
        return out.splitlines()[0].replace('QEMU emulator version ', '') if out else 'unknown'
    except (OSError, subprocess.TimeoutExpired, TestError):
        return 'unknown'


def default_accel() -> str:
    return 'kvm' if os.access('/dev/kvm', os.R_OK | os.W_OK) else 'tcg'


def host_description(accel: str) -> str:
    """One line on the host for a result summary."""
    uname = os.uname()
    cpu = ''
    try:
        for line in Path('/proc/cpuinfo').read_text().splitlines():
            if line.startswith('model name'):
                cpu = line.split(':', 1)[1].strip()
                break
    except OSError:
        pass
    session = os.environ.get('XDG_SESSION_TYPE', 'no session type')
    desktop = os.environ.get('XDG_CURRENT_DESKTOP', '')
    return (f'{cpu or uname.machine}, Linux {uname.release}, {desktop + " " if desktop else ""}{session}; '
            f'QEMU {qemu_version()}, {accel}')


def qemu_pid() -> int | None:
    """The process id of the guest this file started, if it is still running."""
    try:
        pid = int(PID_FILE.read_text().strip())
    except (OSError, ValueError):
        return None
    try:
        cmdline = Path(f'/proc/{pid}/cmdline').read_bytes().decode(errors='replace')
    except OSError:
        return None
    # A recycled pid belongs to something else; ours names vm/test on its command line.
    if 'qemu-system' not in cmdline or str(TEST_DIR) not in cmdline:
        return None
    return pid


def _escape(value: str) -> str:
    """QEMU option values double their commas."""
    return str(value).replace(',', ',,')


def _source_for(name: str, config: str, bin_dir: Path | None) -> Path | None:
    if bin_dir:
        for candidate in (bin_dir / name, bin_dir / 'debug' / name):
            if candidate.is_file():
                return candidate
    built = ROOT / GUEST_FILES[name].format(config=config)
    return built if built.is_file() else None


def _copy_to_share(source: Path, target: Path) -> None:
    if source.suffix.lower() == '.inf':
        text = source.read_bytes().replace(b'\r\n', b'\n').replace(b'\n', b'\r\n')
        target.write_bytes(text)
    else:
        shutil.copyfile(source, target)


def stage_share(config: str = 'chk', bin_dir: str | Path | None = None, require: tuple = (),
                extra_files: tuple = ()) -> None:
    """Fill vm/test/share, the guest's USB stick. Files in require must end up there."""
    SHARE_DIR.mkdir(parents=True, exist_ok=True)
    if bin_dir is None and os.environ.get('VIOGPU_BIN'):
        bin_dir = os.environ['VIOGPU_BIN']
    bin_dir = Path(bin_dir).expanduser().resolve() if bin_dir else None
    if bin_dir and not bin_dir.is_dir():
        raise TestError(f'--bin {bin_dir} is not a folder.')
    stale = []
    for name in GUEST_FILES:
        source = _source_for(name, config, bin_dir)
        target = SHARE_DIR / name
        if source:
            _copy_to_share(source, target)
        elif target.is_file():
            stale.append(f'{name} ({datetime.fromtimestamp(target.stat().st_mtime):%Y-%m-%d %H:%M})')
        elif name in require:
            raise TestError(f'{name} is missing: no build output for {config} in the tree, '
                            f'nothing in --bin, and none on the stick ({SHARE_DIR}). '
                            f'Build it on Windows (build.cmd {config}) and pass its folder with --bin.')
    if stale:
        log(f'   using the copies already on the stick: {", ".join(stale)}')
    for source in extra_files:
        source = Path(source)
        if not source.is_file():
            raise TestError(f'{source} is missing.')
        _copy_to_share(source, SHARE_DIR / source.name)


def start_vm(display: str = 'none', config: str = 'chk', persist: bool = False, extra_args=(),
             accel: str | None = None, vga: str = 'virtio', disk: str | Path = DEFAULT_DISK,
             share_files=(), serial_file: str | Path | None = None, vnc_display: int = -1,
             display_options: str | None = None, env: dict | None = None,
             bin_dir: str | Path | None = None, require: tuple = ()) -> subprocess.Popen:
    """Boot the guest with the build output on a read-only USB stick (drive E:).

    display is none, sdl or gtk. vga is virtio, qxl or std; qxl and std are
    for comparing other drivers, and the cursor trace is only kept for
    virtio. extra_args is a list or a string of more QEMU arguments;
    '-no-shutdown' keeps QEMU (and a throwaway boot's overlay) alive when
    the guest powers off, which a hibernate test needs. env adds to QEMU's
    environment, for example SDL_VIDEODRIVER.
    """
    disk = Path(disk).resolve()
    if not disk.is_file():
        raise TestError(f'No guest disk at {disk}. Copy it from the Windows host (in binary mode) '
                        'or create and install it with scripts/vm.ps1.')
    if qemu_pid():
        raise TestError('QEMU is already running; stop it first (python3 scripts/testlib.py stop).')
    accel = accel or default_accel()
    if accel == 'kvm' and not os.access('/dev/kvm', os.R_OK | os.W_OK):
        raise TestError('/dev/kvm is not usable by this user. Add yourself to the kvm group, or pass --accel tcg.')

    TEST_DIR.mkdir(parents=True, exist_ok=True)
    stage_share(config, bin_dir, require, tuple(share_files))
    for name in ('debug.log', 'trace.log'):
        (TEST_DIR / name).unlink(missing_ok=True)

    if isinstance(extra_args, str):
        extra_args = shlex.split(extra_args)
    device = {'virtio': ['-vga', 'none', '-device', 'virtio-vga'],
              'qxl': ['-vga', 'none', '-device', 'qxl-vga'],
              'std': ['-vga', 'std']}[vga]
    arguments = [
        qemu_binary(),
        '-name', 'viogpu-xp-test',
        # The same machine as the Windows runs. qemu64 there needed -svm for
        # WHPX on Intel; KVM does not, but the guest sees the same CPU.
        '-machine', 'pc', '-accel', accel, '-cpu', 'qemu64,-svm', '-m', '1024',
        '-drive', f'file={_escape(disk)},if=ide,index=0,media=disk',
        '-usb', '-device', 'usb-tablet', '-nic', 'user,model=rtl8139', '-rtc', 'base=localtime',
        *device,
        '-drive', f'if=none,id=share,file=fat:{_escape(SHARE_DIR)},format=raw,readonly=on',
        '-device', 'usb-storage,drive=share',
        '-debugcon', f'file:{_escape(TEST_DIR / "debug.log")}',
        '-display', display + (f',{display_options}' if display_options else ''),
        '-monitor', f'tcp:127.0.0.1:{MONITOR_PORT},server=on,wait=off',
        '-qmp', f'tcp:127.0.0.1:{QMP_PORT},server=on,wait=off',
    ]
    if vga == 'virtio':
        arguments += ['-trace', 'virtio_gpu_update_cursor', '-D', str(TEST_DIR / 'trace.log')]
    if serial_file:
        arguments += ['-serial', f'file:{_escape(Path(serial_file).resolve())}']
    if vnc_display >= 0:
        arguments += ['-vnc', f'127.0.0.1:{vnc_display}']
    if not persist:
        arguments.insert(1, '-snapshot')
    arguments += list(extra_args)

    process_env = dict(os.environ)
    process_env.update(env or {})
    with open(TEST_DIR / 'qemu.err', 'wb') as errors:
        # A session of its own, so Ctrl+C in this terminal reaches the script
        # (which stops QEMU in its finally) and not QEMU directly.
        process = subprocess.Popen(arguments, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                   stderr=errors, env=process_env, start_new_session=True)
    PID_FILE.write_text(str(process.pid))
    # QEMU fails fast on bad options or a port in use; report that here.
    deadline = time.monotonic() + 1.5
    while time.monotonic() < deadline:
        if process.poll() is not None:
            PID_FILE.unlink(missing_ok=True)
            message = (TEST_DIR / 'qemu.err').read_text(errors='replace').strip()
            raise TestError(f'QEMU exited at once (code {process.returncode}): {message}')
        time.sleep(0.1)
    log(f'QEMU started, pid {process.pid}, {accel}' + ('' if persist else ' (guest writes are discarded)'))
    return process


def stop_vm() -> None:
    """Kill QEMU. With the default -snapshot boot nothing is lost."""
    pid = qemu_pid()
    if pid:
        for sig, wait in ((signal.SIGTERM, 10), (signal.SIGKILL, 20)):
            try:
                os.kill(pid, sig)
            except ProcessLookupError:
                break
            deadline = time.monotonic() + wait
            while time.monotonic() < deadline and qemu_pid():
                time.sleep(0.2)
            if not qemu_pid():
                break
    PID_FILE.unlink(missing_ok=True)


def wait_for_exit(seconds: float) -> bool:
    """Wait for the guest to power off (QEMU exits); True if it did."""
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if not qemu_pid():
            PID_FILE.unlink(missing_ok=True)
            return True
        time.sleep(2)
    return False


# ---- QMP and the monitor ---------------------------------------------------

class Qmp:
    """A QMP connection; use as a context manager."""

    def __init__(self, port: int = QMP_PORT, timeout: float = 30):
        try:
            self.sock = socket.create_connection(('127.0.0.1', port), timeout=timeout)
        except OSError as error:
            raise TestError(f'cannot reach QEMU\'s QMP on port {port}: {error}') from error
        self.file = self.sock.makefile('rwb')
        self._read()                                   # the greeting
        self.command('qmp_capabilities')

    def _read(self) -> dict:
        while True:
            line = self.file.readline()
            if not line:
                raise TestError('QEMU closed the QMP connection')
            message = json.loads(line)
            if 'event' not in message:
                return message

    def command(self, name: str, **arguments):
        request = {'execute': name}
        if arguments:
            request['arguments'] = arguments
        self.file.write(json.dumps(request).encode() + b'\n')
        self.file.flush()
        reply = self._read()
        if 'error' in reply:
            raise TestError(f'QMP {name}: {reply["error"].get("desc", reply["error"])}')
        return reply.get('return')

    def hmp(self, command_line: str) -> str:
        return self.command('human-monitor-command', **{'command-line': command_line})

    def close(self) -> None:
        try:
            self.file.close()
            self.sock.close()
        except OSError:
            pass

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()


def send_hmp(commands, delay_ms: int = 120) -> str:
    """Send one or more human monitor commands, delay_ms apart; returns their output."""
    if isinstance(commands, str):
        commands = [commands]
    output = []
    with Qmp() as qmp:
        time.sleep(0.3)
        for command in commands:
            output.append(qmp.hmp(command))
            time.sleep(delay_ms / 1000)
    time.sleep(0.8)
    return ''.join(output)


def send_key(keys) -> None:
    """Press keys by QEMU name, for example 'ret', 'esc', 'alt-c', 'meta_l-r' (Win+R)."""
    if isinstance(keys, str):
        keys = [keys]
    send_hmp([f'sendkey {key}' for key in keys], 400)


_KEY_NAMES = {
    ' ': 'spc', '\\': 'backslash', ':': 'shift-semicolon', '.': 'dot', '-': 'minus',
    '_': 'shift-minus', '/': 'slash', ',': 'comma', '=': 'equal',
    '"': 'shift-apostrophe', '&': 'shift-7', '>': 'shift-dot',
}


def send_text(text: str) -> None:
    """Type a string into the guest."""
    commands = []
    for character in text:
        if character in _KEY_NAMES:
            commands.append(f'sendkey {_KEY_NAMES[character]}')
        elif 'A' <= character <= 'Z':
            commands.append(f'sendkey shift-{character.lower()}')
        else:
            commands.append(f'sendkey {character}')
    send_hmp(commands)


def send_mouse(x: int, y: int, screen_width: int = 1280, screen_height: int = 800) -> None:
    """Move the guest pointer to a pixel position; pass the guest's current resolution."""
    with Qmp() as qmp:
        qmp.command('input-send-event', events=[
            {'type': 'abs', 'data': {'axis': 'x', 'value': int(x * 32767 / screen_width)}},
            {'type': 'abs', 'data': {'axis': 'y', 'value': int(y * 32767 / screen_height)}},
        ])


def screendump(path: str | Path, fmt: str = 'png') -> Path:
    """Save the guest screen to path (png or ppm)."""
    path = Path(path).resolve()
    with Qmp() as qmp:
        qmp.command('screendump', filename=str(path), format=fmt)
    return path


def save_screenshot(name: str) -> Path:
    """Save the guest screen as vm/test/<name>.png and return the path."""
    return screendump(TEST_DIR / f'{name}.png')


def driver_log(brief: bool = False) -> list[str]:
    """The checked drivers' log. brief drops the pointer-shape drawings and flush counters."""
    import re
    path = TEST_DIR / 'debug.log'
    if not path.is_file():
        return []
    lines = path.read_text(errors='replace').splitlines()
    if brief:
        noise = re.compile(r'cap type|flush:|pointer shape|^viogpud: [.#O+]{32}$')
        lines = [line for line in lines if not noise.search(line)]
    return lines


def cursor_trace() -> list[str]:
    """What QEMU saw on the cursor queue. The file is buffered, so recent lines can lag."""
    path = TEST_DIR / 'trace.log'
    return path.read_text(errors='replace').splitlines() if path.is_file() else []


def invoke_guest_run(command_line: str) -> None:
    """Open Start > Run in the guest, type a command line and press Enter."""
    send_key('meta_l-r')
    time.sleep(3)
    send_text(command_line)
    send_key('ret')


def enable_driver_tuning() -> None:
    """Let a free build's measurement controls change the driver's settings.

    See inc/viogpu_ioctl.h, VIOGPU_TUNING_VALUE: ddtest's bench, calls,
    stress, pointer, ioctl and simd modes, and gfxbench latency with a
    hold-off, burst cap or shared setting. Read at boot, so call it before
    update_driver's reboot or reboot after it. Call once the desktop is up;
    the guest needs the driver's service key, which any earlier install of
    it made.
    """
    invoke_guest_run('reg add HKLM\\SYSTEM\\CurrentControlSet\\Services\\viogpu\\Parameters '
                     '/v AllowTuning /t REG_DWORD /d 1 /f')
    time.sleep(5)


def update_driver(command_line: str = 'e:\\drvinst.exe') -> None:
    """For a guest that already has the driver: reinstall it from E: and reboot.

    Accepts the unsigned-driver prompt. Call once the desktop is up; returns
    about three and a half minutes later with the desktop up again. Another
    command_line installs another driver on a device whose wizard is not up,
    for example a VESA driver on std VGA.
    """
    invoke_guest_run(command_line)
    time.sleep(25)
    send_key('alt-c')            # Continue Anyway
    time.sleep(40)
    send_key('ret')
    time.sleep(2)
    invoke_guest_run('shutdown -r -t 0')
    time.sleep(150)


def install_driver(command_line: str = 'e:\\drvinst.exe') -> None:
    """For a guest on the stock VGA driver: dismiss the Found New Hardware wizard, then install.

    The wizard blocks the USB stick from mounting until it is gone. Another
    command_line installs another driver, for example
    'e:\\drvinst.exe e:\\qxl.inf PCI\\VEN_1B36&DEV_0100'.
    """
    send_key('meta_l-r')         # give Alt+Tab something to switch away from
    time.sleep(3)
    send_key('alt-tab')
    time.sleep(2)
    send_key('esc')              # cancels the wizard; the Run box stays open
    time.sleep(30)
    send_text(command_line)
    send_key('ret')
    time.sleep(20)
    send_key('alt-c')
    time.sleep(30)
    send_key('ret')
    time.sleep(2)
    invoke_guest_run('shutdown -r -t 0')
    time.sleep(150)


# ---- Markers -----------------------------------------------------------------

# tools/gfxbench draws a 128x8 strip of 32 black and white cells, 4 pixels
# each, that encodes a workload id and a frame number with a check byte.
MARKER_CELLS, MARKER_CELL_W, MARKER_H = 32, 4, 8
MARKER_W = MARKER_CELLS * MARKER_CELL_W


def _bit(b: int, g: int, r: int) -> int:
    if r > 192 and g > 192 and b > 192:
        return 1
    if r < 64 and g < 64 and b < 64:
        return 0
    return -1


def decode_marker(row1, row6, x: int = 0) -> int:
    """The marker's 32 bits, or -1 if it does not decode.

    row1 and row6 are the marker's second and seventh pixel rows as BGRx
    bytes (blue first, as X11, Mutter and our VNC pixel format all give
    them); x is the marker's left edge in pixels within those rows. A strip
    read half-drawn, or not a marker at all, fails the check byte.
    """
    bits = 0
    for cell in range(MARKER_CELLS):
        offset = (x + cell * MARKER_CELL_W + MARKER_CELL_W // 2) * 4
        top = _bit(row1[offset], row1[offset + 1], row1[offset + 2])
        if top < 0 or top != _bit(row6[offset], row6[offset + 1], row6[offset + 2]):
            return -1
        bits = (bits << 1) | top
    if bits >> 28 != 0xB:
        return -1
    workload, counter, check = (bits >> 24) & 15, (bits >> 8) & 0xFFFF, bits & 0xFF
    if ((counter & 0xFF) ^ (counter >> 8) ^ (workload * 17) ^ 0xA5) & 0xFF != check:
        return -1
    return bits


def find_marker(pixels, width: int, height: int, stride: int | None = None):
    """Search a BGRx image for a marker; returns its top-left (x, y) or None."""
    import re
    stride = stride or width * 4
    data = bytes(pixels)
    # The sync cells, 1011: 4 white, 4 black and 8 white pixels in a row.
    white, black = rb'[\xc1-\xff]{3}.', rb'[\x00-\x3f]{3}.'
    sync = re.compile(rb'(?=(?:%s){4}(?:%s){4}(?:%s){8})' % (white, black, white), re.S)
    for match in sync.finditer(data):
        offset = match.start()
        y, column = divmod(offset, stride)
        if column % 4 or column // 4 + MARKER_W > width:
            continue
        x = column // 4
        # The first row that matches is the strip's top row.
        for top in (y, y - 1):
            if top < 0 or top + MARKER_H > height:
                continue
            row1 = data[(top + 1) * stride:(top + 2) * stride]
            row6 = data[(top + 6) * stride:(top + 7) * stride]
            if decode_marker(row1, row6, x) >= 0:
                return x, top
    return None


def marker_fields(bits: int) -> tuple[int, int]:
    """The workload id and frame number of a decoded marker."""
    return (bits >> 24) & 15, (bits >> 8) & 0xFFFF


def number(value: float, decimals: int = 1) -> str:
    """Format as .NET's N format in Windows PowerShell does ('{0:N1}'), for tables like the Windows runs'.

    It rounds to 15 significant digits and then half away from zero, so
    31.249999999999996 shows as 31.3 where Python's own format gives 31.2.
    """
    from decimal import ROUND_HALF_UP, Decimal
    rounded = Decimal(f'{value:.15g}').quantize(Decimal(1).scaleb(-decimals), rounding=ROUND_HALF_UP)
    return f'{rounded:,.{decimals}f}'


# ---- Command line --------------------------------------------------------------

def add_vm_arguments(parser: argparse.ArgumentParser) -> None:
    """Options every script that boots the guest shares."""
    parser.add_argument('--accel', choices=('kvm', 'tcg'), default=None,
                        help='accelerator (default: kvm if /dev/kvm is usable, else tcg)')
    parser.add_argument('--bin', dest='bin_dir', default=None,
                        help='folder of built guest files (default: $VIOGPU_BIN, then the build output)')


def run_cli(argv=None) -> int:
    parser = argparse.ArgumentParser(description='Drive the XP test guest by hand.')
    commands = parser.add_subparsers(dest='command', required=True)
    start = commands.add_parser('start', help='boot the guest')
    start.add_argument('--display', choices=('none', 'sdl', 'gtk'), default='none')
    start.add_argument('--config', choices=('chk', 'fre'), default='chk')
    start.add_argument('--persist', action='store_true', help='keep the guest\'s writes')
    start.add_argument('--vga', choices=('virtio', 'qxl', 'std'), default='virtio')
    start.add_argument('--disk', default=str(DEFAULT_DISK))
    start.add_argument('--serial-file')
    start.add_argument('--vnc-display', type=int, default=-1)
    start.add_argument('--display-options')
    start.add_argument('--qemu-args', default='', help='more QEMU arguments, one string')
    add_vm_arguments(start)
    commands.add_parser('stop', help='kill QEMU')
    commands.add_parser('status', help='say whether the guest is running')
    run = commands.add_parser('run', help='Start > Run a command line in the guest')
    run.add_argument('command_line')
    key = commands.add_parser('key', help="press keys by QEMU name, such as ret or alt-c")
    key.add_argument('keys', nargs='+')
    text = commands.add_parser('text', help='type text')
    text.add_argument('text')
    mouse = commands.add_parser('mouse', help='move the guest pointer')
    mouse.add_argument('x', type=int)
    mouse.add_argument('y', type=int)
    mouse.add_argument('--screen', default='1280x800', help='the guest resolution, WxH')
    shot = commands.add_parser('screenshot', help='save vm/test/<name>.png')
    shot.add_argument('name')
    log_parser = commands.add_parser('log', help='the checked drivers\' log')
    log_parser.add_argument('--brief', action='store_true')
    commands.add_parser('trace', help='QEMU\'s cursor trace')
    commands.add_parser('tuning', help='set the driver\'s AllowTuning switch in the guest')
    update = commands.add_parser('update-driver', help='reinstall the driver from E: and reboot')
    update.add_argument('command_line', nargs='?', default='e:\\drvinst.exe')
    install = commands.add_parser('install-driver', help='install on a guest still on stock VGA')
    install.add_argument('command_line', nargs='?', default='e:\\drvinst.exe')
    args = parser.parse_args(argv)

    if args.command == 'start':
        start_vm(display=args.display, config=args.config, persist=args.persist, vga=args.vga,
                 disk=args.disk, serial_file=args.serial_file, vnc_display=args.vnc_display,
                 display_options=args.display_options, extra_args=args.qemu_args,
                 accel=args.accel, bin_dir=args.bin_dir)
    elif args.command == 'stop':
        stop_vm()
    elif args.command == 'status':
        pid = qemu_pid()
        log(f'running, pid {pid}' if pid else 'not running')
    elif args.command == 'run':
        invoke_guest_run(args.command_line)
    elif args.command == 'key':
        send_key(args.keys)
    elif args.command == 'text':
        send_text(args.text)
    elif args.command == 'mouse':
        width, height = (int(v) for v in args.screen.lower().split('x'))
        send_mouse(args.x, args.y, width, height)
    elif args.command == 'screenshot':
        log(str(save_screenshot(args.name)))
    elif args.command == 'log':
        print('\n'.join(driver_log(args.brief)))
    elif args.command == 'trace':
        print('\n'.join(cursor_trace()))
    elif args.command == 'tuning':
        enable_driver_tuning()
    elif args.command == 'update-driver':
        update_driver(args.command_line)
    elif args.command == 'install-driver':
        install_driver(args.command_line)
    return 0


def main_guard(function, *args, **kwargs) -> int:
    """Run a script's main, turning TestError into a message and exit code 1."""
    try:
        return function(*args, **kwargs) or 0
    except TestError as error:
        print(f'error: {error}', file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        print('interrupted', file=sys.stderr)
        return 130


if __name__ == '__main__':
    sys.exit(main_guard(run_cli))
