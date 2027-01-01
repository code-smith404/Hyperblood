#!/usr/bin/env python3
"""Drive the native Blood Wayland server with a hand-written client.

This speaks the wire protocol directly, so it proves the server end to end
without libwayland on either side: connect, walk the registry, bind
wl_compositor, create a surface, commit it, round-trip a sync, pass a shared
memory descriptor over SCM_RIGHTS, create/resize/destroy a wl_shm pool and a
wl_buffer, and serve two clients at once. Protocol errors (a request naming a
destroyed object, a buffer outside its pool, a pool without a descriptor) must
drop the offending client without disturbing the others.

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
    for _ in range(4):
        obj, opcode, body = read_msg(sock)
        if obj != 2 or opcode != 0:
            failures.append(f"{label}: unexpected event {obj}.{opcode} on the registry")
            break
        name, interface, version = parse_global(body)
        globals_seen[interface] = (name, version)
    expected = {"wl_compositor": (1, 4), "wl_shm": (2, 1),
                "wl_seat": (3, 7), "wl_output": (4, 3)}
    if globals_seen != expected:
        failures.append(f"{label}: globals {globals_seen} != {expected}")
    return globals_seen


def bind(sock, name, interface, version, new_id):
    body = struct.pack("<I", name) + pack_string(interface)
    body += struct.pack("<I", version) + struct.pack("<I", new_id)
    sock.sendall(pack_msg(2, 0, body))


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
        bind(sock, 2, "wl_shm", 1, 7)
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
        bind(b, 2, "wl_shm", 1, 33)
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
            bind(c, 2, "wl_shm", 1, 40)
            c.sendall(pack_msg(40, 0, struct.pack("<Iii", 41, 0, 64)))
            expect_dropped(c, failures, "fd-less create_pool")
        finally:
            c.close()

        # A buffer larger than its pool is refused on a fresh client.
        d = connect(path)
        try:
            bind_registry(d, failures, "client D")
            bind(d, 2, "wl_shm", 1, 42)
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


def main():
    binary = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "display")
    runtime = tempfile.mkdtemp(prefix="hyperblood-native-")
    path = os.path.join(runtime, "wayland-9")

    server = subprocess.Popen([binary, path], stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True)
    failures = []
    try:
        if not wait_for_socket(path):
            raise SystemExit("server never created its socket")

        run_primary(path, failures)
        run_concurrent(path, failures)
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
    print("ok: registry, bind, surface, commit, sync, shm pool/buffer, two clients")
    return 0


if __name__ == "__main__":
    sys.exit(main())
