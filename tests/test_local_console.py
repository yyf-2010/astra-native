"""Offline only. Optionally run with ASTRA_TEST_CLIENT pointing to astra-idle."""
from contextlib import ExitStack
from http.client import HTTPConnection
import io
import json
import os
from pathlib import Path
import socket
import sys
from tempfile import TemporaryDirectory
import threading
import time
from types import SimpleNamespace
import unittest


ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT), str(ROOT / "tests")]
import loopback
from tools import local_console as console


def args(*extra):
    return console.parse_args(["--client", "astra-idle", "--host", loopback.HOST,
                               "--nick", loopback.NICK, "--listen", "0", *extra])


class HTTPTest(unittest.TestCase):
    def setUp(self):
        self.stack = ExitStack()
        self.addCleanup(self.stack.close)
        self.web = Path(self.stack.enter_context(TemporaryDirectory()))
        for name in console.TYPES:
            (self.web / name).write_text("__ASTRA_TOKEN__" if name == "index.html" else name)

    def serve(self, session):
        server = self.stack.enter_context(console.Console(0, session, self.web))
        thread = threading.Thread(target=server.serve_forever, args=(0.02,))
        thread.start()
        self.addCleanup(thread.join)
        self.addCleanup(server.shutdown)
        self.assertEqual(server.server_address[0], "127.0.0.1")
        self.server = server
        token = self.request("/", method="GET").decode()
        self.assertEqual(token, server.token)
        self.headers = {"Origin": server.origin, "X-Astra-Token": token,
                        "Content-Type": "application/json"}

    def request(self, path, body=None, status=200, method="POST", headers=None):
        conn = HTTPConnection(*self.server.server_address, timeout=5)
        try:
            if headers is None:
                headers = self.headers if method == "POST" else {}
            payload = body if isinstance(body, bytes) else json.dumps({} if body is None else body)
            conn.request(method, path, payload if method == "POST" else None, headers)
            response = conn.getresponse()
            data = response.read()
            self.assertEqual(response.status, status, path)
            self.assertIsNone(response.getheader("Access-Control-Allow-Origin"))
            self.assertEqual(response.getheader("Cache-Control"), "no-store")
            self.assertIn("script-src 'self'", response.getheader("Content-Security-Policy"))
            if path == "/api/frame" and status == 200:
                self.assertEqual(response.getheader("X-Width"), str(body["width"]))
            return data
        finally:
            conn.close()

    def state(self):
        return json.loads(self.request("/api/state"))


class Synthetic(HTTPTest):
    def setUp(self):
        super().setUp()
        parent, self.peer = socket.socketpair()
        self.stack.enter_context(parent)
        self.stack.enter_context(self.peer)
        self.peer.settimeout(3)
        read, write = os.pipe()
        self.lines = self.stack.enter_context(os.fdopen(read, "rb"))
        proc = SimpleNamespace(stdin=self.stack.enter_context(os.fdopen(write, "wb")))
        self.session = console.Session(proc, parent)
        self.serve(self.session)

    def test_boundary(self):
        for key, value in (("Host", "localhost"), ("Origin", "null"),
                           ("Origin", self.server.origin + ".invalid"),
                           ("X-Astra-Token", "bad"), ("Sec-Fetch-Site", "cross-site")):
            self.request("/api/state", status=403, headers={**self.headers, key: value})
        for key in ("Origin", "X-Astra-Token"):
            headers = {k: v for k, v in self.headers.items() if k != key}
            self.request("/api/state", status=403, headers=headers)
        self.request("/", method="GET", headers={"Host": "bad.invalid"}, status=403)
        self.request("/", method="GET", headers={"Origin": "null"}, status=403)
        self.request("/api/state", headers={**self.headers, "Content-Type": "text/plain"}, status=415)
        self.request("/api/state", b"x" * 4097, 413)
        self.request("/api/state", b"\xff", 400)
        self.request("/api/state", {"extra": 1}, 400)
        self.request("/api/command", {"line": "STOP"}, 404)
        for path in ("/api/state", "/../index.html", "/%2e%2e/app.js", "/tools/local_console.py"):
            self.request(path, method="GET", status=404)
        for path in ("/index.html", "/app.js", "/style.css"):
            self.request(path, method="GET")
        (self.web / "app.js").unlink()
        (self.web / "app.js").symlink_to("index.html")
        self.request("/app.js", method="GET", status=404)

    def test_input_chat_epoch_and_release(self):
        for text in ("hello", "/help"):
            self.request("/api/chat", {"text": text}, 409)
        self.session.update(dict(type="stats", phase=2, columns=1, lobby_epoch=7))
        for text in ("", " ", "/", "/ help", "a\nSTOP", "/test\rSTOP", "a\0", "😀" * 129, 1):
            self.request("/api/chat", {"text": text}, 400)
        for fields in ([], [0]*9, [True]*8, [0.0]*8, [8192]*8, [0, 0, 0, 9, 0, 0, 0, 0]):
            self.request("/api/input", {"fields": fields}, 400)
        self.request("/api/input", {"fields": [1, -2, 3, -1, 0, 239, 179, 1]})
        self.request("/api/chat", {"text": "测试"})
        self.request("/api/chat", {"text": "/help"})
        self.session.update(dict(type="notice", name="RESPAWN", message=""))
        self.request("/api/chat", {"text": "/help"}, 409)
        self.session.update(dict(type="stats", phase=2, columns=1, lobby_epoch=8))
        self.request("/api/chat", {"text": "/help"})
        self.request("/api/release")
        self.assertEqual(self.peer.recv(1), b"X")
        self.assertTrue(self.state()["online"])
        for line in ("INPUT 1 -2 3 -1 0 239 179 1", "TALK 1 7 测试", "TALK 2 7 /help",
                     "TALK 3 8 /help", "RELEASE"):
            self.assertEqual(self.lines.readline(), (line + "\n").encode())

    def test_state(self):
        self.session.update(dict(type="starting", nick="hidden"))
        for name, value in (("LOADED", ""), ("MENU", "1"), ("HELD_ITEM", "3 5"),
                            ("DIALOG", "hidden"), ("CHAT", "one"), ("SYSTEM", "two"),
                            ("FEEDBACK", "three")):
            self.session.update(dict(type="notice", name=name, message=value))
        state = self.state()
        self.assertTrue(state["menu"] and state["ready"] and state["online"])
        self.assertEqual(state["slot"], 3)
        self.assertEqual(state["events"], ["CHAT: one", "SYSTEM: two", "FEEDBACK: three"])
        self.assertNotIn("hidden", str(state))
        self.assertEqual(self.state()["events"], [])
        self.session.process.stdout = io.BytesIO(b'bad\n{"type":"end","reason":"user"}\n')
        self.session.read_events()
        self.assertEqual(self.state()["status"], "user")
        self.assertFalse(self.state()["ready"])

    def test_shift_window(self):
        self.session.update(dict(type="notice", name="MENU", message="1"))
        body = dict(x=4, y=6, button=2, revision=self.session.revision)
        self.request("/api/quick", body, 409)
        self.session.view = 90
        self.request("/api/quick", body)
        self.assertEqual(self.lines.readline(), b"QUICK 90 1 4 6 2 0 0 1\n")
        self.session.update(dict(type="merchant", view=90, window=2, revision=22))
        self.request("/api/quick", body, 409)
        body.update(revision=self.session.revision)
        self.request("/api/quick", body)
        self.assertEqual(self.lines.readline(), b"QUICK 90 1 4 6 2 2 22 2\n")
        self.session.update(dict(type="notice", name="MENU", message="0"))
        self.request("/api/quick", body, 409)
        self.request("/api/quick", dict(body, button=0), 400)

    def test_frames(self):
        for bad in (0, 241, 240.0, "240"):
            self.request("/api/frame", {"width": bad}, 400)
        self.peer.sendall(b"-")
        self.request("/api/frame", {"width": 240}, 204)
        self.assertEqual(self.peer.recv(5), b"V" + self.session.view.to_bytes(4, "little"))
        self.assertEqual(self.peer.recv(1), b"F")
        for width, code in ((240, b"F"), (480, b"H"), (960, b"U")):
            raw = (0x1234).to_bytes(2, sys.byteorder) * (width * width * 3 // 4)
            self.peer.sendall(code + raw[:1])
            sender = threading.Thread(target=self.peer.sendall, args=(raw[1:],))
            sender.start()
            pixels = self.request("/api/frame", {"width": width})
            sender.join()
            self.assertEqual(self.peer.recv(1), code)
            self.assertEqual(pixels, b"\x34\x12" * (len(raw)//2))
        self.peer.sendall(b"Fpartial")
        self.peer.shutdown(socket.SHUT_WR)
        self.request("/api/frame", {"width": 240}, 503)

    def test_launcher(self):
        self.assertNotIn("--preview-cache-mib", console.command(args(), 7))
        for mode, value in (("low", "0"), ("performance", "4"), ("1", "1"), ("16", "16")):
            cmd = console.command(args("--cache", mode, "--adaptive-chunks", "--pack-root", "fake"), 7)
            self.assertLess(cmd.index("--video-fd"), cmd.index("--"))
            self.assertIn("--private-dialogs", cmd)
            self.assertIn("--adaptive-chunks", cmd)
            self.assertEqual(cmd[cmd.index("--preview-cache-mib")+1], value)


@unittest.skipUnless(os.getenv("ASTRA_TEST_CLIENT"), "optional native fixture")
class Native(HTTPTest):
    def test_loopback(self):
        game = self.stack.enter_context(loopback.listener())
        options = args("--port", str(game.getsockname()[1]))
        options.client = Path(os.environ["ASTRA_TEST_CLIENT"])
        self.serve(self.stack.enter_context(console.launch(options)))
        sock = self.stack.enter_context(game.accept()[0])
        loopback.configure(sock, 2)
        loopback.play(sock)
        until = time.monotonic() + 5
        while time.monotonic() < until:
            state = self.state()
            if state["ready"] and "lobby_epoch" in state["stats"]:
                break
            time.sleep(.05)
        else:
            self.fail("no playable session")
        pixels = self.request("/api/frame", {"width": 240})
        self.assertEqual(len(pixels), 86400)
        self.assertGreater(len(set(pixels)), 1)
        self.request("/api/chat", {"text": "/help"})
        self.assertEqual(loopback.receive_id(sock, 6), loopback.string("help"))
        self.request("/api/chat", {"text": "hello"})
        self.assertTrue(loopback.receive_id(sock, 8).startswith(loopback.string("hello")))
        self.request("/api/release")
        loopback.send(sock, b"\x2bafter002")
        self.assertEqual(loopback.receive_id(sock, 0x1b), b"after002")


if __name__ == "__main__":
    unittest.main()
