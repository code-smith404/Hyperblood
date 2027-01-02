#!/usr/bin/env python3
"""Drive the native Blood Wayland server with a hand-written client.

This speaks the wire protocol directly, so it proves the server end to end
without libwayland on either side: connect, walk the registry, bind
wl_compositor, create a surface, commit it, round-trip a sync, pass a shared
memory descriptor over SCM_RIGHTS, create/resize/destroy a wl_shm pool and a
wl_buffer, and serve two clients at once. One client draws pixels into a
2x2 shm buffer, commits it with a frame callback and reads back both the
wl_buffer.release / wl_callback.done events and the PPM snapshot the server
writes, so the software path is checked pixel for pixel. Protocol errors (a
request naming a destroyed object, a buffer outside its pool, a pool without
a descriptor) must drop the offending client without disturbing the others.

    python3 test/protocol_smoke.py            # uses ./display
    python3 test/protocol_smoke.py PATH       # uses another server binary
"""

import array
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time

HEADER = struct.Struct("<IHH")
SCM_RIGHTS = 1
SOL_SOCKET = 1


def pack_msg(obj, opcode, body=b""):
    return HEADER.pack(obj, opcode, 8 + len(body)) + body


def pack_string(text):
    raw = text.encode() + b"\0"
    pad = (-len(raw)) % 4
    return struct.pack("<I", len(raw)) + raw + b"\0" * pad


def read_exact(sock, n):
    chunks = []
    while n:
        chunk = sock.recv(n)
        if not chunk:
            raise EOFError("server closed the connection")
        chunks.append(chunk)
        n -= len(chunk)
    return b"".join(chunks)


# Bytes a recv returned past the end of the message being decoded, per socket.
_STREAM = {}


def read_msg_fd(sock):
    """Read one message and the descriptors that arrived with it.

    recvmsg is needed because wl_keyboard.keymap passes its memfd as
    SCM_RIGHTS ancillary data alongside the event body."""
    key = sock.fileno()
    buf, fds = _STREAM.get(key, (b"", []))
    while True:
        if len(buf) >= 8:
            obj, opcode, size = HEADER.unpack(buf[:8])
            if len(buf) >= size:
                body = buf[8:size]
                _STREAM[key] = (buf[size:], [])
                return obj, opcode, body, fds
        data, ancdata, _flags, _addr = sock.recvmsg(65536, socket.CMSG_SPACE(16 * 4))
        if not data:
            raise EOFError("server closed the connection")
        for level, kind, cdata in ancdata:
            if level == SOL_SOCKET and kind == SCM_RIGHTS:
                fds.extend(array.array("i", cdata))
        buf += data


def read_msg(sock):
    key = sock.fileno()
    buf = _STREAM.get(key, (b"", []))[0]
    while True:
        if len(buf) >= 8:
            obj, opcode, size = HEADER.unpack(buf[:8])
            if len(buf) >= size:
                body = buf[8:size]
                _STREAM[key] = (buf[size:], [])
                return obj, opcode, body
        data = sock.recv(65536)
        if not data:
            raise EOFError("server closed the connection")
        buf += data


def parse_global(body):
    name = struct.unpack_from("<I", body, 0)[0]
    length = struct.unpack_from("<I", body, 4)[0]
    interface = body[8:8 + length - 1].decode()
    offset = 8 + ((length + 3) // 4) * 4
    version = struct.unpack_from("<I", body, offset)[0]
    return name, interface, version


def send_with_fd(sock, data, fd):
    fds = array.array("i", [fd])
    sock.sendmsg([data], [(SOL_SOCKET, SCM_RIGHTS, fds)])


def wait_for_socket(path, deadline=5.0):
    end = time.time() + deadline
    while time.time() < end:
        if os.path.exists(path):
            return True
        time.sleep(0.02)
    return False


def connect(path):
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.settimeout(5.0)
    sock.connect(path)
    # File descriptors are reused: a fresh socket must not inherit buffered
    # bytes left behind by an earlier socket that had the same fd number.
    _STREAM.pop(sock.fileno(), None)
    return sock


def sync(sock, new_id, failures, label):
    """Round-trip wl_display.sync and require the matching done event."""
    sock.sendall(pack_msg(1, 0, struct.pack("<I", new_id)))
    obj, opcode, body = read_msg(sock)
    if (obj, opcode) != (new_id, 0):
        failures.append(f"{label}: sync replied {obj}.{opcode}, expected {new_id}.0")
        return False
    serial = struct.unpack_from("<I", body, 0)[0]
    if serial != new_id:
        failures.append(f"{label}: done serial {serial} != {new_id}")
        return False
    return True


def expect_dropped(sock, failures, label):
    try:
        obj, opcode, _ = read_msg(sock)
        failures.append(f"{label}: server answered {obj}.{opcode} instead of dropping")
    except (EOFError, ConnectionResetError, socket.timeout):
        pass


def bind_registry(sock, failures, label):
    sock.sendall(pack_msg(1, 1, struct.pack("<I", 2)))
    globals_seen = {}
    for _ in range(6):
        obj, opcode, body = read_msg(sock)
        if obj != 2 or opcode != 0:
            failures.append(f"{label}: unexpected event {obj}.{opcode} on the registry")
            break
        name, interface, version = parse_global(body)
        globals_seen[interface] = (name, version)
    expected = {"wl_compositor": (1, 4), "wl_shm": (2, 1),
                "wl_seat": (3, 7), "wl_output": (4, 3),
                "xdg_wm_base": (5, 6), "zwlr_layer_shell_v1": (6, 4)}
    if globals_seen != expected:
        failures.append(f"{label}: globals {globals_seen} != {expected}")
    return globals_seen


def bind(sock, name, interface, version, new_id):
    body = struct.pack("<I", name) + pack_string(interface)
    body += struct.pack("<I", version) + struct.pack("<I", new_id)
    sock.sendall(pack_msg(2, 0, body))


def bind_shm(sock, name, new_id, failures, label):
    """Bind wl_shm and consume the two wl_shm.format events it answers with."""
    bind(sock, name, "wl_shm", 1, new_id)
    formats = []
    for _ in range(2):
        obj, opcode, body = read_msg(sock)
        if (obj, opcode) != (new_id, 0):
            failures.append(f"{label}: event {obj}.{opcode} where wl_shm.format was due")
            return
        formats.append(struct.unpack_from("<I", body, 0)[0])
    if formats != [0, 1]:
        failures.append(f"{label}: wl_shm formats {formats} != [0, 1] (ARGB8888, XRGB8888)")


def make_pool(size):
    fd = os.memfd_create("hyperblood-shm")
    os.ftruncate(fd, size)
    return fd


def zero_gap_config(runtime):
    """Write a config with no gaps and no binds so geometry stays exact."""
    path = os.path.join(runtime, "zero.conf")
    with open(path, "w") as fh:
        fh.write("gaps = 0\n")
    return path


def run_primary(path, failures):
    sock = connect(path)
    try:
        bind_registry(sock, failures, "client A")

        # wl_registry.bind(1, "wl_compositor", 4, new_id=3)
        bind(sock, 1, "wl_compositor", 4, 3)

        # wl_compositor.create_surface(new_id=4), then commit it
        sock.sendall(pack_msg(3, 0, struct.pack("<I", 4)))
        sock.sendall(pack_msg(4, 6))

        # wl_display.sync(new_id=5) must answer with wl_callback.done
        sync(sock, 5, failures, "client A")

        # Destroying a surface frees its id without dropping the connection.
        sock.sendall(pack_msg(4, 0))
        sync(sock, 6, failures, "client A after destroy")

        # Bind wl_shm, pass a 4096-byte descriptor, and build a buffer in it.
        bind_shm(sock, 2, 7, failures, "client A")
        fd = make_pool(4096)
        try:
            pool = struct.pack("<I", 8) + struct.pack("<i", fd) + struct.pack("<i", 4096)
            send_with_fd(sock, pack_msg(7, 0, pool), fd)
        finally:
            os.close(fd)

        # wl_shm_pool.create_buffer(new_id=9, 0, 16, 16, 64, ARGB8888)
        create = struct.pack("<IiiiiI", 9, 0, 16, 16, 64, 0)
        sock.sendall(pack_msg(8, 0, create))
        sync(sock, 10, failures, "client A after create_buffer")

        # wl_shm_pool.resize(8192) keeps the pool alive for the next buffer.
        sock.sendall(pack_msg(8, 2, struct.pack("<i", 8192)))
        sync(sock, 11, failures, "client A after resize")

        # wl_buffer.destroy then wl_shm_pool.destroy both free their ids.
        sock.sendall(pack_msg(9, 0))
        sock.sendall(pack_msg(8, 1))
        sync(sock, 12, failures, "client A after shm destroy")

        # A request naming a destroyed object is a protocol error, so the server
        # must drop the client rather than answer.
        sock.sendall(pack_msg(4, 6))
        expect_dropped(sock, failures, "destroyed surface")
    finally:
        sock.close()


def run_concurrent(path, failures):
    """Two clients on one server: both stay served while the other waits."""
    a = connect(path)
    b = connect(path)
    try:
        bind_registry(a, failures, "client A2")
        sync(a, 30, failures, "client A2")

        # B binds and walks its registry while A sits idle on the same loop.
        bind_registry(b, failures, "client B")
        sync(b, 31, failures, "client B")

        # A is still served after B's traffic.
        sync(a, 32, failures, "client A2 after B")

        # B passes a descriptor and makes a pool and a buffer on its own ids.
        bind_shm(b, 2, 33, failures, "client B")
        fd = make_pool(1024)
        try:
            pool = struct.pack("<I", 34) + struct.pack("<i", fd) + struct.pack("<i", 1024)
            send_with_fd(b, pack_msg(33, 0, pool), fd)
        finally:
            os.close(fd)
        b.sendall(pack_msg(34, 0, struct.pack("<IiiiiI", 35, 0, 8, 8, 32, 1)))
        sync(b, 36, failures, "client B after XRGB8888 buffer")
        sync(a, 37, failures, "client A2 after B shm")

        # An fd-less create_pool is a protocol error on a fresh client.
        c = connect(path)
        try:
            bind_registry(c, failures, "client C")
            bind_shm(c, 2, 40, failures, "client C")
            c.sendall(pack_msg(40, 0, struct.pack("<Iii", 41, 0, 64)))
            expect_dropped(c, failures, "fd-less create_pool")
        finally:
            c.close()

        # A buffer larger than its pool is refused on a fresh client.
        d = connect(path)
        try:
            bind_registry(d, failures, "client D")
            bind_shm(d, 2, 42, failures, "client D")
            fd = make_pool(128)
            try:
                pool = struct.pack("<I", 43) + struct.pack("<i", fd) + struct.pack("<i", 128)
                send_with_fd(d, pack_msg(42, 0, pool), fd)
            finally:
                os.close(fd)
            # offset 0, 8x8 at stride 32 needs 256 bytes in a 128-byte pool.
            d.sendall(pack_msg(43, 0, struct.pack("<IiiiiI", 44, 0, 8, 8, 32, 0)))
            expect_dropped(d, failures, "oversized buffer")
        finally:
            d.close()

        # The surviving clients are still answered after both drops.
        sync(a, 38, failures, "client A2 after C and D dropped")
        sync(b, 39, failures, "client B after C and D dropped")
    finally:
        a.close()
        b.close()


def parse_ppm(path):
    with open(path, "rb") as handle:
        data = handle.read()
    magic, dims, maxval, pixels = data.split(b"\n", 3)
    if magic != b"P6" or maxval != b"255":
        raise ValueError("not a binary P6 PPM with maxval 255")
    width, height = (int(v) for v in dims.split())
    if len(pixels) != width * height * 3:
        raise ValueError(f"pixel payload {len(pixels)} != {width * height * 3}")
    return width, height, pixels


def pixel_at(pixels, width, x, y):
    at = (y * width + x) * 3
    return tuple(pixels[at:at + 3])


def run_render(path, snapshot, failures):
    """Commit a 2x2 shm buffer and check release, frame done and the pixels."""
    sock = connect(path)
    try:
        bind_registry(sock, failures, "client R")
        bind(sock, 1, "wl_compositor", 4, 3)
        sock.sendall(pack_msg(3, 0, struct.pack("<I", 4)))  # surface 4
        bind_shm(sock, 2, 5, failures, "client R")

        # 2x2 ARGB8888 pixels, stride 8:
        #   (0,0) #102030   (1,0) #00ff00
        #   (0,1) #ff0000   (1,1) #ffffff
        fd = make_pool(1024)
        try:
            rows = [
                bytes([0x30, 0x20, 0x10, 0xFF, 0x00, 0xFF, 0x00, 0xFF]),
                bytes([0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF]),
            ]
            os.pwrite(fd, b"".join(rows), 0)
            pool = struct.pack("<I", 6) + struct.pack("<i", fd) + struct.pack("<i", 1024)
            send_with_fd(sock, pack_msg(5, 0, pool), fd)
        finally:
            os.close(fd)

        # wl_shm_pool.create_buffer(7, offset 0, 2x2, stride 8, ARGB8888)
        sock.sendall(pack_msg(6, 0, struct.pack("<IiiiiI", 7, 0, 2, 2, 8, 0)))
        # wl_surface.attach(buffer 7, 0, 0), frame callback 8, damage, commit
        sock.sendall(pack_msg(4, 1, struct.pack("<Iii", 7, 0, 0)))
        sock.sendall(pack_msg(4, 3, struct.pack("<I", 8)))
        sock.sendall(pack_msg(4, 2, struct.pack("<iiii", 0, 0, 2, 2)))
        sock.sendall(pack_msg(4, 6))

        obj, opcode, _ = read_msg(sock)
        if (obj, opcode) != (7, 0):
            failures.append(f"render: first event {obj}.{opcode}, expected wl_buffer.release on 7")
        obj, opcode, body = read_msg(sock)
        if (obj, opcode) != (8, 0) or len(body) != 4:
            failures.append(f"render: second event {obj}.{opcode} (body {len(body)}), expected wl_callback.done on 8")

        sync(sock, 9, failures, "client R after commit")

        try:
            width, height, pixels = parse_ppm(snapshot)
        except (OSError, ValueError) as err:
            failures.append(f"render: cannot read snapshot: {err}")
            return
        if (width, height) != (1280, 720):
            failures.append(f"render: snapshot is {width}x{height}, expected 1280x720")
            return
        expected = {
            (0, 0): (0x10, 0x20, 0x30),
            (1, 0): (0x00, 0xFF, 0x00),
            (0, 1): (0xFF, 0x00, 0x00),
            (1, 1): (0xFF, 0xFF, 0xFF),
        }
        for (x, y), want in expected.items():
            got = pixel_at(pixels, width, x, y)
            if got != want:
                failures.append(f"render: pixel ({x},{y}) is {got}, expected {want}")
        for (x, y) in [(2, 0), (0, 2), (1279, 719)]:
            got = pixel_at(pixels, width, x, y)
            if got != (10, 10, 13):
                failures.append(f"render: backdrop ({x},{y}) is {got}, expected (10, 10, 13)")

        # A clipped attach: the same buffer at (-1, -1) draws only its
        # bottom-right white pixel at (0, 0); pixels it does not cover keep
        # what was composited before.
        sock.sendall(pack_msg(4, 1, struct.pack("<Iii", 7, -1, -1)))
        sock.sendall(pack_msg(4, 6))
        obj, opcode, _ = read_msg(sock)
        if (obj, opcode) != (7, 0):
            failures.append(f"render: clipped commit answered {obj}.{opcode}, expected release on 7")
        sync(sock, 10, failures, "client R after clipped commit")
        try:
            width, height, pixels = parse_ppm(snapshot)
            got = pixel_at(pixels, width, 0, 0)
            if got != (0xFF, 0xFF, 0xFF):
                failures.append(f"render: clipped pixel (0,0) is {got}, expected white")
            got = pixel_at(pixels, width, 2, 1)
            if got != (10, 10, 13):
                failures.append(f"render: pixel (2,1) after clip is {got}, expected backdrop")
        except (OSError, ValueError) as err:
            failures.append(f"render: cannot read clipped snapshot: {err}")
    finally:
        sock.close()


def read_string_at(body, offset):
    length = struct.unpack_from("<I", body, offset)[0]
    text = body[offset + 4:offset + 4 + length - 1].decode()
    return text, offset + 4 + ((length + 3) // 4) * 4


def run_shell(path, snapshot, failures):
    """wl_output, wl_seat, xdg_shell toplevels and a layer-shell bar."""
    sock = connect(path)
    try:
        bind_registry(sock, failures, "client S")

        # wl_output 3: geometry, mode, scale, done.
        bind(sock, 4, "wl_output", 3, 20)
        ops = []
        for _ in range(4):
            obj, opcode, body = read_msg(sock)
            if obj != 20:
                failures.append(f"shell: output event on {obj}, expected 20")
                break
            ops.append(opcode)
            if opcode == 0:
                make, at = read_string_at(body, 20)
                model, _ = read_string_at(body, at)
                if (make, model) != ("HyperBlood", "native"):
                    failures.append(f"shell: output make/model {make}/{model}")
            elif opcode == 1:
                flags, w, h, refresh = struct.unpack_from("<IIII", body, 0)
                if (flags, w, h, refresh) != (3, 1280, 720, 60000):
                    failures.append(f"shell: output mode {(flags, w, h, refresh)}")
        if ops != [0, 1, 3, 2]:
            failures.append(f"shell: output event order {ops} != [0, 1, 3, 2]")

        # wl_seat 7: capabilities (pointer | keyboard), name.
        bind(sock, 3, "wl_seat", 7, 21)
        obj, opcode, body = read_msg(sock)
        if (obj, opcode) != (21, 0) or struct.unpack_from("<I", body, 0)[0] != 3:
            failures.append(f"shell: seat capabilities event {obj}.{opcode}")
        obj, opcode, body = read_msg(sock)
        if (obj, opcode) != (21, 1):
            failures.append(f"shell: seat name event {obj}.{opcode}")
        else:
            name, _ = read_string_at(body, 0)
            if name != "seat0":
                failures.append(f"shell: seat name {name!r} != 'seat0'")

        bind(sock, 1, "wl_compositor", 4, 3)
        bind(sock, 5, "xdg_wm_base", 6, 22)
        bind_shm(sock, 2, 26, failures, "client S")

        # One memfd holding three 4x4 ARGB8888 buffers at stride 16.
        fd = make_pool(1024)
        try:
            def block(rgb):
                px = bytes([rgb[2], rgb[1], rgb[0], 0xFF])
                return px * 4 * 4
            data = block((0x11, 0x22, 0x33)) + block((0x00, 0x00, 0xFF)) + block((0x00, 0xFF, 0x00))
            os.pwrite(fd, data, 0)
            pool = struct.pack("<I", 27) + struct.pack("<i", fd) + struct.pack("<i", 1024)
            send_with_fd(sock, pack_msg(26, 0, pool), fd)
        finally:
            os.close(fd)
        for bid, offset in [(28, 0), (29, 64), (30, 128)]:
            sock.sendall(pack_msg(27, 0, struct.pack("<IiiiiI", bid, offset, 4, 4, 16, 0)))

        # First toplevel: full-width column 0 of 1.
        sock.sendall(pack_msg(3, 0, struct.pack("<I", 40)))
        sock.sendall(pack_msg(22, 2, struct.pack("<II", 41, 40)))
        sock.sendall(pack_msg(41, 1, struct.pack("<I", 42)))
        obj, opcode, body = read_msg(sock)
        if (obj, opcode) != (42, 0):
            failures.append(f"shell: expected toplevel configure on 42, got {obj}.{opcode}")
            return
        w, h, n = struct.unpack_from("<III", body, 0)
        states = struct.unpack_from(f"<{n}I", body, 12)
        if (w, h) != (1280, 720) or states != (5, 6, 7, 8):
            failures.append(f"shell: first toplevel configure {(w, h, states)}")
        obj, opcode, body = read_msg(sock)
        if (obj, opcode) != (41, 0):
            failures.append(f"shell: expected xdg_surface configure on 41, got {obj}.{opcode}")
            return
        serial = struct.unpack_from("<I", body, 0)[0]
        sock.sendall(pack_msg(41, 4, struct.pack("<I", serial)))
        sock.sendall(pack_msg(42, 2, pack_string("term")))
        sock.sendall(pack_msg(42, 3, pack_string("foot")))
        sock.sendall(pack_msg(40, 1, struct.pack("<Iii", 28, 0, 0)))
        sock.sendall(pack_msg(40, 6))
        obj, opcode, _ = read_msg(sock)
        if (obj, opcode) != (28, 0):
            failures.append(f"shell: first toplevel release {obj}.{opcode} != 28.0")
        sync(sock, 43, failures, "shell after first toplevel")

        try:
            width, height, pixels = parse_ppm(snapshot)
            got = pixel_at(pixels, width, 3, 3)
            if got != (0x11, 0x22, 0x33):
                failures.append(f"shell: toplevel pixel (3,3) is {got}, expected (17, 34, 51)")
            got = pixel_at(pixels, width, 100, 100)
            if got != (10, 10, 13):
                failures.append(f"shell: untouched pixel (100,100) is {got}")
        except (OSError, ValueError) as err:
            failures.append(f"shell: cannot read snapshot after toplevel: {err}")

        # Read xdg_toplevel.configure + xdg_surface.configure for one window,
        # check the requested size and ack the serial on its surface.
        def read_configure(toplevel_id, xdg_id, want, label):
            obj, opcode, body = read_msg(sock)
            if (obj, opcode) != (toplevel_id, 0):
                failures.append(f"shell: {label}: expected toplevel configure on {toplevel_id}, got {obj}.{opcode}")
                return False
            w, h, n = struct.unpack_from("<III", body, 0)
            states = struct.unpack_from(f"<{n}I", body, 12)
            if (w, h) != want or states != (5, 6, 7, 8):
                failures.append(f"shell: {label}: configure {(w, h, states)} != {want}")
            obj, opcode, body = read_msg(sock)
            if (obj, opcode) != (xdg_id, 0):
                failures.append(f"shell: {label}: expected xdg_surface configure on {xdg_id}, got {obj}.{opcode}")
                return False
            serial = struct.unpack_from("<I", body, 0)[0]
            sock.sendall(pack_msg(xdg_id, 4, struct.pack("<I", serial)))
            return True

        # Second toplevel: both windows become 640 wide. The tiler walks the
        # strip in creation order, so the first window is re-configured to
        # column 0 of 2 and the new one follows in column 1: four events
        # arrive: 42 configure, 41 configure, 52 configure, 51 configure.
        sock.sendall(pack_msg(3, 0, struct.pack("<I", 50)))
        sock.sendall(pack_msg(22, 2, struct.pack("<II", 51, 50)))
        sock.sendall(pack_msg(51, 1, struct.pack("<I", 52)))
        if not read_configure(42, 41, (640, 720), "first toplevel re-tiled"):
            return
        if not read_configure(52, 51, (640, 720), "second toplevel"):
            return
        sock.sendall(pack_msg(50, 1, struct.pack("<Iii", 29, 0, 0)))
        sock.sendall(pack_msg(50, 6))
        obj, opcode, _ = read_msg(sock)
        if (obj, opcode) != (29, 0):
            failures.append(f"shell: second toplevel release {obj}.{opcode} != 29.0")
        sync(sock, 53, failures, "shell after second toplevel")

        try:
            width, height, pixels = parse_ppm(snapshot)
            got = pixel_at(pixels, width, 641, 1)
            if got != (0x00, 0x00, 0xFF):
                failures.append(f"shell: second column pixel (641,1) is {got}, expected blue")
            got = pixel_at(pixels, width, 3, 3)
            if got != (0x11, 0x22, 0x33):
                failures.append(f"shell: first column pixel (3,3) is {got}, expected (17, 34, 51)")
            got = pixel_at(pixels, width, 700, 100)
            if got != (10, 10, 13):
                failures.append(f"shell: pixel (700,100) is {got}, expected backdrop")
        except (OSError, ValueError) as err:
            failures.append(f"shell: cannot read snapshot after second toplevel: {err}")

        # Layer-shell top bar: anchored left/right/top, requested 1280x32.
        bind(sock, 6, "zwlr_layer_shell_v1", 4, 33)
        sock.sendall(pack_msg(3, 0, struct.pack("<I", 60)))
        body = struct.pack("<IIII", 61, 60, 0, 2) + pack_string("bar")
        sock.sendall(pack_msg(33, 0, body))
        sock.sendall(pack_msg(61, 0, struct.pack("<II", 0, 32)))
        sock.sendall(pack_msg(61, 1, struct.pack("<I", 13)))
        sock.sendall(pack_msg(61, 3, struct.pack("<iiii", 0, 0, 0, 0)))
        sock.sendall(pack_msg(60, 6))
        obj, opcode, body = read_msg(sock)
        if (obj, opcode) != (61, 0):
            failures.append(f"shell: expected layer configure on 61, got {obj}.{opcode}")
            return
        serial, cw, ch = struct.unpack_from("<III", body, 0)
        if (cw, ch) != (1280, 32):
            failures.append(f"shell: layer configure size {(cw, ch)} != (1280, 32)")
        sock.sendall(pack_msg(61, 6, struct.pack("<I", serial)))
        sock.sendall(pack_msg(60, 1, struct.pack("<Iii", 30, 0, 0)))
        sock.sendall(pack_msg(60, 6))
        obj, opcode, _ = read_msg(sock)
        if (obj, opcode) != (30, 0):
            failures.append(f"shell: layer release {obj}.{opcode} != 30.0")
        sync(sock, 54, failures, "shell after layer surface")

        try:
            width, height, pixels = parse_ppm(snapshot)
            got = pixel_at(pixels, width, 1, 1)
            if got != (0x00, 0xFF, 0x00):
                failures.append(f"shell: layer pixel (1,1) is {got}, expected green")
            got = pixel_at(pixels, width, 1279, 31)
            if got != (10, 10, 13):
                failures.append(f"shell: layer area (1279,31) is {got}, expected backdrop")
        except (OSError, ValueError) as err:
            failures.append(f"shell: cannot read snapshot after layer: {err}")

        # A top layer that reserves 48 px pushes both toplevels below it:
        # 1280 - 0 = 1280 wide, 720 - 48 = 672 high, columns 640 each.
        sock.sendall(pack_msg(61, 2, struct.pack("<i", 48)))
        if not read_configure(42, 41, (640, 672), "first toplevel under exclusive zone"):
            return
        if not read_configure(52, 51, (640, 672), "second toplevel under exclusive zone"):
            return
        # Commit fresh content on the second window: it now lands at (640, 48).
        sock.sendall(pack_msg(50, 1, struct.pack("<Iii", 29, 0, 0)))
        sock.sendall(pack_msg(50, 6))
        obj, opcode, _ = read_msg(sock)
        if (obj, opcode) != (29, 0):
            failures.append(f"shell: re-commit release {obj}.{opcode} != 29.0")
        sync(sock, 55, failures, "shell after exclusive zone")

        try:
            width, height, pixels = parse_ppm(snapshot)
            got = pixel_at(pixels, width, 641, 49)
            if got != (0x00, 0x00, 0xFF):
                failures.append(f"shell: toplevel pixel below exclusive zone (641,49) is {got}, expected blue")
            got = pixel_at(pixels, width, 1, 1)
            if got != (0x00, 0xFF, 0x00):
                failures.append(f"shell: bar pixel (1,1) is {got}, expected green")
        except (OSError, ValueError) as err:
            failures.append(f"shell: cannot read snapshot after exclusive zone: {err}")

        # Destroying the bar releases the reservation: both windows are
        # configured back to the full 720 height.
        sock.sendall(pack_msg(61, 7))
        if not read_configure(42, 41, (640, 720), "first toplevel after layer destroy"):
            return
        if not read_configure(52, 51, (640, 720), "second toplevel after layer destroy"):
            return
        sync(sock, 56, failures, "shell after layer destroy")
    finally:
        sock.close()


def run_global(path, failures):
    """Two clients on one server: wl_keyboard.keymap via memfd, focus
    enter/leave between clients and one tiling strip across both."""
    a = connect(path)
    b = None
    try:
        # --- client A: seat, keymap, one toplevel that fills the output ---
        bind_registry(a, failures, "global A")
        bind(a, 1, "wl_compositor", 4, 3)
        bind_shm(a, 2, 5, failures, "global A")
        bind(a, 5, "xdg_wm_base", 6, 22)
        bind(a, 3, "wl_seat", 7, 20)
        obj, opcode, body = read_msg(a)
        if (obj, opcode) != (20, 0) or struct.unpack_from("<I", body, 0)[0] != 3:
            failures.append(f"global: A seat capabilities {obj}.{opcode}")
        read_msg(a)  # seat name

        # get_pointer(21) then get_keyboard(23): the keyboard answers at once
        # with keymap(format, fd, size), the memfd attached to the message.
        a.sendall(pack_msg(20, 0, struct.pack("<I", 21)))
        a.sendall(pack_msg(20, 1, struct.pack("<I", 23)))
        obj, opcode, body, fds = read_msg_fd(a)
        if (obj, opcode) != (23, 0):
            failures.append(f"global: expected wl_keyboard.keymap on 23, got {obj}.{opcode}")
            for fd in fds:
                os.close(fd)
        else:
            fmt, _fd_placeholder, size = struct.unpack_from("<III", body, 0)
            if fmt != 1:
                failures.append(f"global: keymap format {fmt} != 1 (xkb_v1)")
            if len(fds) != 1:
                failures.append(f"global: keymap carried {len(fds)} descriptors, expected 1")
                for fd in fds:
                    os.close(fd)
            else:
                text = os.pread(fds[0], size, 0)
                os.close(fds[0])
                if len(text) != size:
                    failures.append(f"global: keymap fd holds {len(text)} bytes, event says {size}")
                for needle in (b"xkb_keymap", b"xkb_symbols", b"pc+us"):
                    if needle not in text:
                        failures.append(f"global: keymap text lacks {needle!r}")

        fd = make_pool(1024)
        try:
            os.pwrite(fd, bytes([0, 0, 255, 0xFF]) * 256, 0)
            pool = struct.pack("<I", 6) + struct.pack("<i", fd) + struct.pack("<i", 1024)
            send_with_fd(a, pack_msg(5, 0, pool), fd)
        finally:
            os.close(fd)
        a.sendall(pack_msg(6, 0, struct.pack("<IiiiiI", 7, 0, 16, 16, 64, 0)))

        def read_configure(sock, toplevel_id, xdg_id, want, label):
            obj, opcode, body = read_msg(sock)
            if (obj, opcode) != (toplevel_id, 0):
                failures.append(f"global: {label}: expected toplevel configure on {toplevel_id}, got {obj}.{opcode}")
                return False
            w, h, n = struct.unpack_from("<III", body, 0)
            states = struct.unpack_from(f"<{n}I", body, 12)
            if (w, h) != want or states != (5, 6, 7, 8):
                failures.append(f"global: {label}: configure {(w, h, states)} != {want}")
            obj, opcode, body = read_msg(sock)
            if (obj, opcode) != (xdg_id, 0):
                failures.append(f"global: {label}: expected xdg_surface configure on {xdg_id}, got {obj}.{opcode}")
                return False
            serial = struct.unpack_from("<I", body, 0)[0]
            sock.sendall(pack_msg(xdg_id, 4, struct.pack("<I", serial)))
            return True

        a.sendall(pack_msg(3, 0, struct.pack("<I", 40)))
        a.sendall(pack_msg(22, 2, struct.pack("<II", 41, 40)))
        a.sendall(pack_msg(41, 1, struct.pack("<I", 42)))
        if not read_configure(a, 42, 41, (1280, 720), "A alone"):
            return

        # Mapping A's toplevel gives it focus: buffer release, pointer enter,
        # keyboard enter, keyboard modifiers (opcode 4).
        a.sendall(pack_msg(40, 1, struct.pack("<Iii", 7, 0, 0)))
        a.sendall(pack_msg(40, 6))
        for want, label in [((7, 0), "A release"), ((21, 0), "A pointer enter"),
                            ((23, 1), "A keyboard enter"), ((23, 4), "A modifiers")]:
            obj, opcode, body = read_msg(a)
            if (obj, opcode) != want:
                failures.append(f"global: expected {want} ({label}), got {obj}.{opcode}")
                return
            if want == (21, 0):
                serial, surface, fx, fy = struct.unpack_from("<IIii", body, 0)
                if surface != 40 or (fx, fy) != (0, 0):
                    failures.append(f"global: A pointer enter surface {surface} at {(fx, fy)}")
            if want == (23, 1):
                serial, surface, keys = struct.unpack_from("<III", body, 0)
                if surface != 40 or keys != 0:
                    failures.append(f"global: A keyboard enter surface {surface} keys {keys}")
            if want == (23, 4):
                depressed = struct.unpack_from("<I", body, 4)[0]
                if depressed != 0:
                    failures.append(f"global: A modifiers depressed {depressed} != 0")

        # --- client B: a second toplevel splits the strip in two ---
        b = connect(path)
        bind_registry(b, failures, "global B")
        bind(b, 1, "wl_compositor", 4, 3)
        bind_shm(b, 2, 5, failures, "global B")
        bind(b, 5, "xdg_wm_base", 6, 22)
        # B also has a pointer and a keyboard, so focus can move to it.
        bind(b, 3, "wl_seat", 7, 20)
        obj, opcode, body = read_msg(b)
        if (obj, opcode) != (20, 0) or struct.unpack_from("<I", body, 0)[0] != 3:
            failures.append(f"global: B seat capabilities {obj}.{opcode}")
        read_msg(b)  # seat name
        b.sendall(pack_msg(20, 0, struct.pack("<I", 21)))
        b.sendall(pack_msg(20, 1, struct.pack("<I", 23)))
        obj, opcode, body, fds = read_msg_fd(b)
        for keymap_fd in fds:
            os.close(keymap_fd)
        if (obj, opcode) != (23, 0):
            failures.append(f"global: B keymap event {obj}.{opcode}")
        fd = make_pool(1024)
        try:
            os.pwrite(fd, bytes([0, 255, 0, 0xFF]) * 256, 0)
            pool = struct.pack("<I", 6) + struct.pack("<i", fd) + struct.pack("<i", 1024)
            send_with_fd(b, pack_msg(5, 0, pool), fd)
        finally:
            os.close(fd)
        b.sendall(pack_msg(6, 0, struct.pack("<IiiiiI", 7, 0, 16, 16, 64, 0)))
        b.sendall(pack_msg(3, 0, struct.pack("<I", 40)))
        b.sendall(pack_msg(22, 2, struct.pack("<II", 41, 40)))
        b.sendall(pack_msg(41, 1, struct.pack("<I", 42)))
        # Creation order is A then B, so B's configure comes after A's.
        if not read_configure(b, 42, 41, (640, 720), "B column 1 of 2"):
            return
        if not read_configure(a, 42, 41, (640, 720), "A re-tiled to column 0 of 2"):
            return

        # B maps: focus leaves A and moves to B.
        b.sendall(pack_msg(40, 1, struct.pack("<Iii", 7, 0, 0)))
        b.sendall(pack_msg(40, 6))
        for want, label in [((7, 0), "B release"), ((21, 0), "B pointer enter"),
                            ((23, 1), "B keyboard enter"), ((23, 4), "B modifiers")]:
            obj, opcode, body = read_msg(b)
            if (obj, opcode) != want:
                failures.append(f"global: expected {want} ({label}), got {obj}.{opcode}")
                return
            if want == (21, 0):
                serial, surface, fx, fy = struct.unpack_from("<IIii", body, 0)
                # B's toplevel sits at x=640; the pointer is at (0,0), so the
                # surface-local position is -640 fixed-point.
                if surface != 40 or (fx, fy) != (-640 << 8, 0):
                    failures.append(f"global: B pointer enter surface {surface} at {(fx, fy)}, expected -(640<<8)")
        for want, label in [((21, 1), "A pointer leave"), ((23, 2), "A keyboard leave")]:
            obj, opcode, body = read_msg(a)
            if (obj, opcode) != want:
                failures.append(f"global: expected {want} ({label}), got {obj}.{opcode}")
                return
            serial, surface = struct.unpack_from("<II", body, 0)
            if surface != 40:
                failures.append(f"global: {label} names surface {surface}, expected 40")

        # B disconnects: A gets the whole width back and focus again.
        b.close()
        b = None
        if not read_configure(a, 42, 41, (1280, 720), "A after B left"):
            return
        for want, label in [((21, 0), "A pointer re-enter"), ((23, 1), "A keyboard re-enter"),
                            ((23, 4), "A modifiers after B left")]:
            obj, opcode, body = read_msg(a)
            if (obj, opcode) != want:
                failures.append(f"global: expected {want} ({label}), got {obj}.{opcode}")
                return
    finally:
        a.close()
        if b is not None:
            b.close()


def input_event(type_, code, value):
    """One 24-byte struct input_event: zeroed timeval, type, code, value."""
    return struct.pack("<qqHHi", 0, 0, type_, code, value)


def run_input(binary, failures):
    """Replay a recorded key stream and check the desktop acted on it."""
    runtime = tempfile.mkdtemp(prefix="hyperblood-input-")
    path = os.path.join(runtime, "wayland-7")
    snapshot = os.path.join(runtime, "input.ppm")
    script = os.path.join(runtime, "keys.bin")
    # Super down opens the launcher, Super+3 switches workspace, then "edit"
    # types into the query while Super is still held.
    records = [
        input_event(2, 0, 500),   # REL_X -> pointer x
        input_event(2, 1, 400),   # REL_Y -> pointer y
        input_event(1, 125, 1),   # KEY_LEFTMETA press
        input_event(1, 4, 1),     # KEY_3 with Super held
        input_event(1, 18, 1),    # e
        input_event(1, 32, 1),    # d
        input_event(1, 23, 1),    # i
        input_event(1, 20, 1),    # t
        input_event(1, 125, 0),   # KEY_LEFTMETA release
    ]
    with open(script, "wb") as fh:
        fh.write(b"".join(records))

    server = subprocess.Popen([binary, path, snapshot, "bar", "0,0,0,0", script, "", "", zero_gap_config(runtime)],
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    try:
        if not wait_for_socket(path):
            failures.append("input: server never created its socket")
            return
        sock = connect(path)
        try:
            bind_registry(sock, failures, "client I")
            bind(sock, 1, "wl_compositor", 4, 3)
            bind(sock, 3, "wl_seat", 7, 20)
            obj, opcode, body = read_msg(sock)
            if (obj, opcode) != (20, 0) or struct.unpack_from("<I", body, 0)[0] != 3:
                failures.append(f"input: seat capabilities {obj}.{opcode}")
            read_msg(sock)  # seat name
            sock.sendall(pack_msg(3, 0, struct.pack("<I", 4)))
            bind_shm(sock, 2, 5, failures, "client I")
            sock.sendall(pack_msg(20, 0, struct.pack("<I", 21)))  # get_pointer
            sock.sendall(pack_msg(20, 1, struct.pack("<I", 22)))  # get_keyboard
            # get_keyboard answers with wl_keyboard.keymap (22.0) at once;
            # the memfd it carries is not needed here, so plain recv drops it.
            obj, opcode, body = read_msg(sock)
            if (obj, opcode) != (22, 0) or struct.unpack_from("<I", body, 0)[0] != 1:
                failures.append(f"input: expected wl_keyboard.keymap on 22, got {obj}.{opcode}")
            fd = make_pool(1024)
            try:
                os.pwrite(fd, bytes([0, 0, 255, 0xFF]) * 256, 0)
                pool = struct.pack("<I", 6) + struct.pack("<i", fd) + struct.pack("<i", 1024)
                send_with_fd(sock, pack_msg(5, 0, pool), fd)
            finally:
                os.close(fd)
            sock.sendall(pack_msg(6, 0, struct.pack("<IiiiiI", 7, 0, 16, 16, 64, 0)))
            sock.sendall(pack_msg(4, 1, struct.pack("<Iii", 7, 0, 0)))
            sock.sendall(pack_msg(4, 2, struct.pack("<iiii", 0, 0, 16, 16)))
            sock.sendall(pack_msg(4, 6))
            sock.sendall(pack_msg(1, 0, struct.pack("<I", 8)))
            # The buffer release and the sync answer arrive inside the
            # batch; the pointer and keyboard enter events follow when the
            # batch settles, so keep reading until all of them are seen.
            seen = {}
            sock.settimeout(1.5)
            for _ in range(12):
                try:
                    obj, opcode, body = read_msg(sock)
                except (TimeoutError, socket.timeout):
                    failures.append(f"input: timed out waiting for focus, saw {sorted(seen)}")
                    break
                seen[(obj, opcode)] = body
                if (8, 0) in seen and (21, 0) in seen and (22, 1) in seen and (22, 4) in seen:
                    break
            sock.settimeout(5.0)
            if (7, 0) not in seen:
                failures.append("input: no buffer release on 7")
            if (8, 0) not in seen:
                failures.append("input: no sync answer on 8")
            if (21, 0) not in seen:
                failures.append("input: no wl_pointer.enter on 21")
            else:
                serial, surface, fx, fy = struct.unpack_from("<IIii", seen[(21, 0)], 0)
                if surface != 4:
                    failures.append(f"input: pointer entered surface {surface}, expected 4")
                if (fx, fy) != (500 << 8, 400 << 8):
                    failures.append(f"input: pointer entered at {(fx, fy)}, expected {(500 << 8, 400 << 8)}")
            if (22, 1) not in seen:
                failures.append("input: no wl_keyboard.enter on 22")
            if (22, 4) not in seen:
                failures.append("input: no wl_keyboard.modifiers on 22")
            else:
                depressed = struct.unpack_from("<I", seen[(22, 4)], 4)[0]
                if depressed != 0:
                    failures.append(f"input: modifiers {depressed}, expected 0 after Super release")
        finally:
            sock.close()

        try:
            width, height, pixels = parse_ppm(snapshot)
        except (OSError, ValueError) as err:
            failures.append(f"input: cannot read snapshot: {err}")
            return

        def expect(x, y, want, label):
            got = pixel_at(pixels, width, x, y)
            if got != want:
                failures.append(f"input: {label} at ({x},{y}) is {got}, expected {want}")

        # Super+3 moved the highlight from pill 1 to pill 3.
        expect(14, 8, (69, 71, 90), "workspace 1 pill after Super+3")
        expect(12 + 2 * 28 + 11, 8, (137, 180, 250), "workspace 3 pill after Super+3")

        # The launcher is drawn even though the mask only asked for the bar,
        # because Super opened it, and it shows the typed query.
        # No toplevel was created, so the launcher has a header and no rows.
        px = (1280 - 420) // 2
        ph = 30 + 0 + 12
        py = (720 - ph) // 2
        expect(px, py + 4, (137, 180, 250), "launcher accent stripe")
        expect(px + 10, py + 10, (32, 32, 44), "launcher panel body")
        header = 0
        for yy in range(py + 11, py + 18):
            for xx in range(px + 14, px + 120):
                if pixel_at(pixels, width, xx, yy) == (166, 173, 200):
                    header += 1
        if header == 0:
            failures.append("input: launcher header shows no query text")
    finally:
        time.sleep(0.05)
        server.terminate()
        try:
            server.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            server.kill()
            server.communicate()


def run_device(binary, failures):
    """Feed live 24-byte input_event records through a FIFO device node.

    The server opens the FIFO as its sixth argument and watches it in the
    event loop. A client maps a surface, receives focus, and then the test
    writes motion, pointer buttons, keys, modifiers and a wheel step; the
    focused client must receive the matching wl_pointer / wl_keyboard events
    at those objects.
    """
    runtime = tempfile.mkdtemp(prefix="hyperblood-device-")
    path = os.path.join(runtime, "wayland-8")
    fifo = os.path.join(runtime, "input.fifo")
    os.mkfifo(fifo)
    # Hold the write end open from the start so the FIFO never reports hangup
    # before the test begins writing records.
    writer = os.open(fifo, os.O_RDWR | os.O_NONBLOCK)
    server = subprocess.Popen([binary, path, "", "", "0,0,0,0", "", fifo, "", zero_gap_config(runtime)],
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    try:
        if not wait_for_socket(path):
            failures.append("device: server never created its socket")
            return
        sock = connect(path)
        try:
            bind_registry(sock, failures, "client D")
            bind(sock, 1, "wl_compositor", 4, 3)
            bind(sock, 3, "wl_seat", 7, 20)
            obj, opcode, body = read_msg(sock)
            if (obj, opcode) != (20, 0) or struct.unpack_from("<I", body, 0)[0] != 3:
                failures.append(f"device: seat capabilities {obj}.{opcode}")
            read_msg(sock)  # seat name
            sock.sendall(pack_msg(3, 0, struct.pack("<I", 4)))
            bind_shm(sock, 2, 5, failures, "client D")
            sock.sendall(pack_msg(20, 0, struct.pack("<I", 21)))  # get_pointer
            sock.sendall(pack_msg(20, 1, struct.pack("<I", 22)))  # get_keyboard
            obj, opcode, body, fds = read_msg_fd(sock)
            for fd in fds:
                os.close(fd)
            if (obj, opcode) != (22, 0) or struct.unpack_from("<I", body, 0)[0] != 1:
                failures.append(f"device: expected wl_keyboard.keymap on 22, got {obj}.{opcode}")
            fd = make_pool(1024)
            try:
                os.pwrite(fd, bytes([0, 0, 255, 0xFF]) * 256, 0)
                pool = struct.pack("<I", 6) + struct.pack("<i", fd) + struct.pack("<i", 1024)
                send_with_fd(sock, pack_msg(5, 0, pool), fd)
            finally:
                os.close(fd)
            sock.sendall(pack_msg(6, 0, struct.pack("<IiiiiI", 7, 0, 16, 16, 64, 0)))
            sock.sendall(pack_msg(4, 1, struct.pack("<Iii", 7, 0, 0)))
            sock.sendall(pack_msg(4, 2, struct.pack("<iiii", 0, 0, 16, 16)))
            sock.sendall(pack_msg(4, 6))
            sock.sendall(pack_msg(1, 0, struct.pack("<I", 8)))
            seen = {}
            sock.settimeout(1.5)
            for _ in range(16):
                try:
                    obj, opcode, body = read_msg(sock)
                except (TimeoutError, socket.timeout):
                    failures.append(f"device: timed out waiting for focus, saw {sorted(seen)}")
                    break
                seen[(obj, opcode)] = body
                if (8, 0) in seen and (21, 0) in seen and (22, 1) in seen:
                    break
            sock.settimeout(5.0)
            for need, label in [((7, 0), "buffer release"), ((8, 0), "sync answer"),
                                ((21, 0), "pointer enter"), ((22, 1), "keyboard enter")]:
                if need not in seen:
                    failures.append(f"device: no {label} ({need[0]}.{need[1]})")

            def drain(seconds=0.35):
                """Collect events until the server goes quiet for `seconds`."""
                out = []
                sock.settimeout(seconds)
                while True:
                    try:
                        out.append(read_msg(sock))
                    except (TimeoutError, socket.timeout):
                        break
                sock.settimeout(5.0)
                return out

            def send_records(records):
                os.write(writer, b"".join(records))
                return drain()

            def fields(events, key):
                return [body for (o, op, body) in events if (o, op) == key]

            # Relative motion: the pointer moves to (120, 80) in output space
            # and the focused surface sits at 0,0, so surface-local matches.
            evs = send_records([input_event(2, 0, 120), input_event(2, 1, 80)])
            motions = fields(evs, (21, 2))
            if not motions:
                failures.append("device: no wl_pointer.motion after REL_X/REL_Y")
            else:
                serial, fx, fy = struct.unpack_from("<Iii", motions[-1], 0)
                if (fx, fy) != (120 << 8, 80 << 8):
                    failures.append(f"device: motion at {(fx, fy)}, expected {(120 << 8, 80 << 8)}")
            if not fields(evs, (21, 5)):
                failures.append("device: no wl_pointer.frame after motion")

            # Left button press and release.
            evs = send_records([input_event(1, 272, 1)])
            buttons = fields(evs, (21, 3))
            if not buttons:
                failures.append("device: no wl_pointer.button on press")
            else:
                serial, t, btn, state = struct.unpack_from("<IIII", buttons[-1], 0)
                if (btn, state) != (272, 1):
                    failures.append(f"device: button press was ({btn}, {state}), expected (272, 1)")
            if not fields(evs, (21, 5)):
                failures.append("device: no wl_pointer.frame after button press")
            evs = send_records([input_event(1, 272, 0)])
            buttons = fields(evs, (21, 3))
            if not buttons:
                failures.append("device: no wl_pointer.button on release")
            else:
                serial, t, btn, state = struct.unpack_from("<IIII", buttons[-1], 0)
                if (btn, state) != (272, 0):
                    failures.append(f"device: button release was ({btn}, {state}), expected (272, 0)")

            # KEY_A (30) -> xkb keycode 38, no modifier change.
            evs = send_records([input_event(1, 30, 1)])
            keys = fields(evs, (22, 3))
            if not keys:
                failures.append("device: no wl_keyboard.key for KEY_A")
            else:
                serial, t, key, state = struct.unpack_from("<IIII", keys[-1], 0)
                if (key, state) != (38, 1):
                    failures.append(f"device: KEY_A was ({key}, {state}), expected (38, 1)")
            if fields(evs, (22, 4)):
                failures.append("device: modifiers sent for a key that changed no modifier")
            evs = send_records([input_event(1, 30, 2), input_event(1, 30, 0)])
            keys = fields(evs, (22, 3))
            if len(keys) < 2:
                failures.append(f"device: KEY_A repeat/release produced {len(keys)} key events")
            else:
                repeat = struct.unpack_from("<IIII", keys[0], 0)
                release = struct.unpack_from("<IIII", keys[1], 0)
                if (repeat[2], repeat[3]) != (38, 1):
                    failures.append(f"device: KEY_A repeat was {(repeat[2], repeat[3])}, expected (38, 1)")
                if (release[2], release[3]) != (38, 0):
                    failures.append(f"device: KEY_A release was {(release[2], release[3])}, expected (38, 0)")

            # Left Shift (42) -> keycode 50 and depressed modifier 1.
            evs = send_records([input_event(1, 42, 1)])
            keys = fields(evs, (22, 3))
            mods = fields(evs, (22, 4))
            if not keys or struct.unpack_from("<IIII", keys[-1], 0)[2:] != (50, 1):
                failures.append("device: missing Shift press keycode 50")
            if not mods:
                failures.append("device: no wl_keyboard.modifiers on Shift press")
            else:
                serial, depressed, locked, group = struct.unpack_from("<IIII", mods[-1], 0)
                if (depressed, locked) != (1, 0):
                    failures.append(f"device: Shift modifiers {(depressed, locked)}, expected (1, 0)")
            evs = send_records([input_event(1, 42, 0)])
            mods = fields(evs, (22, 4))
            if not mods or struct.unpack_from("<IIII", mods[-1], 0)[1] != 0:
                failures.append("device: Shift release did not clear the depressed modifier")

            # Caps Lock (58) -> keycode 66, locked mask 2; a repeat must not toggle again.
            evs = send_records([input_event(1, 58, 1), input_event(1, 58, 2), input_event(1, 58, 0)])
            mods = fields(evs, (22, 4))
            if not mods:
                failures.append("device: no modifiers on Caps Lock")
            else:
                serial, depressed, locked, group = struct.unpack_from("<IIII", mods[-1], 0)
                if (depressed, locked) != (0, 2):
                    failures.append(f"device: Caps Lock modifiers {(depressed, locked)}, expected (0, 2)")

            # Wheel up (REL_WHEEL -1) -> wl_pointer.axis vertical, value +2560.
            evs = send_records([input_event(2, 8, -1)])
            axes = fields(evs, (21, 4))
            if not axes:
                failures.append("device: no wl_pointer.axis on REL_WHEEL")
            else:
                t, axis, value = struct.unpack_from("<IIi", axes[-1], 0)
                if (axis, value) != (0, 2560):
                    failures.append(f"device: wheel axis {(axis, value)}, expected (0, 2560)")
            if not fields(evs, (21, 5)):
                failures.append("device: no wl_pointer.frame after axis")
        finally:
            sock.close()
    finally:
        os.close(writer)
        time.sleep(0.05)
        server.terminate()
        try:
            server.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            server.kill()
            server.communicate()


def run_desktop(binary, failures):
    """The built-in desktop layer: bar, launcher and notifications."""
    runtime = tempfile.mkdtemp(prefix="hyperblood-desktop-")
    path = os.path.join(runtime, "wayland-8")
    snapshot = os.path.join(runtime, "desktop.ppm")
    server = subprocess.Popen([binary, path, snapshot, "all", "0,0,0,0", "", "", "", zero_gap_config(runtime)], stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True)
    try:
        if not wait_for_socket(path):
            failures.append("desktop: server never created its socket")
            return
        sock = connect(path)
        try:
            bind_registry(sock, failures, "client D")
            bind(sock, 1, "wl_compositor", 4, 3)
            bind(sock, 5, "xdg_wm_base", 6, 4)
            bind_shm(sock, 2, 5, failures, "client D")
            # surface 6, xdg_surface 7, toplevel 8 titled "Editor".
            sock.sendall(pack_msg(3, 0, struct.pack("<I", 6)))
            sock.sendall(pack_msg(4, 2, struct.pack("<II", 7, 6)))
            sock.sendall(pack_msg(7, 1, struct.pack("<I", 8)))
            sock.sendall(pack_msg(8, 2, pack_string("Editor")))
            obj, opcode, body = read_msg(sock)
            if (obj, opcode) != (8, 0):
                failures.append(f"desktop: expected toplevel configure on 8, got {obj}.{opcode}")
                return
            w, h, n = struct.unpack_from("<III", body, 0)
            # The bar takes the top 32 pixels, so the toplevel tiles below it.
            if (w, h) != (1280, 688):
                failures.append(f"desktop: toplevel configure {(w, h)} != (1280, 688)")
            obj, opcode, body = read_msg(sock)
            if (obj, opcode) != (7, 0):
                failures.append(f"desktop: expected xdg_surface configure on 7, got {obj}.{opcode}")
                return
            serial = struct.unpack_from("<I", body, 0)[0]
            sock.sendall(pack_msg(7, 4, struct.pack("<I", serial)))
            fd = make_pool(1280 * 688 * 4)
            try:
                os.pwrite(fd, bytes([0, 0, 255, 0xFF]) * (1280 * 688), 0)
                pool = struct.pack("<I", 9) + struct.pack("<i", fd) + struct.pack("<i", 1280 * 688 * 4)
                send_with_fd(sock, pack_msg(5, 0, pool), fd)
            finally:
                os.close(fd)
            sock.sendall(pack_msg(9, 0, struct.pack("<IiiiiI", 10, 0, 1280, 688, 1280 * 4, 0)))
            sock.sendall(pack_msg(6, 1, struct.pack("<Iii", 10, 0, 0)))
            sock.sendall(pack_msg(6, 2, struct.pack("<iiii", 0, 0, 1280, 688)))
            sock.sendall(pack_msg(6, 6))
            obj, opcode, _ = read_msg(sock)
            if (obj, opcode) != (10, 0):
                failures.append(f"desktop: buffer release {obj}.{opcode} != 10.0")
            sync(sock, 11, failures, "desktop after commit")
        finally:
            sock.close()
        try:
            width, height, pixels = parse_ppm(snapshot)
        except (OSError, ValueError) as err:
            failures.append(f"desktop: cannot read snapshot: {err}")
            return
        if (width, height) != (1280, 720):
            failures.append(f"desktop: snapshot is {width}x{height}")
            return

        def expect(x, y, want, label):
            got = pixel_at(pixels, width, x, y)
            if got != want:
                failures.append(f"desktop: {label} at ({x},{y}) is {got}, expected {want}")

        # Bar strip across the top, hairline, then the red toplevel below it.
        expect(0, 0, (24, 24, 37), "bar background")
        expect(1279, 0, (24, 24, 37), "bar background right edge")
        expect(0, 31, (49, 50, 68), "bar hairline")
        expect(0, 32, (255, 0, 0), "toplevel below bar")
        expect(700, 700, (255, 0, 0), "toplevel fills its column")
        # Workspace pills: workspace 1 active, the rest inactive.
        expect(14, 8, (137, 180, 250), "active workspace pill")
        expect(42, 8, (69, 71, 90), "inactive workspace pill")
        # The active pill is labelled "1" in the bar colour.
        if not any(pixel_at(pixels, width, xx, yy) == (24, 24, 37)
                   for yy in range(6, 24) for xx in range(12, 34)):
            failures.append("desktop: active workspace pill has no number")

        def lit(x0, x1, y0, y1, rgb):
            count = 0
            for yy in range(y0, y1):
                for xx in range(x0, x1):
                    if pixel_at(pixels, width, xx, yy) == rgb:
                        count += 1
            return count

        text = (205, 214, 244)
        # Title starts after the pills (12 + 5*28 + 6 = 158 in title_x).
        tx = 12 + 5 * 28 + 6
        if lit(tx, tx + 50, 12, 19, text) == 0:
            failures.append("desktop: no title pixels in the bar")
        # Clock is right aligned in the bar; 8 characters of "HH:MM:SS".
        clock_x = 1280 - 12 - (8 * 6 - 1)
        if lit(clock_x, 1280 - 8, 12, 19, text) == 0:
            failures.append("desktop: no clock pixels in the bar")

        # Launcher panel: 420 wide, centred, one row for "Editor".
        px = (1280 - 420) // 2
        ph = 30 + 30 + 12
        py = (720 - ph) // 2
        expect(px, py + 4, (137, 180, 250), "launcher accent stripe")
        expect(px + 10, py + 40 - 32, (32, 32, 44), "launcher panel body")
        # Selected row (row 0) is highlighted.
        expect(px + 10, py + 30 + 4, (49, 50, 68), "launcher selected row")
        if lit(px + 14, px + 120, py + 11, py + 18, (166, 173, 200)) == 0:
            failures.append("desktop: no launcher header pixels")
        if lit(px + 20, px + 120, py + 40, py + 47, (137, 180, 250)) == 0:
            failures.append("desktop: no launcher item pixels")

        # Notification: top right below the bar, accent stripe then panel.
        nx = 1280 - 12 - 300
        ny = 32 + 10
        expect(nx, ny + 4, (137, 180, 250), "notification accent stripe")
        expect(nx + 8, ny + 4, (32, 32, 44), "notification body")
        expect(nx - 2, ny + 4, (255, 0, 0), "toplevel left of notification")
        if lit(nx + 14, nx + 120, ny + 12, ny + 19, text) == 0:
            failures.append("desktop: no notification title pixels")
        if lit(nx + 14, nx + 140, ny + 30, ny + 37, (166, 173, 200)) == 0:
            failures.append("desktop: no notification body pixels")
    finally:
        time.sleep(0.05)
        server.terminate()
        try:
            server.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            server.kill()
            server.communicate()


def run_screenshot(binary, failures):
    """Screenshot region: the snapshot is only the requested crop."""
    runtime = tempfile.mkdtemp(prefix="hyperblood-shot-")
    path = os.path.join(runtime, "wayland-7")
    snapshot = os.path.join(runtime, "region.ppm")
    server = subprocess.Popen([binary, path, snapshot, "bar", "100,40,320,180", "", "", "", zero_gap_config(runtime)],
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    try:
        if not wait_for_socket(path):
            failures.append("shot: server never created its socket")
            return
        sock = connect(path)
        try:
            bind_registry(sock, failures, "client P")
            bind(sock, 1, "wl_compositor", 4, 3)
            sock.sendall(pack_msg(3, 0, struct.pack("<I", 4)))
            sock.sendall(pack_msg(4, 6))
            sync(sock, 5, failures, "shot after empty commit")
        finally:
            sock.close()
        try:
            width, height, pixels = parse_ppm(snapshot)
        except (OSError, ValueError) as err:
            failures.append(f"shot: cannot read snapshot: {err}")
            return
        if (width, height) != (320, 180):
            failures.append(f"shot: region snapshot is {width}x{height}, expected 320x180")
            return
        # The crop starts at y=40, below the 32px bar, so it is all backdrop.
        got = pixel_at(pixels, width, 0, 0)
        if got != (10, 10, 13):
            failures.append(f"shot: crop pixel (0,0) is {got}, expected backdrop")
        got = pixel_at(pixels, width, 319, 179)
        if got != (10, 10, 13):
            failures.append(f"shot: crop pixel (319,179) is {got}, expected backdrop")
        # A region that clips past the output edge is padded with backdrop
        # and keeps the bar pixels it does include.
        snapshot2 = os.path.join(runtime, "edge.ppm")
        path2 = os.path.join(runtime, "wayland-6")
        server2 = subprocess.Popen([binary, path2, snapshot2, "bar", "1200,-10,160,60", "", "", "", zero_gap_config(runtime)],
                                   stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        try:
            if not wait_for_socket(path2):
                failures.append("shot: second server never created its socket")
                return
            s2 = connect(path2)
            try:
                bind_registry(s2, failures, "client P2")
                bind(s2, 1, "wl_compositor", 4, 3)
                s2.sendall(pack_msg(3, 0, struct.pack("<I", 4)))
                s2.sendall(pack_msg(4, 6))
                sync(s2, 5, failures, "shot2 after empty commit")
            finally:
                s2.close()
            w2, h2, p2 = parse_ppm(snapshot2)
            if (w2, h2) != (160, 60):
                failures.append(f"shot: edge snapshot is {w2}x{h2}, expected 160x60")
                return
            # Row 50 of the crop is output y = 40, which is below the bar.
            got = pixel_at(p2, w2, 10, 50)
            if got != (10, 10, 13):
                failures.append(f"shot: edge crop (10,50) is {got}, expected backdrop")
            # The top 10 rows are above the output, so backdrop.
            got = pixel_at(p2, w2, 10, 2)
            if got != (10, 10, 13):
                failures.append(f"shot: edge crop (10,2) is {got}, expected backdrop")
        finally:
            time.sleep(0.05)
            server2.terminate()
            try:
                server2.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                server2.kill()
                server2.communicate()
    finally:
        time.sleep(0.05)
        server.terminate()
        try:
            server.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            server.kill()
            server.communicate()


def run_config(binary, failures):
    """Config file: gaps, exec-once, spawn/close binds, and quit."""
    runtime = tempfile.mkdtemp(prefix="hyperblood-config-")
    path = os.path.join(runtime, "wayland-5")
    snapshot = os.path.join(runtime, "config.ppm")
    fifo = os.path.join(runtime, "input.fifo")
    os.mkfifo(fifo)
    cfg = os.path.join(runtime, "hyperblood.conf")
    exec1 = os.path.join(runtime, "exec1")
    exec2 = os.path.join(runtime, "exec2")
    spawn1 = os.path.join(runtime, "spawn1")
    with open(cfg, "w") as fh:
        fh.write(
            "gaps = 20\n"
            f"exec-once = touch {exec1}\n"
            f"exec-once = touch {exec2}\n"
            f"bind = SUPER, A, spawn touch {spawn1}\n"
            "bind = SUPER, Q, close\n"
            "bind = SUPER SHIFT, Q, quit\n"
        )
    writer = os.open(fifo, os.O_RDWR | os.O_NONBLOCK)
    server = subprocess.Popen([binary, path, snapshot, "", "0,0,0,0", "", fifo, "", cfg],
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    try:
        if not wait_for_socket(path):
            failures.append("config: server never created its socket")
            return
        deadline = time.time() + 3.0
        while time.time() < deadline and not (os.path.exists(exec1) and os.path.exists(exec2)):
            time.sleep(0.02)
        if not os.path.exists(exec1) or not os.path.exists(exec2):
            failures.append("config: exec-once commands did not run")

        sock = connect(path)
        try:
            bind_registry(sock, failures, "client C")
            bind(sock, 1, "wl_compositor", 4, 3)
            bind(sock, 5, "xdg_wm_base", 6, 22)
            bind_shm(sock, 2, 26, failures, "client C")
            fd = make_pool(1024)
            try:
                os.pwrite(fd, bytes([0, 0, 255, 0xFF]) * 256, 0)
                pool = struct.pack("<I", 27) + struct.pack("<i", fd) + struct.pack("<i", 1024)
                send_with_fd(sock, pack_msg(26, 0, pool), fd)
            finally:
                os.close(fd)
            sock.sendall(pack_msg(27, 0, struct.pack("<IiiiiI", 28, 0, 16, 16, 64, 0)))

            def barrier(sync_id):
                sock.sendall(pack_msg(1, 0, struct.pack("<I", sync_id)))
                events = []
                sock.settimeout(5.0)
                while True:
                    obj, opcode, body = read_msg(sock)
                    if (obj, opcode) == (sync_id, 0):
                        break
                    events.append((obj, opcode, body))
                    if opcode == 0 and obj == 41:
                        serial = struct.unpack_from("<I", body, 0)[0]
                        sock.sendall(pack_msg(41, 4, struct.pack("<I", serial)))
                return events

            def configures(events):
                out = []
                for (o, op, body) in events:
                    if o == 42 and op == 0:
                        w, h = struct.unpack_from("<II", body, 0)
                        out.append((w, h))
                return out

            sock.sendall(pack_msg(3, 0, struct.pack("<I", 40)))
            sock.sendall(pack_msg(22, 2, struct.pack("<II", 41, 40)))
            sock.sendall(pack_msg(41, 1, struct.pack("<I", 42)))
            time.sleep(0.1)
            evs = barrier(100)
            if configures(evs) != [(1240, 680)]:
                failures.append(f"config: gaps configure {configures(evs)} != [(1240, 680)]")
            sock.sendall(pack_msg(40, 1, struct.pack("<Iii", 28, 0, 0)))
            sock.sendall(pack_msg(40, 2, struct.pack("<iiii", 0, 0, 16, 16)))
            sock.sendall(pack_msg(40, 6))
            barrier(101)

            # Super+A runs the spawn binding.
            os.write(writer, b"".join([
                input_event(1, 125, 1), input_event(1, 30, 1),
                input_event(1, 30, 0), input_event(1, 125, 0)]))
            deadline = time.time() + 3.0
            while time.time() < deadline and not os.path.exists(spawn1):
                time.sleep(0.02)
            if not os.path.exists(spawn1):
                failures.append("config: SUPER+A spawn binding did not run")
            barrier(102)

            # Super+Q sends xdg_toplevel.close (opcode 1) to the focused window.
            os.write(writer, b"".join([
                input_event(1, 125, 1), input_event(1, 16, 1),
                input_event(1, 16, 0), input_event(1, 125, 0)]))
            time.sleep(0.15)
            closed = False
            sock.settimeout(1.5)
            try:
                for _ in range(8):
                    obj, opcode, _ = read_msg(sock)
                    if (obj, opcode) == (42, 1):
                        closed = True
                        break
            except (TimeoutError, socket.timeout):
                pass
            sock.settimeout(5.0)
            if not closed:
                failures.append("config: SUPER+Q did not send close to the focused toplevel")

            # Super+Shift+Q stops the server.
            os.write(writer, b"".join([
                input_event(1, 125, 1), input_event(1, 42, 1), input_event(1, 16, 1),
                input_event(1, 16, 0), input_event(1, 42, 0), input_event(1, 125, 0)]))
            try:
                server.communicate(timeout=3)
            except subprocess.TimeoutExpired:
                failures.append("config: SUPER+SHIFT+Q did not stop the server")
        finally:
            sock.close()
    finally:
        os.close(writer)
        if server.poll() is None:
            server.terminate()
            try:
                server.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                server.kill()
                server.communicate()


def run_lua_config(binary, failures):
    """Lua config: loop-built binds, os.getenv, executed keymap and reload."""
    runtime = tempfile.mkdtemp(prefix="hyperblood-lua-")
    path = os.path.join(runtime, "wayland-6")
    snapshot = os.path.join(runtime, "lua.ppm")
    fifo = os.path.join(runtime, "input.fifo")
    os.mkfifo(fifo)
    cfg = os.path.join(runtime, "hyperblood.lua")
    exec1 = os.path.join(runtime, "lua-exec")
    spawn1 = os.path.join(runtime, "lua-spawn")

    def script(layout):
        return (
            "-- pure-Blood Lua config\n"
            "local dir = os.getenv(\"HYPRBLOOD_LUA_DIR\")\n"
            "gaps = 20\n"
            f"kb_layout = \"{layout}\"\n"
            "kb_variant = \"nodeadkeys\"\n"
            "kb_options = \"ctrl:nocaps, compose:ralt\"\n"
            "kb_repeat = { 25, 600 }\n"
            "exec_once(\"touch \" .. dir .. \"/lua-exec\")\n"
            "for n = 1, 9 do\n"
            "  bind(\"SUPER\", tostring(n), \"workspace \" .. n)\n"
            "end\n"
            "bind(\"SUPER\", \"A\", \"spawn\", \"touch \" .. dir .. \"/lua-spawn\")\n"
            "bind(\"SUPER\", \"Q\", \"close\")\n"
            "bind(\"SUPER SHIFT\", \"R\", \"reload\")\n"
            "bind(\"SUPER SHIFT\", \"Q\", \"quit\")\n"
        )

    with open(cfg, "w") as fh:
        fh.write(script("de"))
    env = dict(os.environ)
    env["HYPRBLOOD_LUA_DIR"] = runtime
    writer = os.open(fifo, os.O_RDWR | os.O_NONBLOCK)
    server = subprocess.Popen([binary, path, snapshot, "", "0,0,0,0", "", fifo, "", cfg],
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env)
    try:
        if not wait_for_socket(path):
            failures.append("lua: server never created its socket")
            return
        deadline = time.time() + 3.0
        while time.time() < deadline and not os.path.exists(exec1):
            time.sleep(0.02)
        if not os.path.exists(exec1):
            failures.append("lua: exec_once with os.getenv did not run")

        sock = connect(path)
        try:
            bind_registry(sock, failures, "client L")
            bind(sock, 1, "wl_compositor", 4, 3)
            bind(sock, 5, "xdg_wm_base", 6, 22)
            bind_shm(sock, 2, 26, failures, "client L")
            bind(sock, 3, "wl_seat", 7, 30)
            read_msg(sock)  # seat capabilities
            read_msg(sock)  # seat name
            sock.sendall(pack_msg(30, 1, struct.pack("<I", 31)))
            obj, opcode, body, fds = read_msg_fd(sock)
            if (obj, opcode) != (31, 0) or len(fds) != 1:
                failures.append(f"lua: expected wl_keyboard.keymap on 31, got {obj}.{opcode}")
                for keymap_fd in fds:
                    os.close(keymap_fd)
            else:
                size = struct.unpack_from("<I", body, 8)[0]
                text = os.pread(fds[0], size, 0)
                os.close(fds[0])
                for needle in (b"pc+de(nodeadkeys)+inet(evdev)+ctrl(nocaps)+compose(ralt)",):
                    if needle not in text:
                        failures.append(f"lua: keymap lacks {needle!r}: {text!r}")

            # Edit the Lua file and press SUPER+SHIFT+R: the server reloads and
            # resends the keymap with the new layout to the existing keyboard.
            with open(cfg, "w") as fh:
                fh.write(script("fr"))
            os.write(writer, b"".join([
                input_event(1, 125, 1), input_event(1, 42, 1), input_event(1, 19, 1),
                input_event(1, 19, 0), input_event(1, 42, 0), input_event(1, 125, 0)]))
            reloaded = False
            seen = []
            sock.settimeout(2.0)
            try:
                for _ in range(24):
                    obj, opcode, body, fds = read_msg_fd(sock)
                    seen.append((obj, opcode, len(fds)))
                    if (obj, opcode) == (31, 0) and len(fds) == 1:
                        size = struct.unpack_from("<I", body, 8)[0]
                        text = os.pread(fds[0], size, 0)
                        os.close(fds[0])
                        if b"pc+fr(nodeadkeys)+inet(evdev)+ctrl(nocaps)+compose(ralt)" in text:
                            reloaded = True
                        break
                    for keymap_fd in fds:
                        os.close(keymap_fd)
            except (TimeoutError, socket.timeout):
                pass
            sock.settimeout(5.0)
            if not reloaded:
                failures.append(f"lua: reload did not resend the new keymap, saw {seen}")

            fd = make_pool(1024)
            try:
                os.pwrite(fd, bytes([0, 200, 0, 0xFF]) * 256, 0)
                pool = struct.pack("<I", 27) + struct.pack("<i", fd) + struct.pack("<i", 1024)
                send_with_fd(sock, pack_msg(26, 0, pool), fd)
            finally:
                os.close(fd)
            sock.sendall(pack_msg(27, 0, struct.pack("<IiiiiI", 28, 0, 16, 16, 64, 0)))

            def barrier(sync_id):
                sock.sendall(pack_msg(1, 0, struct.pack("<I", sync_id)))
                events = []
                sock.settimeout(5.0)
                while True:
                    obj, opcode, body = read_msg(sock)
                    if (obj, opcode) == (sync_id, 0):
                        break
                    events.append((obj, opcode, body))
                    if opcode == 0 and obj == 41:
                        serial = struct.unpack_from("<I", body, 0)[0]
                        sock.sendall(pack_msg(41, 4, struct.pack("<I", serial)))
                return events

            sock.sendall(pack_msg(3, 0, struct.pack("<I", 40)))
            sock.sendall(pack_msg(22, 2, struct.pack("<II", 41, 40)))
            sock.sendall(pack_msg(41, 1, struct.pack("<I", 42)))
            time.sleep(0.1)
            evs = barrier(100)
            sizes = [(struct.unpack_from("<II", b, 0)) for (o, op, b) in evs if o == 42 and op == 0]
            if sizes != [(1240, 680)]:
                failures.append(f"lua: gaps configure {sizes} != [(1240, 680)]")
            sock.sendall(pack_msg(40, 1, struct.pack("<Iii", 28, 0, 0)))
            sock.sendall(pack_msg(40, 2, struct.pack("<iiii", 0, 0, 16, 16)))
            sock.sendall(pack_msg(40, 6))
            barrier(101)

            # Super+A runs the spawn binding built from the Lua string.
            os.write(writer, b"".join([
                input_event(1, 125, 1), input_event(1, 30, 1),
                input_event(1, 30, 0), input_event(1, 125, 0)]))
            deadline = time.time() + 3.0
            while time.time() < deadline and not os.path.exists(spawn1):
                time.sleep(0.02)
            if not os.path.exists(spawn1):
                failures.append("lua: SUPER+A spawn binding did not run")
            barrier(102)

            # Super+Shift+Q stops the server.
            os.write(writer, b"".join([
                input_event(1, 125, 1), input_event(1, 42, 1), input_event(1, 16, 1),
                input_event(1, 16, 0), input_event(1, 42, 0), input_event(1, 125, 0)]))
            try:
                server.communicate(timeout=3)
            except subprocess.TimeoutExpired:
                failures.append("lua: SUPER+SHIFT+Q did not stop the server")
        finally:
            sock.close()
    finally:
        os.close(writer)
        if server.poll() is None:
            server.terminate()
            try:
                server.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                server.kill()
                server.communicate()


def run_rules_outputs(binary, failures):
    """Lua outputs + window rules: multi-monitor canvas, float/fullscreen/monitor/workspace rules."""
    runtime = tempfile.mkdtemp(prefix="hyperblood-rules-")
    path = os.path.join(runtime, "wayland-7")
    snapshot = os.path.join(runtime, "rules.ppm")
    fifo = os.path.join(runtime, "input.fifo")
    os.mkfifo(fifo)
    cfg = os.path.join(runtime, "hyperblood.lua")
    with open(cfg, "w") as fh:
        fh.write(
            "-- outputs and window rules in the pure-Blood Lua subset\n"
            "gaps = 10\n"
            "output(\"HEADLESS-1\", 800, 600, 0, 0)\n"
            "output(\"HEADLESS-2\", \"640x480+800+0\")\n"
            "window_rule(\"float\", \"class:^floater$\")\n"
            "window_rule(\"monitor 1\", \"class:^slot$\")\n"
            "window_rule(\"fullscreen, monitor 1\", \"title:^Big$\")\n"
            "window_rule(\"workspace 2\", \"class:^away$\")\n"
            "bind(\"SUPER\", \"2\", \"workspace 2\")\n"
            "bind(\"SUPER SHIFT\", \"Q\", \"quit\")\n"
        )
    writer = os.open(fifo, os.O_RDWR | os.O_NONBLOCK)
    server = subprocess.Popen([binary, path, snapshot, "", "0,0,0,0", "", fifo, "", cfg],
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)

    def put_string(text):
        raw = text.encode() + b"\0"
        return struct.pack("<I", len(raw)) + raw + b"\0" * ((-len(raw)) % 4)

    def make_client(label, color, app_id, title, probe_outputs=False):
        """Connect, bind the globals, map one 16x16 toplevel and return its configure size."""
        sock = connect(path)
        sock.sendall(pack_msg(1, 1, struct.pack("<I", 2)))
        outputs = []
        seen = {}
        for _ in range(7):
            obj, opcode, body = read_msg(sock)
            if obj != 2 or opcode != 0:
                failures.append(f"rules: {label}: unexpected registry event {obj}.{opcode}")
                break
            name, interface, version = parse_global(body)
            seen.setdefault(interface, []).append((name, version))
            if interface == "wl_output":
                outputs.append(name)
        if outputs != [4, 40]:
            failures.append(f"rules: {label}: output globals {outputs} != [4, 40]")
        expected = {"wl_compositor": [(1, 4)], "wl_shm": [(2, 1)], "wl_seat": [(3, 7)],
                    "wl_output": [(4, 3), (40, 3)], "xdg_wm_base": [(5, 6)],
                    "zwlr_layer_shell_v1": [(6, 4)]}
        if seen != expected:
            failures.append(f"rules: {label}: globals {seen} != {expected}")
        bind(sock, 1, "wl_compositor", 4, 3)
        bind(sock, 5, "xdg_wm_base", 6, 22)
        bind_shm(sock, 2, 26, failures, label)
        if probe_outputs:
            info = {}
            for global_name, obj_id in ((4, 44), (40, 45)):
                bind(sock, global_name, "wl_output", 3, obj_id)
                events = []
                for _ in range(4):
                    o, op, body = read_msg(sock)
                    if o != obj_id:
                        failures.append(f"rules: {label}: output {global_name} event on {o}.{op}")
                        break
                    events.append((op, body))
                geo = [b for (op, b) in events if op == 0]
                mode = [b for (op, b) in events if op == 1]
                if not geo or not mode:
                    failures.append(f"rules: {label}: output {global_name} events {[op for op, _ in events]}")
                    continue
                gx, gy = struct.unpack_from("<ii", geo[0], 0)
                _, mw, mh = struct.unpack_from("<III", mode[0], 0)
                info[global_name] = (gx, gy, mw, mh)
            if info.get(4) != (0, 0, 800, 600):
                failures.append(f"rules: primary output description {info.get(4)} != (0, 0, 800, 600)")
            if info.get(40) != (800, 0, 640, 480):
                failures.append(f"rules: second output description {info.get(40)} != (800, 0, 640, 480)")
        fd = make_pool(1024)
        try:
            r, g, b = color
            os.pwrite(fd, bytes([b, g, r, 0xFF]) * 256, 0)
            pool = struct.pack("<I", 27) + struct.pack("<i", fd) + struct.pack("<i", 1024)
            send_with_fd(sock, pack_msg(26, 0, pool), fd)
        finally:
            os.close(fd)
        # One write so the server sees creation, title and app_id in the same
        # batch: the window rules are then evaluated before its first configure.
        sock.sendall(
            pack_msg(27, 0, struct.pack("<IiiiiI", 28, 0, 16, 16, 64, 0))
            + pack_msg(3, 0, struct.pack("<I", 40))
            + pack_msg(22, 2, struct.pack("<II", 41, 40))
            + pack_msg(41, 1, struct.pack("<I", 42))
            + pack_msg(42, 2, put_string(title))
            + pack_msg(42, 3, put_string(app_id))
        )
        return sock

    def commit(sock):
        sock.sendall(pack_msg(40, 1, struct.pack("<Iii", 28, 0, 0)))
        sock.sendall(pack_msg(40, 2, struct.pack("<iiii", 0, 0, 16, 16)))
        sock.sendall(pack_msg(40, 6))

    def read_configure(sock, label, timeout=3.0):
        """Drain events until the toplevel configure arrives, acking the xdg_surface configure."""
        sizes = []
        sock.settimeout(timeout)
        try:
            while True:
                obj, opcode, body = read_msg(sock)
                if (obj, opcode) == (42, 0):
                    sizes.append(struct.unpack_from("<II", body, 0))
                    break
                if (obj, opcode) == (41, 0):
                    serial = struct.unpack_from("<I", body, 0)[0]
                    sock.sendall(pack_msg(41, 4, struct.pack("<I", serial)))
        except (TimeoutError, socket.timeout):
            pass
        sock.settimeout(5.0)
        return sizes

    def snap():
        time.sleep(0.15)
        width, height, pixels = parse_ppm(snapshot)
        return width, height, pixels

    sockets = []
    try:
        if not wait_for_socket(path):
            failures.append("rules: server never created its socket")
            return
        red, green, blue, yellow, magenta = (200, 0, 0), (0, 200, 0), (0, 0, 200), (200, 200, 0), (200, 0, 200)

        # A: plain tiled window on monitor 0: 800x600 minus 10px gaps.
        a = make_client("A", red, "main", "Main", probe_outputs=True)
        sockets.append(a)
        sizes = read_configure(a, "A")
        commit(a)
        if sizes != [(780, 580)]:
            failures.append(f"rules: A configure {sizes} != [(780, 580)]")

        # B: monitor 1 rule, tiled in that monitor's area.
        b = make_client("B", green, "slot", "Slot")
        sockets.append(b)
        sizes = read_configure(b, "B")
        commit(b)
        if sizes != [(620, 460)]:
            failures.append(f"rules: B (monitor 1 rule) configure {sizes} != [(620, 460)]")

        # C: float rule: 60% of monitor 0.
        c = make_client("C", blue, "floater", "Floater")
        sockets.append(c)
        sizes = read_configure(c, "C")
        commit(c)
        if sizes != [(480, 360)]:
            failures.append(f"rules: C (float rule) configure {sizes} != [(480, 360)]")

        # D: fullscreen on monitor 1.
        d = make_client("D", yellow, "bigapp", "Big")
        sockets.append(d)
        sizes = read_configure(d, "D")
        commit(d)
        if sizes != [(640, 480)]:
            failures.append(f"rules: D (fullscreen monitor 1 rule) configure {sizes} != [(640, 480)]")

        width, height, pixels = snap()
        if (width, height) != (1440, 600):
            failures.append(f"rules: canvas {width}x{height} != 1440x600")
        else:
            for label, (x, y), want in (
                ("A on monitor 0", (15, 15), red),
                ("B on monitor 1", (820, 20), green),
                ("C floating", (165, 125), blue),
                ("D fullscreen on monitor 1", (805, 5), yellow),
            ):
                got = pixel_at(pixels, width, x, y)
                if got != want:
                    failures.append(f"rules: pixel for {label} at ({x},{y}) {got} != {want}")

        # E: workspace 2 rule holds the window off the active workspace until
        # the Super+2 binding switches.
        e = make_client("E", magenta, "away", "Away")
        sockets.append(e)
        sizes = read_configure(e, "E", timeout=0.4)
        if sizes:
            failures.append(f"rules: E (workspace 2 rule) configured on ws 1 with {sizes}")
        os.write(writer, b"".join([
            input_event(1, 125, 1), input_event(1, 3, 1),
            input_event(1, 3, 0), input_event(1, 125, 0)]))
        sizes = read_configure(e, "E", timeout=3.0)
        commit(e)
        if sizes != [(780, 580)]:
            failures.append(f"rules: E after workspace 2 switch {sizes} != [(780, 580)]")
        width, height, pixels = snap()
        if (width, height) == (1440, 600):
            got = pixel_at(pixels, width, 15, 15)
            if got != magenta:
                failures.append(f"rules: workspace 2 pixel {got} != {magenta}")

        os.write(writer, b"".join([
            input_event(1, 125, 1), input_event(1, 42, 1), input_event(1, 16, 1),
            input_event(1, 16, 0), input_event(1, 42, 0), input_event(1, 125, 0)]))
        try:
            server.communicate(timeout=3)
        except subprocess.TimeoutExpired:
            failures.append("rules: SUPER+SHIFT+Q did not stop the server")
    finally:
        for sock in sockets:
            try:
                sock.close()
            except OSError:
                pass
        os.close(writer)
        if server.poll() is None:
            server.terminate()
            try:
                server.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                server.kill()
                server.communicate()


def main():
    binary = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "display")
    runtime = tempfile.mkdtemp(prefix="hyperblood-native-")
    path = os.path.join(runtime, "wayland-9")
    snapshot = os.path.join(runtime, "frame.ppm")

    server = subprocess.Popen([binary, path, snapshot, "", "0,0,0,0", "", "", "", zero_gap_config(runtime)], stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True)
    failures = []
    try:
        if not wait_for_socket(path):
            raise SystemExit("server never created its socket")

        run_primary(path, failures)
        run_concurrent(path, failures)
        run_render(path, snapshot, failures)
        run_shell(path, snapshot, failures)
        run_global(path, failures)
        time.sleep(0.05)
        run_desktop(binary, failures)
        run_input(binary, failures)
        run_device(binary, failures)
        run_config(binary, failures)
        run_lua_config(binary, failures)
        run_rules_outputs(binary, failures)
        time.sleep(0.05)
        run_screenshot(binary, failures)
    finally:
        time.sleep(0.05)
        server.terminate()
        try:
            output = server.communicate(timeout=5)[0]
        except subprocess.TimeoutExpired:
            server.kill()
            output = server.communicate()[0]

    if failures:
        print("FAIL")
        for line in failures:
            print(f"  {line}")
        print("--- server output ---")
        print(output)
        return 1
    print("ok: registry, bind, surface, commit, sync, shm pool/buffer, two clients,"
          " shm render + snapshot, xdg_shell toplevels, layer_shell bar,"
          " exclusive zones + toplevel re-tiling, keymap fd, focus enter/leave,"
          " cross-client tiling,"
          " desktop bar/launcher/notifications, screenshot region,"
          " scripted input replay, live evdev device routing, config bindings/exec-once,"
          " Lua config keymap/exec/spawn/quit, Lua outputs/rules"
          " (float, fullscreen, monitor, workspace, multi-output canvas)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
