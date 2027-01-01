#!/usr/bin/env python3
"""Drive the native Blood Wayland server with a hand-written client.

This speaks the wire protocol directly, so it proves the server end to end
without libwayland on either side: connect, walk the registry, bind
wl_compositor, create a surface, commit it, and round-trip a sync.

    python3 test/protocol_smoke.py            # uses ./display
    python3 test/protocol_smoke.py PATH       # uses another server binary
"""

import os
import socket
import struct
import subprocess
import sys
import tempfile
import time

HEADER = struct.Struct("<IHH")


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


def wait_for_socket(path, deadline=5.0):
    end = time.time() + deadline
    while time.time() < end:
        if os.path.exists(path):
            return True
        time.sleep(0.02)
    return False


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

        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.settimeout(5.0)
        sock.connect(path)

        # wl_display.get_registry(new_id=2)
        sock.sendall(pack_msg(1, 1, struct.pack("<I", 2)))

        globals_seen = {}
        for _ in range(4):
            obj, opcode, body = read_msg(sock)
            if obj != 2 or opcode != 0:
                failures.append(f"unexpected event {obj}.{opcode} on the registry")
                break
            name, interface, version = parse_global(body)
            globals_seen[interface] = (name, version)

        expected = {"wl_compositor": (1, 4), "wl_shm": (2, 1),
                    "wl_seat": (3, 7), "wl_output": (4, 3)}
        if globals_seen != expected:
            failures.append(f"globals {globals_seen} != {expected}")

        # wl_registry.bind(1, "wl_compositor", 4, new_id=3)
        bind = struct.pack("<I", 1) + pack_string("wl_compositor")
        bind += struct.pack("<I", 4) + struct.pack("<I", 3)
        sock.sendall(pack_msg(2, 0, bind))

        # wl_compositor.create_surface(new_id=4), then commit it
        sock.sendall(pack_msg(3, 0, struct.pack("<I", 4)))
        sock.sendall(pack_msg(4, 6))

        # wl_display.sync(new_id=5) must answer with wl_callback.done
        sock.sendall(pack_msg(1, 0, struct.pack("<I", 5)))
        obj, opcode, body = read_msg(sock)
        if obj != 5 or opcode != 0:
            failures.append(f"sync replied {obj}.{opcode}, expected 5.0")
        else:
            serial = struct.unpack_from("<I", body, 0)[0]
            if serial != 5:
                failures.append(f"done serial {serial} != 5")

        # Destroying a surface frees its id without dropping the connection.
        sock.sendall(pack_msg(4, 0))
        sock.sendall(pack_msg(1, 0, struct.pack("<I", 6)))
        obj, opcode, _ = read_msg(sock)
        if (obj, opcode) != (6, 0):
            failures.append(f"sync after destroy replied {obj}.{opcode}, expected 6.0")

        # A request naming a destroyed object is a protocol error, so the server
        # must drop the client rather than answer.
        sock.sendall(pack_msg(4, 6))
        try:
            read_msg(sock)
            failures.append("server answered a request on a destroyed object")
        except (EOFError, ConnectionResetError, socket.timeout):
            pass

        sock.close()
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
    print("ok: registry, bind, surface, commit, sync")
    return 0


if __name__ == "__main__":
    sys.exit(main())
