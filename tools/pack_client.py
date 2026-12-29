"""Run astra-idle with automatic, session-local visual bank selection."""
import argparse
import json
import os
from pathlib import Path
import selectors
import signal
import socket
import subprocess
import sys
import time

if __name__ == "__main__":
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from controller.pack_bank import VisualBank, available, private_dir


class Session:
    """One selector per native process. The cache and queue may be shared."""
    def __init__(self, root, channel):
        self.root = root
        self.channel = channel
        self.channel.setblocking(False)
        self.bank = VisualBank("session_" + str(os.getpid()), root)
        if not self.bank.enabled or not private_dir(root/"BASE1"):
            raise ValueError("initialize a private cache with tools.pack_base first")
        self.bank.reference.unlink(missing_ok=True)
        self.worker = None
        self.next_launch = 0
        self.previous = None

    def event(self, event):
        if event.get("type") == "notice":
            name = event.get("name")
            if name == "STAGE" and event.get("message") == "login" and self.bank.layers:
                self.bank.reset()
                self.bank.reference.unlink(missing_ok=True)
            elif name == "PACK_LAYERS":
                self.bank.update(event["message"])
            elif name == "PACK":
                self.bank.status(event["message"])
        elif event.get("type") == "materials":
            self.bank.rendered(event["key"], event["groups"])

    def tick(self):
        now = time.monotonic()
        if self.worker and self.worker.poll() is not None:
            self.worker = None
            self.bank.refresh(force=True)
        else:
            self.bank.refresh()
        if (self.bank.state == "pending" and not self.worker and
                now >= self.next_launch and available()):
            self.next_launch = now + 2
            if any((self.bank.bank/"queue").glob("*.job")):
                # Conversion must never block the game process or its stdout reader.
                try:
                    self.worker = subprocess.Popen(
                        [sys.executable, "-IB", str(Path(__file__).with_name("pack_worker.py")),
                         "--root", str(self.root)], stdin=subprocess.DEVNULL,
                        stdout=subprocess.DEVNULL, start_new_session=True,
                        env={k: os.environ[k] for k in
                             ("PATH", "TMPDIR", "ASTRA_PACK_MEMORY_MAX") if k in os.environ})
                except OSError:
                    self.next_launch = now + 30
                    self.bank.state = "failed"
        message = self.bank.frame()
        if message:
            try:
                self.channel.send(message)
            except (BlockingIOError, InterruptedError, ConnectionRefusedError, BrokenPipeError):
                self.bank.sent = None  # retry only the most recent desired bank
        status = self.bank.snapshot()
        if status != self.previous:
            self.previous = status
            print(json.dumps(dict(type="pack_state", **status)), flush=True)

    def close(self):
        self.bank.reference.unlink(missing_ok=True)
        # A running converter may serve other sessions. It finishes one job
        # independently, with no inherited network, stdout or preview handles.
        if self.worker:
            self.worker.poll()


def run(args, command):
    parent, child = socket.socketpair(type=socket.SOCK_DGRAM)
    with parent, child, selectors.DefaultSelector() as poll:
        session = Session(args.root, parent)
        fds = [child.fileno()]
        if args.video_fd is not None:
            fds.append(args.video_fd)
            command += ["--video-fd", str(args.video_fd)]
        process = subprocess.Popen(
            [str(args.client.absolute()), "--bank-fd", str(child.fileno()), *command],
            env=dict(os.environ, ASTRA_PACK_DIR=str(args.root)), pass_fds=fds,
            stdout=subprocess.PIPE, bufsize=0)
        child.close()
        if args.video_fd is not None:
            os.close(args.video_fd)
        try:
            poll.register(process.stdout, selectors.EVENT_READ)
            buf = bytearray()
            session.tick()
            while True:
                if poll.select(0.5):
                    data = os.read(process.stdout.fileno(), 65536)
                    if not data:
                        return process.wait()
                    buf.extend(data)
                    while b"\n" in buf:
                        end = buf.index(10) + 1
                        line = bytes(buf[:end])
                        del buf[:end]
                        event = json.loads(line)
                        sys.stdout.buffer.write(line)
                        sys.stdout.buffer.flush()
                        if event["type"] == "end":
                            return process.wait()
                        session.event(event)
                session.tick()
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
            process.stdout.close()
            session.close()


def main():
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--client", type=Path, default=Path("build/astra-idle"))
    parser.add_argument("--video-fd", type=int, help="Inherited viewer socket, before --")
    parser.add_argument("args", nargs=argparse.REMAINDER, help="-- followed by native options")
    args = parser.parse_args()
    if not args.args or args.args[0] != "--":
        parser.error("place native options after --")
    if any(s in args.args for s in ("--bank-fd", "--video-fd", "--prison-fd")):
        parser.error("pass only --video-fd to the wrapper, before --")
    if args.video_fd is not None:
        if args.video_fd < 3:
            parser.error("invalid viewer descriptor")
        os.fstat(args.video_fd)
    args.root = args.root.absolute()
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    try:
        return run(args, args.args[1:])
    except ValueError as exc:
        parser.error(str(exc))
    except KeyboardInterrupt:
        return 130


if __name__ == "__main__":
    sys.exit(main())
