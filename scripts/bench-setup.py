#!/usr/bin/env python3
"""Make vm/xp-bench.qcow2, the disk scripts/bench.py and latency.py compare drivers on.

The Linux counterpart of scripts/bench-setup.ps1. Copies vm/xp.qcow2
(which already has this driver and a working std VGA driver), installs the
free build of this driver over it with its measurement controls allowed
(enable_driver_tuning), then the Red Hat QXL driver on qxl-vga, each
followed by a clean shutdown. Takes about ten minutes and drives the guest
through testlib.py.

    python3 scripts/bench-setup.py --qxl-dir vm/drivers/qxl-xp/x/xp/x86 --bin <free build>

--qxl-dir holds qxl.inf, qxl.cat, qxl.sys and qxldd.dll from qxl_xp_x86.zip
(spice-space.org, download/windows/qxl/qxl-0.1-21/, the last release with
an XP build). The driver's files come from --bin or the build output of
the free configuration (build.cmd fre on Windows).
"""

from __future__ import annotations

import argparse
import shutil
import sys
import time
from pathlib import Path

import testlib
from testlib import ROOT, TestError, log


def stop_guest() -> None:
    testlib.invoke_guest_run('shutdown -s -t 0')
    if not testlib.wait_for_exit(180):
        raise TestError('The guest did not shut down.')


def run(args) -> int:
    source = ROOT / 'vm' / 'xp.qcow2'
    disk = Path(args.disk) if args.disk else ROOT / 'vm' / 'xp-bench.qcow2'
    qxl_dir = Path(args.qxl_dir)
    qxl = [qxl_dir / name for name in ('qxl.inf', 'qxl.cat', 'qxl.sys', 'qxldd.dll')]
    for path in qxl:
        if not path.is_file():
            raise TestError(f'{path} is missing.')
    if not source.is_file():
        raise TestError(f'No guest disk at {source}.')
    if disk.exists() and not args.force:
        raise TestError(f'{disk} exists; pass --force to replace it.')
    if testlib.qemu_pid():
        raise TestError('QEMU is already running; stop it first.')
    log(f'copying {source.name} to {disk.name}')
    shutil.copyfile(source, disk)

    log('virtio-vga: installing the free build')
    testlib.start_vm(vga='virtio', disk=disk, config='fre', persist=True, accel=args.accel,
                     bin_dir=args.bin_dir, require=testlib.DRIVER_FILES)
    try:
        time.sleep(75)
        testlib.enable_driver_tuning()
        testlib.update_driver()
        stop_guest()

        log('qxl-vga: installing the QXL driver')
        testlib.start_vm(vga='qxl', disk=disk, config='fre', persist=True, accel=args.accel,
                         bin_dir=args.bin_dir, share_files=qxl, require=('drvinst.exe',))
        time.sleep(75)
        testlib.install_driver('e:\\drvinst.exe e:\\qxl.inf PCI\\VEN_1B36&DEV_0100')
        stop_guest()
    finally:
        testlib.stop_vm()
    log(f'Done: {disk}')
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--qxl-dir', required=True, help='folder with qxl.inf, qxl.cat, qxl.sys and qxldd.dll')
    parser.add_argument('--disk', help='the disk to make (default: vm/xp-bench.qcow2)')
    parser.add_argument('--force', action='store_true', help='replace an existing bench disk')
    testlib.add_vm_arguments(parser)
    return run(parser.parse_args())


if __name__ == '__main__':
    sys.exit(testlib.main_guard(main))
