"""Optional Playwright check against the real CLI, web server and fake peer."""
from pathlib import Path
import struct
import subprocess
import sys

root = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(root / "tests"))
import loopback as w


def scene(sock):
    # A synthetic garden, all input bytes constructed locally.
    for cx in (-1,0,1):
        for cz in (0,1):
            w.send(sock,b"\x2c"+struct.pack(">ii",cx,cz)+b"\0\6"+bytes(7)
                   +b"\1"+struct.pack(">Q",4)+b"\0\0\0\1"+w.var(2048)+b"\xff"*2048+b"\0")
    changes = {}
    for x in range(-14,31):
        for z in range(32):
            if (x-8)**2 + (z-4)**2 < 110:
                changes[x,4,z]=86
                if abs(x-8)<2:
                    changes[x,5,z]=15
            for a,b,r in ((0,14,7),(16,14,7),(8,22,8),(-8,22,8),(24,20,6)):
                d=(x-a)**2+(z-b)**2
                if d<r*r:
                    y=5+int(d<r*r//2)
                    for j in range(3,y):
                        changes[x,j,z]=10
                    changes[x,y,z]=9
    for x,z in ((2,12),(16,14),(6,21),(10,23),(-7,20),(23,20)):
        for y,r in ((9,2),(10,2),(11,1),(12,1)):
            for i in range(-r,r+1):
                for j in range(-r,r+1):
                    if i*i+j*j <= r*r+1:
                        changes[x+i,y,z+j]=279
        for y in range(7,11):
            changes[x,y,z]=137
    for (x,y,z),v in changes.items():
        pos=((x&0x3ffffff)<<38)|(z<<12)|y
        w.send(sock,b"\x08"+struct.pack(">Q",pos)+w.var(v))
    w.send(sock,b"\x46\2"+struct.pack(">6d2fI",8.5,6,1.5,0,0,0,0,10,0))
    for i,item in enumerate((1,35,899,1029,1244)):
        w.send(sock,b"\x6a"+w.var(i)+w.var(5+i)+w.var(item)+b"\0\0")
    w.send(sock,b"\x26\x03"+struct.pack(">f",0.0))
    w.send(sock,b"\x66"+struct.pack(">fBf",17,15,9.0))
    line="本地模拟场景已就绪".encode()
    w.send(sock,b"\x77\x08"+struct.pack(">H",len(line))+line+b"\0")


def test(binary):
    with w.listener() as game:
        cmd=[sys.executable,"-IB",str(root/"tools/local_console.py"),"--host",w.HOST,
             "--port",str(game.getsockname()[1]),"--nick",w.NICK,"--client",str(binary),
             "--listen","0","--cache","performance","--adaptive-chunks"]
        with subprocess.Popen(cmd,stdout=subprocess.PIPE,text=True) as child:
            try:
                url=child.stdout.readline().strip()
                assert url.startswith("http://127.0.0.1:")
                with game.accept()[0] as sock:
                    w.configure(sock,2)
                    w.play(sock)
                    scene(sock)
                    sock.settimeout(30)
                    with subprocess.Popen(["node",str(root/"tests/console_browser.cjs"),url],cwd=root) as browser:
                        try:
                            assert browser.wait(timeout=45)==0
                        finally:
                            if browser.poll() is None:
                                browser.kill()
                    w.send(sock,b"\x2btestdone")
                    packets=[]
                    for _ in range(2500):
                        pkt=w.packet(sock)
                        if pkt==b"\x1btestdone":
                            break
                        packets.append(pkt)
                    else:
                        raise AssertionError("heartbeat after release")
                    assert b"\x06"+w.string("help") in packets
                    assert any(p.startswith(b"\x08"+w.string("hello")) for p in packets)
                    assert any(p.startswith(b"\x12\0") for p in packets)
                    assert any(p.startswith(b"\x11\x00\x00\x00\x24\x00\x01") for p in packets), [p.hex() for p in packets if p[0]==17]
                    print("PASS: Shift quick move, inventory close, command, chat, heartbeat after release")
            finally:
                child.terminate()
                try:
                    child.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    child.kill()


if __name__=="__main__":
    if not __debug__ or len(sys.argv)!=2:
        sys.exit("usage: python3 -IB tests/console_browser.py PATH_TO_ASTRA_IDLE")
    test(Path(sys.argv[1]).resolve())
