#!/usr/bin/env python3
"""Measure what a person at a local QEMU window sees of "gfxbench latency".

The Linux counterpart of scripts/latency.cs; scripts/latency.py runs it
next to QEMU. It times how long after the guest starts drawing a change
the change appears in QEMU's window.

Two threads share one clock (time.perf_counter):
  - the serial thread reads the guest's COM1 over a TCP chardev and logs
    each line as it arrives ("L,ms,line"). gfxbench writes "S id n" just
    before it starts trial n, so its arrival is the start time.
  - the capture side reads the marker's 128x8 pixels and logs each new
    marker it decodes ("V,ms,id,n").
The latency of trial n is V - S.

Capture methods (--capture):
  window      XGetImage of QEMU's own X11 window, polled every --interval-ms.
              QEMU must be an X client: under a Wayland session it runs on
              Xwayland (latency.py sets SDL_VIDEODRIVER and GDK_BACKEND).
              This reads what QEMU has handed to the X server, before the
              compositor: it leaves out the compositor's wait for the next
              refresh (up to one refresh period). It works with the window
              covered, and with the screen locked.
  screen      XGetImage of the root window at the marker's place on screen:
              what the compositor shows, as scripts/latency.cs read it on
              Windows. Needs an X11 session (GNOME on Xorg); the window must
              stay visible and is asked to stay on top.
  screencast  Mutter's ScreenCast D-Bus API, recording the monitor through
              PipeWire: what the compositor shows, under Wayland, with QEMU
              on its default backend (GTK native Wayland). GNOME 46 sends a
              frame only when the screen changes, and its rate limiter drops
              some: on a 60 Hz screen frames came one or two refreshes apart
              (40-45 a second for a 60 fps animation), so a latency can read
              a refresh or more late.

Output (CSV): "# ..." notes, "L,ms,line" serial lines, "V,ms,id,n" markers.
"""

from __future__ import annotations

import argparse
import ctypes
import ctypes.util
import os
import socket
import sys
import threading
import time

from testlib import MARKER_H, MARKER_W, decode_marker, find_marker, marker_fields

clock_zero = time.perf_counter()


def now_ms() -> float:
    return (time.perf_counter() - clock_zero) * 1000


def in_time(timeout_s: float) -> bool:
    return now_ms() < timeout_s * 1000


class Probe:
    def __init__(self, out_path: str):
        # Line-buffered: a probe that has to be killed keeps everything it saw.
        self.out = open(out_path, 'w', encoding='ascii', errors='replace', buffering=1)
        self.lock = threading.Lock()
        self.done = threading.Event()
        self.started = threading.Event()
        # Where the marker is, relative to where it was found: gfxbench's "SPOT dx dy"
        # before each trial type (full and anim put theirs in the screen's corner).
        self.offset = (0, 0)

    def wait_for_gfxbench(self, timeout_s: float) -> bool:
        """Wait for gfxbench's first line; False (with a note) if it never came."""
        while not self.started.is_set() and not self.done.is_set() and in_time(timeout_s):
            time.sleep(0.1)
        if not self.started.is_set():
            self.write('# no GFXBENCH line from the guest')
            return False
        return True

    def write(self, line: str) -> None:
        with self.lock:
            self.out.write(line + '\n')

    def close(self) -> None:
        with self.lock:
            self.out.close()

    def serial_thread(self, port: int) -> None:
        deadline = time.monotonic() + 60
        sock = None
        while sock is None:
            try:
                sock = socket.create_connection(('127.0.0.1', port))
                sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            except OSError:
                sock = None
                if time.monotonic() > deadline or self.done.is_set():
                    self.write('# serial: no connection')
                    self.done.set()
                    return
                time.sleep(0.2)
        line = bytearray()
        try:
            while not self.done.is_set():
                data = sock.recv(4096)
                if not data:
                    break
                t = now_ms()
                for byte in data:
                    if byte == 0x0A:
                        text = line.decode('ascii', errors='replace').rstrip('\r')
                        line.clear()
                        self.write(f'L,{t:.2f},{text}')
                        if text.startswith('GFXBENCH'):
                            self.started.set()
                        elif text.startswith('SPOT '):
                            try:
                                dx, dy = (int(v) for v in text.split()[1:3])
                                self.offset = (dx, dy)
                            except ValueError:
                                pass
                        if text == 'DONE':
                            self.done.set()
                    else:
                        line.append(byte)
        except OSError:
            pass
        self.done.set()


# ---- X11 ---------------------------------------------------------------------

class X11:
    """Just enough Xlib, through ctypes, to find a window and read its pixels."""

    class XImage(ctypes.Structure):
        _fields_ = [('width', ctypes.c_int), ('height', ctypes.c_int), ('xoffset', ctypes.c_int),
                    ('format', ctypes.c_int), ('data', ctypes.c_void_p), ('byte_order', ctypes.c_int),
                    ('bitmap_unit', ctypes.c_int), ('bitmap_bit_order', ctypes.c_int),
                    ('bitmap_pad', ctypes.c_int), ('depth', ctypes.c_int), ('bytes_per_line', ctypes.c_int),
                    ('bits_per_pixel', ctypes.c_int), ('red_mask', ctypes.c_ulong),
                    ('green_mask', ctypes.c_ulong), ('blue_mask', ctypes.c_ulong), ('obdata', ctypes.c_void_p),
                    ('create_image', ctypes.c_void_p), ('destroy_image', ctypes.c_void_p)]

    class XWindowAttributes(ctypes.Structure):
        _fields_ = [('x', ctypes.c_int), ('y', ctypes.c_int), ('width', ctypes.c_int), ('height', ctypes.c_int),
                    ('border_width', ctypes.c_int), ('depth', ctypes.c_int), ('visual', ctypes.c_void_p),
                    ('root', ctypes.c_ulong), ('class_', ctypes.c_int), ('bit_gravity', ctypes.c_int),
                    ('win_gravity', ctypes.c_int), ('backing_store', ctypes.c_int),
                    ('backing_planes', ctypes.c_ulong), ('backing_pixel', ctypes.c_ulong),
                    ('save_under', ctypes.c_int), ('colormap', ctypes.c_ulong), ('map_installed', ctypes.c_int),
                    ('map_state', ctypes.c_int), ('all_event_masks', ctypes.c_long),
                    ('your_event_mask', ctypes.c_long), ('do_not_propagate_mask', ctypes.c_long),
                    ('override_redirect', ctypes.c_int), ('screen', ctypes.c_void_p)]

    class XClientMessageEvent(ctypes.Structure):
        _fields_ = [('type', ctypes.c_int), ('serial', ctypes.c_ulong), ('send_event', ctypes.c_int),
                    ('display', ctypes.c_void_p), ('window', ctypes.c_ulong), ('message_type', ctypes.c_ulong),
                    ('format', ctypes.c_int), ('data', ctypes.c_long * 5)]

    ERROR_HANDLER = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p)
    IS_VIEWABLE, Z_PIXMAP, ALL_PLANES = 2, 2, 0xFFFFFFFF

    def __init__(self):
        name = ctypes.util.find_library('X11')
        if not name or not os.environ.get('DISPLAY'):
            raise RuntimeError('X11 capture needs libX11 and a DISPLAY')
        x = self.lib = ctypes.CDLL(name)
        Window, Display = ctypes.c_ulong, ctypes.c_void_p
        x.XOpenDisplay.restype = Display
        x.XOpenDisplay.argtypes = [ctypes.c_char_p]
        x.XDefaultRootWindow.restype = Window
        x.XDefaultRootWindow.argtypes = [Display]
        x.XInternAtom.restype = ctypes.c_ulong
        x.XInternAtom.argtypes = [Display, ctypes.c_char_p, ctypes.c_int]
        x.XQueryTree.argtypes = [Display, Window, ctypes.POINTER(Window), ctypes.POINTER(Window),
                                 ctypes.POINTER(ctypes.POINTER(Window)), ctypes.POINTER(ctypes.c_uint)]
        x.XGetWindowProperty.argtypes = [Display, Window, ctypes.c_ulong, ctypes.c_long, ctypes.c_long,
                                         ctypes.c_int, ctypes.c_ulong, ctypes.POINTER(ctypes.c_ulong),
                                         ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_ulong),
                                         ctypes.POINTER(ctypes.c_ulong), ctypes.POINTER(ctypes.c_void_p)]
        x.XFree.argtypes = [ctypes.c_void_p]
        x.XGetWindowAttributes.argtypes = [Display, Window, ctypes.POINTER(self.XWindowAttributes)]
        x.XGetImage.restype = ctypes.POINTER(self.XImage)
        x.XGetImage.argtypes = [Display, Window, ctypes.c_int, ctypes.c_int, ctypes.c_uint, ctypes.c_uint,
                                ctypes.c_ulong, ctypes.c_int]
        x.XTranslateCoordinates.argtypes = [Display, Window, Window, ctypes.c_int, ctypes.c_int,
                                            ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int),
                                            ctypes.POINTER(Window)]
        x.XSendEvent.argtypes = [Display, Window, ctypes.c_int, ctypes.c_long, ctypes.c_void_p]
        x.XFlush.argtypes = [Display]
        x.XSync.argtypes = [Display, ctypes.c_int]
        x.XSetErrorHandler.argtypes = [self.ERROR_HANDLER]
        # Xlib's default handler exits the process on any error, such as
        # reading a window that has just gone; count errors instead.
        self.errors = 0

        def on_error(display, event):
            self.errors += 1
            return 0
        self._handler = self.ERROR_HANDLER(on_error)
        x.XSetErrorHandler(self._handler)
        self.display = x.XOpenDisplay(None)
        if not self.display:
            raise RuntimeError(f'cannot open X display {os.environ.get("DISPLAY")}')
        self.root = x.XDefaultRootWindow(self.display)
        self.pid_atom = x.XInternAtom(self.display, b'_NET_WM_PID', 0)
        self._destroy = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.POINTER(self.XImage))

    def children(self, window: int) -> list[int]:
        root, parent = ctypes.c_ulong(), ctypes.c_ulong()
        kids, count = ctypes.POINTER(ctypes.c_ulong)(), ctypes.c_uint()
        if not self.lib.XQueryTree(self.display, window, ctypes.byref(root), ctypes.byref(parent),
                                   ctypes.byref(kids), ctypes.byref(count)):
            return []
        result = [kids[i] for i in range(count.value)]
        if kids:
            self.lib.XFree(kids)
        return result

    def window_pid(self, window: int) -> int | None:
        kind, fmt = ctypes.c_ulong(), ctypes.c_int()
        count, after, data = ctypes.c_ulong(), ctypes.c_ulong(), ctypes.c_void_p()
        if self.lib.XGetWindowProperty(self.display, window, self.pid_atom, 0, 1, 0, 6, ctypes.byref(kind),
                                       ctypes.byref(fmt), ctypes.byref(count), ctypes.byref(after),
                                       ctypes.byref(data)) != 0 or not data.value:
            return None
        pid = ctypes.cast(data, ctypes.POINTER(ctypes.c_ulong))[0] if count.value else None
        self.lib.XFree(data)
        return pid

    def attributes(self, window: int):
        attributes = self.XWindowAttributes()
        if not self.lib.XGetWindowAttributes(self.display, window, ctypes.byref(attributes)):
            return None
        return attributes

    def windows_of(self, pid: int) -> list[tuple[int, int, int]]:
        """Viewable windows that carry _NET_WM_PID = pid, largest first: (window, width, height)."""
        found, stack = [], [self.root]
        while stack:
            window = stack.pop()
            if self.window_pid(window) == pid:
                attributes = self.attributes(window)
                if attributes and attributes.map_state == self.IS_VIEWABLE:
                    found.append((window, attributes.width, attributes.height))
            stack.extend(self.children(window))
        return sorted(found, key=lambda w: -w[1] * w[2])

    def grab(self, drawable: int, x: int, y: int, width: int, height: int):
        """BGRx pixels, width * 4 bytes a row, or None if the read failed."""
        errors = self.errors
        image = self.lib.XGetImage(self.display, drawable, x, y, width, height, self.ALL_PLANES, self.Z_PIXMAP)
        if not image or self.errors != errors:
            return None
        contents = image.contents
        try:
            if contents.bits_per_pixel != 32:
                return None
            stride = contents.bytes_per_line
            raw = ctypes.string_at(contents.data, stride * height)
            if stride == width * 4:
                return raw
            return b''.join(raw[row * stride:row * stride + width * 4] for row in range(height))
        finally:
            self._destroy(contents.destroy_image)(image)

    def to_root(self, window: int, x: int, y: int) -> tuple[int, int]:
        rx, ry, child = ctypes.c_int(), ctypes.c_int(), ctypes.c_ulong()
        self.lib.XTranslateCoordinates(self.display, window, self.root, x, y, ctypes.byref(rx),
                                       ctypes.byref(ry), ctypes.byref(child))
        return rx.value, ry.value

    def keep_above(self, window: int) -> None:
        """Ask the window manager to keep the window above the others (_NET_WM_STATE_ABOVE)."""
        event = self.XClientMessageEvent()
        event.type = 33                                       # ClientMessage
        event.send_event = 1
        event.display = self.display
        event.window = window
        event.message_type = self.lib.XInternAtom(self.display, b'_NET_WM_STATE', 0)
        event.format = 32
        event.data[0] = 1                                     # _NET_WM_STATE_ADD
        event.data[1] = self.lib.XInternAtom(self.display, b'_NET_WM_STATE_ABOVE', 0)
        event.data[3] = 1                                     # source: an application
        buffer = ctypes.create_string_buffer(192)             # sizeof(XEvent)
        ctypes.memmove(buffer, ctypes.byref(event), ctypes.sizeof(event))
        mask = (1 << 19) | (1 << 20)                          # SubstructureNotify | SubstructureRedirect
        self.lib.XSendEvent(self.display, self.root, 0, mask, buffer)
        self.lib.XFlush(self.display)


def top_level(x11: X11, pid: int):
    windows = x11.windows_of(pid)
    return windows[0] if windows else None


def capture_x11(probe: Probe, pid: int, timeout_s: float, on_screen: bool, interval_ms: float) -> None:
    x11 = X11()
    method = ('X11 root window (what the compositor shows)' if on_screen
              else "X11 read of QEMU's window (before the compositor)")
    if not probe.wait_for_gfxbench(timeout_s):
        return

    # Search QEMU's window for the marker once gfxbench is up.
    found = None
    raised = None
    search_until = time.monotonic() + 20
    while found is None and not probe.done.is_set() and time.monotonic() < search_until and in_time(timeout_s):
        window = top_level(x11, pid)
        if window:
            handle, width, height = window
            if on_screen:
                if raised != handle:
                    x11.keep_above(handle)
                    raised = handle
                    time.sleep(1)                       # let it come forward and repaint
                left, top = x11.to_root(handle, 0, 0)
                pixels = x11.grab(x11.root, left, top, width, height)
            else:
                pixels = x11.grab(handle, 0, 0, width, height)
            spot = find_marker(pixels, width, height) if pixels else None
            if spot:
                found = (handle, spot[0], spot[1]) if not on_screen else (x11.root, left + spot[0], top + spot[1])
        if found is None:
            time.sleep(0.25)
    if found is None:
        probe.write("# no QEMU window" if not top_level(x11, pid) else '# marker not found in the window')
        return
    drawable, mx, my = found
    probe.write(f'# marker at {"screen" if on_screen else "window"} {mx},{my}; capture by {method}')

    captures, failures, last = 0, 0, -1
    interval = interval_ms / 1000
    began = time.perf_counter()
    while not probe.done.is_set() and in_time(timeout_s):
        dx, dy = probe.offset
        pixels = x11.grab(drawable, mx + dx, my + dy, MARKER_W, MARKER_H)
        t = now_ms()
        captures += 1
        if pixels is None:
            failures += 1
            time.sleep(0.05)
            continue
        bits = decode_marker(pixels[MARKER_W * 4:MARKER_W * 8], pixels[MARKER_W * 24:MARKER_W * 28])
        if bits >= 0 and bits != last:
            last = bits
            workload, counter = marker_fields(bits)
            probe.write(f'V,{t:.2f},{workload},{counter}')
        if interval:
            time.sleep(interval)
    span = (time.perf_counter() - began) * 1000
    probe.write(f'# captures {captures} in {span:.0f} ms ({span / max(1, captures):.2f} ms each) '
                f'by {"x11-screen" if on_screen else "x11-window"}'
                + (f', {failures} failed' if failures else ''))


# ---- Mutter ScreenCast ---------------------------------------------------------

def capture_screencast(probe: Probe, timeout_s: float, monitor: str) -> None:
    try:
        import gi
        gi.require_version('Gst', '1.0')
        from gi.repository import Gio, GLib, Gst
    except (ImportError, ValueError) as error:
        probe.write(f'# screencast needs PyGObject and GStreamer: {error}')
        return
    Gst.init(None)
    if not Gst.ElementFactory.find('pipewiresrc'):
        probe.write('# screencast needs GStreamer\'s pipewiresrc (gstreamer1.0-pipewire)')
        return
    bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)

    def call(path, interface, method, parameters, reply=None):
        return bus.call_sync('org.gnome.Mutter.ScreenCast', path, interface, method, parameters,
                             GLib.VariantType(reply) if reply else None, Gio.DBusCallFlags.NONE, 10000, None)

    try:
        session = call('/org/gnome/Mutter/ScreenCast', 'org.gnome.Mutter.ScreenCast', 'CreateSession',
                       GLib.Variant('(a{sv})', ({},)), '(o)').unpack()[0]
        stream = call(session, 'org.gnome.Mutter.ScreenCast.Session', 'RecordMonitor',
                      GLib.Variant('(sa{sv})', (monitor, {'cursor-mode': GLib.Variant('u', 0)})), '(o)').unpack()[0]
    except GLib.Error as error:
        probe.write(f'# screencast: Mutter refused: {error.message}')
        return
    node = []
    bus.signal_subscribe(None, 'org.gnome.Mutter.ScreenCast.Stream', 'PipeWireStreamAdded', stream, None,
                         Gio.DBusSignalFlags.NONE, lambda *args: node.append(args[5].unpack()[0]))
    call(session, 'org.gnome.Mutter.ScreenCast.Session', 'Start', None)
    context = GLib.MainContext.default()
    deadline = time.monotonic() + 10
    while not node and time.monotonic() < deadline:
        context.iteration(False)
        time.sleep(0.01)
    if not node:
        probe.write('# screencast: no PipeWire stream from Mutter')
        return

    pipeline = Gst.parse_launch(
        f'pipewiresrc path={node[0]} always-copy=true ! videoconvert ! video/x-raw,format=BGRx ! '
        'appsink name=sink emit-signals=true sync=false max-buffers=8 drop=false')
    sink = pipeline.get_by_name('sink')
    state = {'sample': None, 'spot': None, 'stride': 0, 'frames': 0, 'last': -1}

    def on_sample(appsink):
        sample = appsink.emit('pull-sample')
        t = now_ms()
        state['frames'] += 1
        spot = state['spot']
        if spot is None:
            state['sample'] = sample                     # for the search in the main thread
            return Gst.FlowReturn.OK
        mx, my = spot[0] + probe.offset[0], spot[1] + probe.offset[1]
        buffer, stride = sample.get_buffer(), state['stride']
        if (my + 7) * stride > buffer.get_size():
            return Gst.FlowReturn.OK
        row1 = buffer.extract_dup((my + 1) * stride + mx * 4, MARKER_W * 4)
        row6 = buffer.extract_dup((my + 6) * stride + mx * 4, MARKER_W * 4)
        bits = decode_marker(row1, row6)
        if bits >= 0 and bits != state['last']:
            state['last'] = bits
            workload, counter = marker_fields(bits)
            probe.write(f'V,{t:.2f},{workload},{counter}')
        return Gst.FlowReturn.OK

    sink.connect('new-sample', on_sample)
    pipeline.set_state(Gst.State.PLAYING)
    try:
        if not probe.wait_for_gfxbench(timeout_s):
            return
        search_until = time.monotonic() + 20
        while (state['spot'] is None and not probe.done.is_set() and time.monotonic() < search_until
               and in_time(timeout_s)):
            sample = state['sample']
            if sample is not None:
                structure = sample.get_caps().get_structure(0)
                width, height = structure.get_value('width'), structure.get_value('height')
                buffer = sample.get_buffer()
                stride = buffer.get_size() // height
                spot = find_marker(buffer.extract_dup(0, buffer.get_size()), width, height, stride)
                if spot:
                    state['stride'] = stride
                    state['spot'] = spot
                    break
            time.sleep(0.25)
        if state['spot'] is None:
            probe.write('# marker not found on the screen')
            return
        probe.write(f'# marker at screen {state["spot"][0]},{state["spot"][1]}; '
                    f'capture by Mutter ScreenCast of monitor {monitor or "(primary)"}')
        frames_before = state['frames']
        began = time.perf_counter()
        while not probe.done.is_set() and in_time(timeout_s):
            time.sleep(0.05)
        span = (time.perf_counter() - began) * 1000
        frames = state['frames'] - frames_before
        probe.write(f'# captures {frames} in {span:.0f} ms ({span / max(1, frames):.2f} ms each) by screencast')
    finally:
        pipeline.set_state(Gst.State.NULL)
        try:
            call(session, 'org.gnome.Mutter.ScreenCast.Session', 'Stop', None)
        except GLib.Error:
            pass


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    parser.add_argument('--pid', type=int, required=True, help="QEMU's process id")
    parser.add_argument('--serial-port', type=int, required=True)
    parser.add_argument('--out', required=True)
    parser.add_argument('--timeout', type=float, required=True, help='seconds')
    parser.add_argument('--capture', choices=('window', 'screen', 'screencast'), default='window')
    parser.add_argument('--interval-ms', type=float, default=0.5, help='X11 polling interval')
    parser.add_argument('--monitor', default='', help='screencast: connector, such as HDMI-1 (default: primary)')
    args = parser.parse_args()

    probe = Probe(args.out)
    # Wall-clock time (Unix milliseconds) at 0 on this file's clock, to line
    # events up with QEMU's own trace (-msg timestamp=on).
    probe.write(f'# clock {(time.time() * 1000) - now_ms():.3f}')
    serial = threading.Thread(target=probe.serial_thread, args=(args.serial_port,), daemon=True)
    serial.start()
    try:
        if args.capture == 'screencast':
            capture_screencast(probe, args.timeout, args.monitor)
        else:
            capture_x11(probe, args.pid, args.timeout, args.capture == 'screen', args.interval_ms)
    except RuntimeError as error:
        probe.write(f'# capture failed: {error}')
    # Capture returns at the guest's DONE or the timeout, or at once if it
    # could not find the marker; latency.py then stops the guest, as it did
    # with the Windows probe.
    probe.done.set()
    probe.close()
    return 0


if __name__ == '__main__':
    sys.exit(main())
