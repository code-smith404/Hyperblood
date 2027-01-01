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


def read_msg(sock):
    obj, opcode, size = HEADER.unpack(read_exact(sock, 8))
    body = read_exact(sock, size - 8) if size > 8 else b""
    return obj, opcode, body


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

        # wl_seat 7: capabilities (0, no input devices yet), name.
        bind(sock, 3, "wl_seat", 7, 21)
        obj, opcode, body = read_msg(sock)
        if (obj, opcode) != (21, 0) or struct.unpack_from("<I", body, 0)[0] != 0:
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

        # Second toplevel: column 1 of 2, 640 wide at x=640.
        sock.sendall(pack_msg(3, 0, struct.pack("<I", 50)))
        sock.sendall(pack_msg(22, 2, struct.pack("<II", 51, 50)))
        sock.sendall(pack_msg(51, 1, struct.pack("<I", 52)))
        obj, opcode, body = read_msg(sock)
        if (obj, opcode) != (52, 0):
            failures.append(f"shell: expected toplevel configure on 52, got {obj}.{opcode}")
            return
        w, h, n = struct.unpack_from("<III", body, 0)
        if (w, h) != (640, 720):
            failures.append(f"shell: second toplevel configure {(w, h)} != (640, 720)")
        obj, opcode, body = read_msg(sock)
        if (obj, opcode) != (51, 0):
            failures.append(f"shell: expected xdg_surface configure on 51, got {obj}.{opcode}")
            return
        serial = struct.unpack_from("<I", body, 0)[0]
        sock.sendall(pack_msg(51, 4, struct.pack("<I", serial)))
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
    finally:
        sock.close()


def main():
    binary = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "display")
    runtime = tempfile.mkdtemp(prefix="hyperblood-native-")
    path = os.path.join(runtime, "wayland-9")
    snapshot = os.path.join(runtime, "frame.ppm")

    server = subprocess.Popen([binary, path, snapshot], stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True)
    failures = []
    try:
        if not wait_for_socket(path):
            raise SystemExit("server never created its socket")

        run_primary(path, failures)
        run_concurrent(path, failures)
        run_render(path, snapshot, failures)
        run_shell(path, snapshot, failures)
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
          " shm render + snapshot, xdg_shell toplevels, layer_shell bar")
    return 0


if __name__ == "__main__":
    sys.exit(main())
