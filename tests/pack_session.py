"""End-to-end pack switch test on loopback. No game files or external network."""
import hashlib
import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(ROOT/"tests"))

from loopback import HOST, NICK, configure, listener, play, read, send, string, var, packet
from test_pack_compile import archive, leaf, png, RED, BLUE, registry
from tools.pack_base import build
from controller.pack_bank import key_for

MODEL = "assets/demo/models/item/swatch.json"
TEXTURE = "assets/demo/textures/item/swatch.png"
ITEM = "assets/minecraft/items/compass.json"


def setup(folder):
    root = folder/"cache"
    jar = archive(folder/"synthetic.jar", {
        ITEM: {"model": leaf("demo:item/swatch")},
        MODEL: {"textures": {"layer0": "demo:item/swatch"}},
        TEXTURE: png(16, 16, RED),
        "ignored.class": b"not executable"})
    (folder/"registries.json").write_text(json.dumps({
        "minecraft:item": {"entries": {
            "minecraft:"+x["name"]: {"protocol_id": x["id"]} for x in registry()}}}))
    (folder/"blocks.json").write_text(json.dumps({"minecraft:stone": {"states": [{"id": 1}]}}))
    result = build(root, jar, folder)
    assert result["assets"] == 3
    pack = archive(folder/"overlay.zip", {
        "pack.mcmeta": {"pack": {"pack_format": 75, "description": "Fixture"}},
        TEXTURE: png(16, 16, BLUE)})
    digest = hashlib.sha1(pack.read_bytes()).hexdigest()
    # A cache hit exercises the native pack verifier without weakening the
    # public-IP policy for a local HTTP test server.
    pack.chmod(0o400)
    pack.rename(root/(digest+".pack"))
    return root, digest


def heartbeat(sock, n):
    nonce = struct.pack(">Q", n)
    send(sock, b"\x2b"+nonce)
    for _ in range(200):
        p = packet(sock)
        if p[0] == 0x1b:
            assert p[1:] == nonce
            return
    raise TimeoutError("heartbeat")


def wait_icon(video, color):
    until = time.monotonic()+10
    while time.monotonic() < until:
        video.sendall(b"F")
        status = read(video, 1)
        if status == b"F":
            pixels = read(video, 240*180*2)
            bottom = pixels[-240*24*2:]
            if bottom.count(struct.pack("=H", color)) >= 16:
                return bottom
        else:
            assert status == b"-"
        time.sleep(.04)
    raise TimeoutError(f"missing hotbar color {color:04x}")


def check(binary, root, digest):
    with listener() as server, tempfile.TemporaryFile() as events:
        video, child = socket.socketpair()
        with video, child:
            video.settimeout(5)
            env = {k:v for k,v in os.environ.items() if not k.startswith("ASTRA_")}
            cmd = [sys.executable, "-IB", str(ROOT/"tools/pack_client.py"),
                   "--client", str(binary), "--root", str(root), "--video-fd", str(child.fileno()),
                   "--", "--host", HOST, "--nick", NICK, "--port", str(server.getsockname()[1]),
                   "--allow-http-pack", "packs.example.invalid:8080"]
            proc = subprocess.Popen(cmd, env=env, pass_fds=(child.fileno(),),
                                    stdin=subprocess.PIPE, stdout=events)
            child.close()
            try:
                with server.accept()[0] as sock:
                    configure(sock, 2)
                    play(sock)
                    send(sock, b"\x6a\0\1"+var(1034)+b"\0\0")
                    heartbeat(sock, 1)
                    red = wait_icon(video, 0xf800)
                    offer = (b"\x4f"+bytes(16)+string("http://packs.example.invalid:8080/demo.zip")
                             +string(digest)+b"\0\0")
                    send(sock, offer)
                    heartbeat(sock, 2)
                    blue = wait_icon(video, 0x001f)
                    assert red != blue
                    video.sendall(b"X")
                    heartbeat(sock, 3)
                    assert wait_icon(video, 0x001f) == blue
                    send(sock, b"\x4e\0")
                    assert wait_icon(video, 0xf800) == red
                    heartbeat(sock, 4)
                    proc.stdin.write(b"STOP\n")
                    proc.stdin.flush()
                    assert proc.wait(timeout=6) == 0
            finally:
                if proc.poll() is None:
                    proc.terminate()
                    proc.wait(timeout=5)
                proc.stdin.close()
                events.seek(0)
                messages = [json.loads(line) for line in events]
                states = [m for m in messages if m.get("type") == "pack_state"]
                print("pack states:", [s["state"] for s in states])
            assert any(s.get("verified") and s["state"] == "ready" for s in states)
            assert states[-1]["state"] == "base" and "verified" not in states[-1]
            assert messages[-1]["reason"] == "user"


if __name__ == "__main__":
    if not __debug__ or len(sys.argv) != 2:
        sys.exit("usage: python3 -IB tests/pack_session.py PATH_TO_ASTRA_IDLE")
    with tempfile.TemporaryDirectory() as tmp:
        root, digest = setup(Path(tmp))
        marker = root/"BANK1"/key_for([digest])/"ready.json"
        check(Path(sys.argv[1]), root, digest)
        saved = marker.stat().st_mtime_ns
        check(Path(sys.argv[1]), root, digest)
        assert marker.stat().st_mtime_ns == saved
    print("PASS: automatic conversion, hotbar override, preview reopen, pop and cache reuse")
