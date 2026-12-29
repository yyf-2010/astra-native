"""Verify wire feedback, preview close/reopen and heartbeat on a synthetic peer."""
import importlib.util
import pathlib
import struct
import sys
import subprocess

spec = importlib.util.spec_from_file_location("wire", pathlib.Path(__file__).with_name("loopback.py"))
w = importlib.util.module_from_spec(spec)
spec.loader.exec_module(w)


def exercise(args):
    with w.listener() as server, w.client(server, *args) as (proc, video), server.accept()[0] as sock:
        w.configure(sock, 2)
        w.play(sock)
        # Change the palette on each pass. Tiny all-air columns can take
        # less than a microsecond and have no usable timing sample.
        responses = []
        for i in range(10):
            w.send(sock, b"\x0c")
            for z in range(3):
                section = bytes([8,0,4,2,0,1+(i%2)]) + b"\x10"*2048 + b"\0\0"
                w.send(sock, b"\x2c" + struct.pack(">ii", 0, z) + b"\0" +
                       w.var(len(section)) + section + bytes(7))
            w.send(sock, b"\x0b\3")
            rate, = struct.unpack(">f", w.receive_id(sock, 0x0a))
            assert 1 <= rate <= 4 and rate*2 == int(rate*2)
            assert rate <= (responses[-1] + .5 if responses else 2)
            responses.append(rate)
            if i in (0, 4, 9):
                w.frame(video)
            w.send(sock, b"\x2b" + bytes([i])*8)
            assert w.receive_id(sock, 0x1b) == bytes([i])*8
        assert w.finish(proc, "user")["heartbeats"] >= 10
        if "--adaptive-chunks" not in args:
            assert responses == [2]*10
        print(args, responses)


if __name__ == "__main__":
    if not __debug__ or len(sys.argv) != 2:
        sys.exit("usage: python3 -IB tests/preview_policy.py PATH_TO_ASTRA_IDLE")
    for val in ("-1","17","4x"):
        assert subprocess.run([sys.argv[1], "--preview-cache-mib", val, "--help"]).returncode == 2
    exercise([])
    exercise(["--adaptive-chunks","--preview-cache-mib","4"])
