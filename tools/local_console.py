"""Serve one Astra session on IPv4 loopback. Use only with trusted local users."""
import argparse
from array import array
from collections import deque
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import secrets
import signal
import socket
import subprocess
import sys
import threading


ROOT = Path(__file__).resolve().parents[1]
HOST = "127.0.0.1"
FILES = {"/": "index.html", "/index.html": "index.html", "/app.js": "app.js",
         "/style.css": "style.css"}
TYPES = {"index.html": "text/html", "app.js": "text/javascript", "style.css": "text/css"}
FRAMES = {240: b"F", 480: b"H", 960: b"U"}
SCHEMAS = {"/api/quick": {"x", "y", "button", "revision"},
           "/api/state": set(), "/api/release": set(), "/api/frame": {"width"},
           "/api/input": {"fields"}, "/api/chat": {"text"}}


def input_line(fields):
    if (not isinstance(fields, list) or len(fields) != 8 or
            any(type(value) is not int for value in fields)):
        raise ValueError
    keys, dx, dy, slot, action, x, y, click = fields
    if (keys & ~0x9fff or abs(dx) > 2400 or abs(dy) > 1200 or
            not -1 <= slot <= 8 or not 0 <= action <= 3 or not -1 <= click <= 1 or
            not ((x == y == click == -1) or (0 <= x < 240 and 0 <= y < 180))):
        raise ValueError
    return "INPUT " + " ".join(map(str, fields))


class Session:
    def __init__(self, process, video):
        self.process = process
        self.video = video
        self.lock = threading.Lock()
        self.video_lock = threading.Lock()
        self.events = deque(maxlen=80)
        self.state = dict(online=False, ready=False, menu=False, slot=None, status="starting", stats={})
        self.sequence = 0
        self.ended = False
        self.view = self.serial = self.revision = 0
        self.offer = (0, 0)
        os.set_blocking(process.stdin.fileno(), False)
        video.settimeout(4)

    def update(self, event):
        kind = event.get("type")
        state = self.state
        if kind == "merchant" and self.view and event.get("view") == self.view:
            self.offer = (event["window"], event["revision"])
            self.revision += 1
        elif kind == "end":
            self.ended = True
            state.update(status=event.get("reason", "ended"), online=False, ready=False,
                         menu=False, slot=None, stats={})
        elif kind == "stats":
            state["stats"] = {k: v for k, v in event.items() if type(v) in (int, bool)}
            if event.get("phase") == 2:
                state.update(online=True, status="play")
                if event.get("columns", 0):
                    state["ready"] = True
        elif kind == "control_error":
            self.events.append("control_error")
        elif kind == "notice":
            name, message = event.get("name"), event.get("message")
            if not isinstance(message, str):
                return
            if name in ("STAGE", "LOGIN", "RESPAWN"):
                self.revision += 1
                self.offer = (0, 0)
                stage = message if name == "STAGE" else "play"
                state.update(status=stage, online=stage == "play", ready=False, menu=False, slot=None, stats={})
            elif name == "LOADED":
                state.update(online=True, ready=True, status="play")
            elif name == "HELD_ITEM":
                slot = message.partition(" ")[0]
                if len(slot) == 1 and slot in "012345678":
                    state["slot"] = int(slot)
            elif name == "MENU":
                self.serial = (self.serial + 1) & 0xffffffff
                self.revision += 1
                self.offer = (0, 0)
                state["menu"] = message == "1"
            elif name in ("CHAT", "SYSTEM", "TEXT", "ACTION", "TITLE", "FEEDBACK",
                          "ITEM_RESULT", "MENU_ERROR", "TALK_ERROR", "TALK_SENT"):
                self.events.append(f"{name}: {message[:1024]}")

    def read_events(self):
        try:
            for line in self.process.stdout:
                try:
                    event = json.loads(line)
                except (ValueError, RecursionError):
                    continue
                if isinstance(event, dict):
                    with self.lock:
                        if not self.ended:
                            self.update(event)
        finally:
            with self.lock:
                if not self.ended:
                    self.update({"type": "end", "reason": "disconnected"})

    def snapshot(self):
        with self.lock:
            result = dict(self.state, events=list(self.events))
            self.events.clear()
            return result

    def write(self, line):
        # Single short write under lock. A stalled child must not block HTTP.
        data = (line + "\n").encode()
        if self.ended or self.process.stdin.closed:
            raise OSError
        if os.write(self.process.stdin.fileno(), data) != len(data):
            self.process.stdin.close()  # Never append to a truncated command.
            raise OSError

    def control(self, path, body):
        with self.lock:
            if path == "/api/input":
                self.write(input_line(body["fields"]))
            elif path == "/api/quick":
                x, y, button, revision = (body[k] for k in ("x", "y", "button", "revision"))
                if (any(type(v) is not int for v in (x, y, button, revision)) or
                        not 0 <= x < 240 or not 0 <= y < 180 or button not in (2, 3)):
                    raise ValueError
                if not self.view or not self.state["menu"] or revision != self.revision:
                    return False
                window, price = self.offer
                self.sequence += 1
                self.write(f"QUICK {self.view} {self.serial} {x} {y} {button} "
                           f"{window} {price} {self.sequence}")
            elif path == "/api/chat":
                text = body["text"]
                if (not isinstance(text, str) or not text.strip()
                        or not text.isprintable() or "§" in text or len(text.encode("utf-16-le")) > 512):
                    raise ValueError
                if text == "/" or text.startswith("/ "):
                    raise ValueError
                epoch = self.state["stats"].get("lobby_epoch")
                if not self.state["online"] or type(epoch) is not int:
                    return False
                self.sequence += 1
                self.write(f"TALK {self.sequence} {epoch} {text}")
            elif path == "/api/release":
                self.write("RELEASE")
        if path == "/api/release":
            self.preview(None)
        return True

    def preview(self, width):
        # X has no reply. Never resume a stream after a partial frame.
        with self.video_lock:
            try:
                with self.lock:
                    if width is None:
                        self.view = 0
                        self.offer = (0, 0)
                        self.revision += 1
                    elif not self.view:
                        self.view = secrets.randbelow(0xffffffff) + 1
                        self.revision += 1
                        self.video.sendall(b"V" + self.view.to_bytes(4, "little"))
                    stamp = self.revision if self.state["menu"] else -1
                if width is None:
                    self.video.sendall(b"X")
                    return
                opcode = FRAMES[width]
                self.video.sendall(opcode)
                status = self.video.recv(1)
                if status == b"-":
                    return
                if status != opcode:
                    raise OSError
                pixels = bytearray(width * (width * 3 // 4) * 2)
                remaining = memoryview(pixels)
                while remaining:
                    count = self.video.recv_into(remaining)
                    if not count:
                        raise OSError
                    remaining = remaining[count:]
                if sys.byteorder != "little":
                    words = array("H", pixels)
                    words.byteswap()
                    pixels = words.tobytes()
                return pixels, stamp
            except OSError:
                self.video.close()
                raise


class Console(ThreadingHTTPServer):
    address_family = socket.AF_INET

    def __init__(self, port, session, web=ROOT / "web"):
        self.session = session
        self.web = web
        self.token = secrets.token_hex(32)
        super().__init__((HOST, port), Handler)
        self.host = f"{HOST}:{self.server_port}" if self.server_port != 80 else HOST
        self.origin = "http://" + self.host

    def get_request(self):
        conn, addr = super().get_request()
        conn.settimeout(5)
        return conn, addr


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def reply(self, code, data=b"", mime="application/json", width=None, stamp=-1):
        if isinstance(data, dict):
            data = json.dumps(data).encode()
        self.send_response(code)
        self.send_header("Content-Type", mime)
        if code != 204:
            self.send_header("Content-Length", str(len(data)))
        if width:
            self.send_header("X-Width", str(width))
            self.send_header("X-Menu-Revision", str(stamp))
        self.send_header("Cache-Control", "no-store")
        self.send_header("Referrer-Policy", "same-origin")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Cross-Origin-Resource-Policy", "same-origin")
        self.send_header("Content-Security-Policy", "default-src 'none'; script-src 'self'; "
                         "style-src 'self'; connect-src 'self'; img-src 'self' data:; "
                         "frame-ancestors 'none'; base-uri 'none'; form-action 'none'")
        self.end_headers()
        if data:
            self.wfile.write(data)

    def error(self, code):
        self.reply(code, {"error": self.responses[code][0]})

    def allowed(self, post=False):
        headers = self.headers
        origin = headers.get_all("Origin", [])
        if (headers.get_all("Host") != [self.server.host] or
                (post or origin) and origin != [self.server.origin] or
                headers.get("Sec-Fetch-Site", "none") not in ("none", "same-origin")):
            return False
        if not post:
            return True
        tokens = headers.get_all("X-Astra-Token", [])
        return len(tokens) == 1 and secrets.compare_digest(tokens[0].encode(), self.server.token.encode())

    def do_GET(self):
        if not self.allowed():
            return self.error(403)
        name = FILES.get(self.path)
        if not name:
            return self.error(404)
        path = self.server.web / name
        if path.is_symlink() or not path.is_file():
            return self.error(404)
        data = path.read_bytes()
        if name == "index.html":
            data = data.replace(b"__ASTRA_TOKEN__", self.server.token.encode())
        self.reply(200, data, TYPES[name] + "; charset=utf-8")

    def do_POST(self):
        if not self.allowed(True):
            return self.error(403)
        if self.path not in SCHEMAS:
            return self.error(404)
        if (len(self.headers.get_all("Content-Type", [])) != 1 or
                self.headers.get_content_type() != "application/json"):
            return self.error(415)
        lengths = self.headers.get_all("Content-Length", [])
        if ("Transfer-Encoding" in self.headers or len(lengths) != 1 or
                not lengths[0].isascii() or not lengths[0].isdigit()):
            return self.error(400)
        if len(lengths[0]) > 4 or int(lengths[0]) > 4096:
            return self.error(413)
        data = self.rfile.read(int(lengths[0]))
        session = self.server.session
        try:
            body = json.loads(data.decode())
            if (len(data) != int(lengths[0]) or not isinstance(body, dict)
                    or body.keys() != SCHEMAS[self.path]):
                return self.error(400)
            if self.path == "/api/state":
                return self.reply(200, session.snapshot())
            if self.path == "/api/frame":
                width = body["width"]
                if type(width) is not int or width not in FRAMES:
                    return self.error(400)
                frame = session.preview(width)
                if frame is None:
                    return self.reply(204)
                return self.reply(200, frame[0], "application/octet-stream", width, frame[1])
            if not session.control(self.path, body):
                return self.error(409)
        except (ValueError, RecursionError):
            return self.error(400)
        except OSError:
            return self.error(503)
        self.reply(200, {"ok": True})


def command(args, fd):
    cmd = [str(args.client.absolute()), "--video-fd", str(fd)]
    if args.pack_root:
        cmd = [sys.executable, "-IB", str(ROOT / "tools/pack_client.py"),
               "--root", str(args.pack_root.absolute()), "--client", *cmd, "--"]
    cmd.extend(["--host", args.host, "--nick", args.nick, "--private-dialogs"])
    if args.port:
        cmd.extend(["--port", str(args.port)])
    if args.cache:
        cmd.extend(["--preview-cache-mib", {"low": "0", "performance": "4"}.get(args.cache, args.cache)])
    if args.adaptive_chunks:
        cmd.append("--adaptive-chunks")
    return cmd


@contextmanager
def launch(args):
    parent, child = socket.socketpair()
    with parent, child:
        env = {k: v for k, v in os.environ.items() if not k.startswith("ASTRA_")}
        fd = child.fileno()
        with subprocess.Popen(command(args, fd), pass_fds=(fd,), env=env,
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=subprocess.DEVNULL) as proc:
            child.close()
            session = Session(proc, parent)
            session.state["cache_mib"] = int({"performance": 4, "low": 0}.get(args.cache, args.cache or 0))
            reader = threading.Thread(target=session.read_events, daemon=True)
            reader.start()
            try:
                yield session
            finally:
                # EOF requests a normal stop, including through pack_client.
                with session.lock:
                    proc.stdin.close()
                try:
                    proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    proc.terminate()
                    try:
                        proc.wait(timeout=4)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                reader.join(timeout=1)


def parse_args(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--client", type=Path, required=True)
    parser.add_argument("--host", required=True, help="Game host")
    parser.add_argument("--nick", required=True)
    parser.add_argument("--port", type=int, help="Game port")
    parser.add_argument("--listen", type=int, default=8767, help="Loopback HTTP port")
    parser.add_argument("--cache", help="Extra preview memory in MiB (low: 0, performance: 4). Released on stop.",
                        choices=["low", "performance", *map(str, range(1, 17))])
    parser.add_argument("--adaptive-chunks", action="store_true")
    parser.add_argument("--pack-root", type=Path, help="Initialized private pack cache")
    args = parser.parse_args(argv)
    if not 0 <= args.listen <= 65535 or (args.port is not None and not 1 <= args.port <= 65535):
        parser.error("invalid port")
    if any(not s or s.startswith("-") or "*" in s for s in (args.host, args.nick)):
        parser.error("invalid game host or nickname")
    return args


def main():
    args = parse_args()
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    try:
        with Console(args.listen, None) as server, launch(args) as session:
            server.session = session
            print(server.origin + "/", flush=True)
            server.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
