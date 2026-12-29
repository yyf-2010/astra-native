"""Black-box check for astra-idle. Only ephemeral loopback ports and fake data."""
from contextlib import contextmanager
import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time

HOST = "127.0.0.1"
NICK = "LocalReader"


def var(n):
    assert 0 <= n < (1 << 31)
    return bytes([n]) if n < 128 else bytes([128 | (n & 127)]) + var(n >> 7)


def string(value):
    data = value.encode()
    return var(len(data)) + data


def read(sock, length):
    data = bytearray()
    while len(data) < length:
        part = sock.recv(length - len(data))
        if not part:
            raise EOFError("unexpected end of stream")
        data.extend(part)
    return bytes(data)


def packet(sock):
    size = 0
    for i in range(5):
        x = read(sock, 1)[0]
        size |= (x & 127) << (7 * i)
        if x < 128:
            assert 0 < size <= 65536
            return read(sock, size)
    raise ValueError("invalid length")


def send(sock, data):
    sock.sendall(var(len(data)) + data)


def receive_id(sock, expected):
    for _ in range(120):
        data = packet(sock)
        if data[0] == expected:
            return data[1:]
        assert data[0] in (0, 0x0c, 0x1d, 0x1e, 0x1f, 0x20, 0x2a)
    raise TimeoutError("expected packet not received")


def listener():
    sock = socket.socket()
    sock.bind((HOST, 0))
    sock.settimeout(5)
    sock.listen()
    return sock


@contextmanager
def client(server, *args):
    port = str(server.getsockname()[1])
    with tempfile.TemporaryDirectory() as root:
        parent, child = socket.socketpair()
        with parent, child:
            parent.settimeout(5)
            env = {k: v for k, v in os.environ.items() if not k.startswith("ASTRA_")}
            env["ASTRA_PACK_DIR"] = root
            proc = subprocess.Popen(
                [sys.argv[1], "--nick", NICK, "--host", HOST, "--port", port,
                 "--video-fd", str(child.fileno()), *args],
                pass_fds=(child.fileno(),), env=env, stdin=subprocess.PIPE,
                stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            child.close()
            try:
                yield proc, parent
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.communicate()


def finish(proc, reason):
    if reason == "user":
        proc.stdin.write(b"STOP\n")
        proc.stdin.flush()
    # communicate() closes stdin, which is itself a request for a user stop.
    # Wait for the expected end event before draining this small fixture's pipes.
    proc.wait(timeout=5)
    output, errors = proc.communicate(timeout=5)
    assert not errors, errors[:300]
    events = [json.loads(line) for line in output.splitlines()]
    last = events[-1]
    assert last["type"] == "end" and last["reason"] == reason, last
    assert proc.returncode == (0 if reason == "user" else 1)
    assert b"demo-cookie" not in output
    return last


def configure(sock, intention):
    sock.settimeout(4)
    hello = packet(sock)
    assert hello == (b"\0" + var(774) + string(HOST) +
                     struct.pack(">H", sock.getsockname()[1]) + bytes([intention]))
    assert packet(sock).startswith(b"\0" + string(NICK))
    send(sock, b"\2" + bytes(16) + string(NICK) + b"\0")
    assert packet(sock) == b"\3"
    assert packet(sock)[0] == 0
    assert packet(sock)[0] == 2


def play(sock):
    dim = string("example:world")
    registry = b"\7" + string("minecraft:dimension_type") + b"\1" + dim + b"\1\x0a"
    for name, n in ((b"min_y", 0), (b"height", 16)):
        registry += b"\3" + struct.pack(">H", len(name)) + name + struct.pack(">i", n)
    send(sock, registry + b"\0")
    send(sock, b"\3")
    assert packet(sock) == b"\3"
    send(sock, b"\x30\0\0\0\1\0\1" + dim + b"\1\3\3\0\1\0\0" + dim +
         bytes(8) + b"\3\xff\0\0\0\0\x3f\0")
    send(sock, b"\x5c\0\0")
    send(sock, b"\x2c" + bytes(9) + b"\6" + bytes(13))
    send(sock, b"\x46\1" + struct.pack(">6d2fI", 1, 6, 1, 0, 0, 0, 0, 0, 0))
    assert receive_id(sock, 0x2b) == b""


def frame(video):
    # F is the raw 240 x 180 RGB565 request. The first draw may need time.
    until = time.monotonic() + 4
    while time.monotonic() < until:
        video.sendall(b"F")
        status = read(video, 1)
        if status == b"F":
            pixels = read(video, 240 * 180 * 2)
            assert len(set(pixels)) > 1
            video.sendall(b"X")  # Release the preview without ending play.
            return
        assert status == b"-"
        time.sleep(0.03)
    raise TimeoutError("no preview")


def smoke():
    with listener() as server, client(server) as (proc, video), server.accept()[0] as sock:
        configure(sock, 2)
        play(sock)
        for check in (b"before01", b"after002"):
            send(sock, b"\x2b" + check)
            assert receive_id(sock, 0x1b) == check
            if check == b"before01":
                frame(video)
        assert finish(proc, "user")["heartbeats"] >= 2


def handoff(allowed):
    with listener() as server, listener() as target:
        port = target.getsockname()[1]
        args = ("--allow-transfer", f"{HOST}:{port}") if allowed else ()
        with client(server, *args) as (proc, _), server.accept()[0] as sock:
            configure(sock, 2)
            key = string("example:route")
            send(sock, b"\x0a" + key + string("demo-cookie"))
            send(sock, b"\x0b" + string(HOST) + var(port))
            if not allowed:
                finish(proc, "transfer-requires-user")
                return
            with target.accept()[0] as other:
                configure(other, 3)
                send(other, b"\0" + key)
                assert packet(other) == b"\1" + key + b"\1" + string("demo-cookie")
                # Even a second exact match cannot chain further transfers.
                send(other, b"\x0b" + string(HOST) + var(port))
                finish(proc, "transfer-requires-user")


if __name__ == "__main__":
    if not __debug__ or len(sys.argv) != 2:
        sys.exit("usage: python3 -IB tests/loopback.py PATH_TO_ASTRA_IDLE")
    smoke()
    handoff(False)
    handoff(True)
    print("PASS: protocol 774, terrain, keepalive, preview, release, shutdown and one-hop pins")
