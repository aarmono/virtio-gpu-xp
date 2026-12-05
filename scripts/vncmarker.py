#!/usr/bin/env python3
"""A minimal VNC client that watches the marker tools/gfxbench draws.

The Linux counterpart of scripts/vncmarker.cs. It logs each new frame
number the host's display receives; scripts/bench.py runs it in its own
process next to QEMU's VNC server:

    python3 scripts/vncmarker.py 127.0.0.1 5901 out.csv

Output: one CSV line per new marker, "ms,id,counter", where ms counts from
the connection. Lines starting with '#' are notes. The client exits when
QEMU closes the connection.

It asks for raw 32bpp pixels only, keeps just the marker's 128x8 pixels,
and decodes them after each complete update. A strip that is not all clean
black and white, or fails the check byte, is a torn read and is dropped.
"""

from __future__ import annotations

import socket
import struct
import sys
import time

from testlib import MARKER_H, MARKER_W, decode_marker, marker_fields

# Where gfxbench draws the marker on the guest screen.
MARKER_X, MARKER_Y = 16, 12


class Connection:
    def __init__(self, sock: socket.socket):
        self.sock = sock
        self.buffer = bytearray(1 << 20)
        self.view = memoryview(self.buffer)
        self.start = self.end = 0

    def _fill(self, count: int) -> None:
        if self.end - self.start >= count:
            return
        if self.start:
            remaining = self.end - self.start
            self.buffer[:remaining] = self.buffer[self.start:self.end]
            self.start, self.end = 0, remaining
        if count > len(self.buffer):
            self.buffer.extend(bytes(count - len(self.buffer)))
            self.view = memoryview(self.buffer)
        while self.end - self.start < count:
            n = self.sock.recv_into(self.view[self.end:])
            if n == 0:
                raise EOFError
            self.end += n

    def read(self, count: int) -> bytes:
        self._fill(count)
        data = bytes(self.view[self.start:self.start + count])
        self.start += count
        return data

    def skip(self, count: int) -> None:
        while count:
            step = min(count, len(self.buffer))
            self._fill(step)
            self.start += step
            count -= step

    def send(self, data: bytes) -> None:
        self.sock.sendall(data)


def connect(host: str, port: int, timeout_s: float) -> socket.socket:
    deadline = time.monotonic() + timeout_s
    while True:
        try:
            sock = socket.create_connection((host, port))
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
            return sock
        except OSError:
            if time.monotonic() > deadline:
                raise
            time.sleep(0.5)


def request_update(conn: Connection, incremental: bool, width: int, height: int) -> None:
    conn.send(struct.pack('>BBHHHH', 3, 1 if incremental else 0, 0, 0, width, height))


def watch(host: str, port: int, out) -> None:
    conn = Connection(connect(host, port, 60))
    clock = time.monotonic()

    # Handshake: RFB 3.8, no authentication, shared session.
    version = conn.read(12)
    if not version.startswith(b'RFB '):
        raise OSError(f'not a VNC server: {version!r}')
    conn.send(b'RFB 003.008\n')
    count = conn.read(1)[0]
    if count == 0:
        raise OSError('server refused the connection')
    if 1 not in conn.read(count):
        raise OSError('server needs authentication')
    conn.send(b'\x01')
    if struct.unpack('>I', conn.read(4))[0] != 0:
        raise OSError('security handshake failed')
    conn.send(b'\x01')

    width, height = struct.unpack('>HH', conn.read(4))
    conn.read(16)                                     # the server's pixel format
    conn.read(struct.unpack('>I', conn.read(4))[0])   # desktop name

    # 32bpp little-endian xRGB (BGRx in memory), then raw pixels plus desktop-size changes.
    conn.send(struct.pack('>BxxxBBBBHHHBBBxxx', 0, 32, 24, 0, 1, 255, 255, 255, 16, 8, 0))
    conn.send(struct.pack('>BxHii', 2, 2, 0, -223))
    request_update(conn, False, width, height)
    out.write(f'# connected {width}x{height}\n')
    out.flush()

    rows = [bytearray(MARKER_W * 4) for _ in range(MARKER_H)]
    last = -1
    updates = 0
    while True:
        kind = conn.read(1)[0]
        if kind == 0:
            (rects,) = struct.unpack('>xH', conn.read(3))
            for _ in range(rects):
                x, y, w, h, encoding = struct.unpack('>HHHHi', conn.read(12))
                if encoding == -223:
                    width, height = w, h
                    out.write(f'# {int((time.monotonic() - clock) * 1000)},resize,{w}x{h}\n')
                    continue
                if encoding != 0:
                    raise OSError(f'unexpected encoding {encoding}')
                left, right = max(x, MARKER_X), min(x + w, MARKER_X + MARKER_W)
                for line in range(h):
                    my = y + line - MARKER_Y
                    if 0 <= my < MARKER_H and left < right:
                        data = conn.read(w * 4)
                        rows[my][(left - MARKER_X) * 4:(right - MARKER_X) * 4] = data[(left - x) * 4:(right - x) * 4]
                    else:
                        conn.skip(w * 4)
            updates += 1
            bits = decode_marker(rows[1], rows[6])
            if bits >= 0 and bits != last:
                last = bits
                workload, counter = marker_fields(bits)
                out.write(f'{int((time.monotonic() - clock) * 1000)},{workload},{counter}\n')
            request_update(conn, True, width, height)
        elif kind == 1:
            colours = struct.unpack('>xHH', conn.read(5))[1]
            conn.read(colours * 6)
        elif kind == 2:
            pass                                      # bell
        elif kind == 3:
            conn.read(struct.unpack('>xxxI', conn.read(7))[0])
        else:
            raise OSError(f'unexpected server message {kind}')
        if updates % 64 == 0:
            out.flush()


def run(host: str, port: int, out_path: str) -> None:
    with open(out_path, 'w', encoding='ascii') as out:
        try:
            watch(host, port, out)
        except EOFError:
            out.write('# connection closed\n')
        except OSError as error:
            out.write(f'# connection ended: {error}\n')


if __name__ == '__main__':
    if len(sys.argv) != 4:
        sys.exit('usage: vncmarker.py HOST PORT OUT.csv')
    run(sys.argv[1], int(sys.argv[2]), sys.argv[3])
