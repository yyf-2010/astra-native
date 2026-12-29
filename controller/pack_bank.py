"""Small, per-connection material selector. No ZIPs are opened in the supervisor."""
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import tempfile
import time


VERSION = "774-1"
# Budget per stack including verification and font assembly.
JOB_SECONDS = 20 * 60
DIGEST = re.compile(r"[0-9a-f]{40}")
KEY = re.compile(r"[0-9a-f]{64}")
BULK = Path(os.environ["ASTRA_PACK_MEMORY_MAX"]) if os.environ.get("ASTRA_PACK_MEMORY_MAX") else None
FILES = ("icons.ai1", "icons.hd1", "icons.aba", "objects.abq", "objects.aba",
         "blocks.abq", "blocks.aba", "equipment.age1", "variants.amv1")
GROUPS = {"icons.ai1":1, "blocks.abq":2, "equipment.age1":4, "variants.amv1":8, "objects.abq":16}


def ordered(message):
    if not isinstance(message, str) or len(message) > 8*41-1:
        raise ValueError("bad_layers")
    parts = message.split(" ") if message else []
    if len(parts) > 8 or not all(DIGEST.fullmatch(p) for p in parts):
        raise ValueError("bad_layers")
    # A stack can contain two UUIDs for identical bytes. Keep the highest
    # occurrence without giving an identical font provider double priority.
    return tuple(reversed(dict.fromkeys(reversed(parts))))


def key_for(parts):
    if not parts:
        return "base"
    return hashlib.sha256((VERSION+" "+" ".join(parts)).encode("ascii")).hexdigest()


def private_dir(path):
    try:
        st = path.lstat()
        return stat.S_ISDIR(st.st_mode) and st.st_uid == os.geteuid() and not st.st_mode & 0o077
    except OSError:
        return False


def checked(path, limit):
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    try:
        st = os.fstat(fd)
        if (not stat.S_ISREG(st.st_mode) or st.st_uid != os.geteuid() or st.st_nlink != 1
                or st.st_mode & 0o077 or not 0 < st.st_size <= limit):
            raise ValueError("unsafe_file")
        return os.fdopen(fd, "rb")
    except BaseException:
        os.close(fd)
        raise


def read_json(path, limit=4096):
    try:
        with checked(path, limit) as stream:
            value = json.loads(stream.read(limit+1))
        if type(value) is dict:
            return value
    except (OSError, ValueError, RecursionError):
        pass
    return {}


def write_json(path, value):
    data = json.dumps(value, ensure_ascii=False, separators=(",", ":")).encode()
    fd, tmp = tempfile.mkstemp(dir=path.parent, prefix=".new-")
    try:
        with os.fdopen(fd, "wb") as stream:
            stream.write(data)
        os.replace(tmp, path)
    finally:
        Path(tmp).unlink(missing_ok=True)


def available():
    if BULK is None:
        return True
    try:
        raw = BULK.read_text().strip()
        return raw == "max" or int(raw) >= 96 << 20
    except FileNotFoundError:
        return True  # no pressure controller on the offline test host
    except (OSError, ValueError):
        return False


def ready(bank, key):
    if key != "base" and not KEY.fullmatch(key):
        return {}
    if private_dir(bank/key):
        data = read_json(bank/key/"ready.json")
        if data.get("version")==VERSION and data.get("key")==key:
            return data
    return {}


class VisualBank:
    def __init__(self, account, root=None):
        self.root = Path(root or os.environ.get("ASTRA_PACK_DIR", ""))
        self.bank = self.root/"BANK1"
        self.enabled = bool(re.fullmatch(r"[a-z][a-z0-9_-]{0,31}", account) and
                            self.root.is_absolute() and private_dir(self.root) and private_dir(self.bank)
                            and ready(self.bank, "base") and
                            all(private_dir(self.bank/d) for d in ("queue","refs","running","errors")))
        self.reference = self.bank/"refs"/(account+".json") if self.enabled else None
        self.revision = 0
        self.key = "base"
        self.reset()

    def reset(self):
        self.layers = ()
        self._select(0,"base")
        self.next_check = self.next_request = 0
        self.transfer = None
        self.sent = None
        self.verified = None
        self.attempts = 0

    def _select(self, count, state, marker=None):
        key = key_for(self.layers[:count])
        if self.key != key:
            self.revision += 1
            self.key = key
            self.verified = None
        self.active, self.state = count, state
        self.details = {}
        if marker and count:
            for name in ("reduced","skipped"):
                number = marker.get(name)
                if type(number) is int and 0 < number <= 40000:
                    self.details[name] = number

    def status(self, message):
        if message == "loading":
            self.transfer = "downloading"
        elif message.startswith("declined"):
            self.transfer = "unsupported"
        elif message.startswith(("disk-cache ", "mounted ", "verified-cache")):
            self.transfer = None
        else:
            self.transfer = "failed"

    def update(self, message):
        if not self.enabled:
            return
        try:
            layers = ordered(message)
        except ValueError:
            return
        self.transfer = None
        if layers != self.layers:
            self.layers = layers
            self.attempts = 0
            self.next_request = 0
            try:
                write_json(self.reference, {"layers":list(layers)})
            except OSError:
                pass
        self.refresh(force=True)

    def refresh(self, force=False):
        now = time.monotonic()
        if not self.enabled or not force and (self.state not in ("pending","deferred","failed") or now < self.next_check):
            return
        self.next_check = now+2
        # A switch may remove a previous server's textures. Only a prefix
        # of the requested stack is legal while a new layer is pending.
        count = len(self.layers)
        key = key_for(self.layers)
        if not count:
            self._select(0,"base")
            return
        for n in range(count,0,-1):
            marker = ready(self.bank,key_for(self.layers[:n]))
            if marker:
                if n == count:
                    self._select(n, "partial" if marker.get("partial") else "ready", marker)
                    return
                break
        else:
            n = 0
        self._select(n, "pending", marker)
        failure = read_json(self.bank/"errors"/(key+".json"))
        if failure.get("version")==VERSION:
            self.state = "failed"
            self.next_check = now+30
            return
        if not available():
            self.state = "deferred"
            return
        if now < self.next_request:
            return
        self.next_request = now+30
        job = key+".job"
        try:
            if (self.bank/"queue"/job).exists():
                return
            running = self.bank/"running"/job
            if running.exists() and time.time()-running.lstat().st_mtime < JOB_SECONDS:
                return
            if self.attempts >= 3:
                self.state = "failed"
                self.next_check = now+30
                return
            write_json(self.bank/"queue"/job, {"layers":list(self.layers)})
            self.attempts += 1
        except OSError:
            self.state = "deferred"

    def frame(self):
        if not self.enabled or self.sent == self.key:
            return b""
        self.sent = self.key
        return b"B"+(bytes(32) if self.key=="base" else bytes.fromhex(self.key))

    def rendered(self, key, groups):
        # Successful conversion alone does not guarantee a successful mount.
        # Report an invalid family as a fallback, without exposing the key.
        if (key!=self.key or key!=self.sent or not self.enabled or type(groups) is not int
                or not 0<=groups<=31):
            return
        # Native groups only describe overrides. A baseline has no override
        # bits, even when its own files are loaded correctly.
        if key == "base":
            return
        marker=ready(self.bank,key)
        files=marker.get("files",[])
        self.verified=bool(marker and type(files) is list and
                           groups==sum(bit for name,bit in GROUPS.items() if name in files))

    def snapshot(self):
        if not self.enabled:
            return None
        state="partial" if self.state=="ready" and self.verified is False else self.state
        result=dict(state=self.transfer or state, layers=len(self.layers),
                    active=self.active, revision=self.revision)
        result.update(self.details)
        if self.verified is not None:
            result["verified"]=self.verified
        return result

    def fonts(self, key):
        if not self.enabled or key=="base" or not ready(self.bank,key):
            return {}
        return read_json(self.bank/key/"glyphs.json", 512*1024)
