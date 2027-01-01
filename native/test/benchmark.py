#!/usr/bin/env python3
"""Headless benchmark for the native Blood server.

Measures what the migration ledger compares against the wlroots baseline:
idle memory (VmRSS, PSS, anonymous) and idle CPU with the server sitting in
its poll loop, then memory with one 1280x720 shm client attached and the
commit throughput of full-frame wl_surface commits over the wire.

No DRM device, GPU or input hardware is touched: the server composites into
its software output exactly like protocol_smoke.py exercises, just without a
PPM snapshot (so every commit is the blit itself, not a disk write).

    python3 test/benchmark.py            # uses ./display
    python3 test/benchmark.py PATH       # uses another server binary
"""

import os
import socket
import struct
import subprocess
import sys
import tempfile
import time
import array

HEADER = struct.Struct("<IHH")
SCM_RIGHTS = 1
SOL_SOCKET = 1
PAGE = os.sysconf("SC_PAGE_SIZE")
CLK_TCK = os.sysconf("SC_CLK_TCK")

WIDTH = 1280
HEIGHT = 720
STRIDE = WIDTH * 4
POOL_SIZE = STRIDE * HEIGHT


def pack_msg(obj, opcode, body=b""):
    return HEADER.pack(obj, opcode, 8 + len(body)) + body


def pack_string(text):
    raw = text.encode() + b"\0"
    return struct.pack("<I", len(raw)) + raw + b"\0" * ((-len(raw)) % 4)


def read_msg(sock):
    header = b""
    while len(header) < 8:
        chunk = sock.recv(8 - len(header))
        if not chunk:
            raise EOFError("server closed the connection")
        header += chunk
    obj, opcode, size = HEADER.unpack(header)
    body = b""
    while len(body) < size - 8:
        chunk = sock.recv(size - 8 - len(body))
        if not chunk:
            raise EOFError("server closed the connection")
        body += chunk
    return obj, opcode, body


def wait_for_socket(path, deadline=5.0):
    end = time.time() + deadline
    while time.time() < end:
        if os.path.exists(path):
            return True
        time.sleep(0.02)
    return False


def proc_status(pid):
    out = {}
    with open(f"/proc/{pid}/status") as fh:
        for line in fh:
            key, _, rest = line.partition(":")
            if key in ("VmRSS", "VmHWM", "VmSize"):
                out[key] = int(rest.split()[0]) / 1024.0
    return out


def smaps_rollup(pid):
    out = {}
    with open(f"/proc/{pid}/smaps_rollup") as fh:
        for line in fh:
            key, _, rest = line.partition(":")
            if key in ("Rss", "Pss", "Pss_Anon", "Private_Clean", "Private_Dirty",
                       "Shared_Clean", "Shared_Dirty", "Anonymous"):
                out[key] = int(rest.split()[0]) / 1024.0
    return out


def cpu_ticks(pid):
    with open(f"/proc/{pid}/stat") as fh:
        data = fh.read()
    # The comm field may contain spaces and parentheses; split after the ')'
    # that closes it, then index utime and stime (fields 14 and 15).
    tail = data[data.rindex(")") + 2:].split()
    return int(tail[11]) + int(tail[12])


def bind(sock, name, interface, version, new_id):
    body = struct.pack("<I", name) + pack_string(interface)
    body += struct.pack("<I", version) + struct.pack("<I", new_id)
    sock.sendall(pack_msg(2, 0, body))


def sync(sock, new_id):
    sock.sendall(pack_msg(1, 0, struct.pack("<I", new_id)))
    while True:
        obj, opcode, _ = read_msg(sock)
        if (obj, opcode) == (new_id, 0):
            return


def measure_idle(pid, seconds=3.0):
    rss0 = proc_status(pid)
    sm0 = smaps_rollup(pid)
    tick0 = cpu_ticks(pid)
    time.sleep(seconds)
    tick1 = cpu_ticks(pid)
    rss1 = proc_status(pid)
    sm1 = smaps_rollup(pid)
    used = (tick1 - tick0) / CLK_TCK
    return {
        "seconds": seconds,
        "rss": rss1["VmRSS"],
        "pss": sm1["Pss"],
        "anon": sm1["Anonymous"],
        "private_dirty": sm1["Private_Dirty"],
        "cpu_percent": used / seconds * 100.0,
        "cpu_ticks": tick1 - tick0,
        "before": (rss0["VmRSS"], sm0["Pss"]),
    }


def run_client(path, frames):
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.settimeout(30.0)
    sock.connect(path)
    sock.sendall(pack_msg(1, 1, struct.pack("<I", 2)))
    for _ in range(6):
        read_msg(sock)
    bind(sock, 1, "wl_compositor", 4, 3)
    sock.sendall(pack_msg(3, 0, struct.pack("<I", 4)))  # surface
    bind(sock, 2, "wl_shm", 1, 5)
    for _ in range(2):
        read_msg(sock)
    fd = os.memfd_create("hyperblood-bench")
    os.ftruncate(fd, POOL_SIZE)
    try:
        send = pack_msg(5, 0, struct.pack("<I", 6) + struct.pack("<i", fd) + struct.pack("<i", POOL_SIZE))
        fds = array.array("i", [fd])
        sock.sendmsg([send], [(SOL_SOCKET, SCM_RIGHTS, fds)])
    finally:
        os.close(fd)
    sock.sendall(pack_msg(6, 0, struct.pack("<IiiiiI", 7, 0, WIDTH, HEIGHT, STRIDE, 0)))
    # Attach the buffer once; later commits re-attach so every frame is a
    # full-frame composite of the same pixels.
    attach = pack_msg(4, 1, struct.pack("<Iii", 7, 0, 0))
    damage = pack_msg(4, 2, struct.pack("<iiii", 0, 0, WIDTH, HEIGHT))
    commit = pack_msg(4, 6)
    sync(sock, 8)

    # Warm up: one full commit so the pool mapping and buffer are live.
    sock.sendall(attach + damage + commit)
    sync(sock, 9)

    start = time.perf_counter()
    for _ in range(frames):
        sock.sendall(attach + damage + commit)
    sync(sock, 10)
    elapsed = time.perf_counter() - start
    sock.close()
    return elapsed


def main():
    exe = sys.argv[1] if len(sys.argv) > 1 else "./display"
    frames = int(sys.argv[2]) if len(sys.argv) > 2 else 200
    workdir = tempfile.mkdtemp(prefix="hyperblood-bench-")
    path = os.path.join(workdir, "wayland-0")
    proc = subprocess.Popen([exe, path], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    try:
        if not wait_for_socket(path):
            print("FAIL: server did not create its socket")
            return 1
        idle = measure_idle(proc.pid, 3.0)
        print("native server, headless software output, no clients")
        print(f"  VmRSS            {idle['rss']:.2f} MiB")
        print(f"  PSS              {idle['pss']:.2f} MiB")
        print(f"  anonymous        {idle['anon']:.2f} MiB")
        print(f"  private dirty    {idle['private_dirty']:.2f} MiB")
        print(f"  idle CPU         {idle['cpu_percent']:.2f}% of one core"
              f" ({idle['cpu_ticks']} ticks in {idle['seconds']:.0f} s)")

        elapsed = run_client(path, frames)
        with_buf = proc_status(proc.pid)
        sm_with = smaps_rollup(proc.pid)
        print(f"one 1280x720 ARGB8888 wl_shm client, {frames} full-frame commits")
        print(f"  VmRSS            {with_buf['VmRSS']:.2f} MiB (peak {with_buf['VmHWM']:.2f} MiB)")
        print(f"  PSS              {sm_with['Pss']:.2f} MiB")
        print(f"  anonymous        {sm_with['Anonymous']:.2f} MiB")
        print(f"  commits          {frames / elapsed:.0f}/s ({elapsed * 1000:.0f} ms total,"
              f" {elapsed / frames * 1e6:.1f} us each)")
        print()
        print("wlroots 0.15 baseline (docs/native-migration.md, 1 output, no clients):")
        print("  VmRSS 11.8 MiB, PSS 10.0 MiB, private anonymous 1.6 MiB, idle CPU 0.2%")
        return 0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=2)
        except subprocess.TimeoutExpired:
            proc.kill()
        output = proc.stdout.read() if proc.stdout else ""
        for line in output.splitlines():
            if line.strip():
                print(f"  server: {line}")


if __name__ == "__main__":
    sys.exit(main())
