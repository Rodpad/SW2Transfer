#!/usr/bin/env python3
"""sw2xfer: multi-connection uploads and downloads for SW2Transfer on the Switch 2.

Up to 4 files move at once, one connection each; connections with no file of
their own help a big file with its next chunks (HTTP ranged GETs / PUTs at
offsets). So many files go four at a time, and a file on its own is split
across all 8 connections.

  sw2xfer.py upload /SourceFileOrFolder /DestinationPath     to the Switch
  sw2xfer.py download /SourceFileOrFolder /DestinationPath   from the Switch
      (several sources are fine; the last path is the destination; folders copy whole)
      --zip: everything as one zip instead (folders kept), e.g. download --zip /a /b ~/Desktop
  sw2xfer.py ls /path                              list a folder
  sw2xfer.py mkdir /path/new   |  rm /path [-r]  |  mv /a /b
  sw2xfer.py checksum /path/file [...]             SHA-256 of files on the Switch (worked out there)
  sw2xfer.py cancel                                stop every transfer and copy (any device)
  sw2xfer.py logout                                forget the saved password sign-in

If the Switch has a password, you are asked for it once; the sign-in is kept
for 12 hours (in ~/.config/sw2xfer, or %APPDATA%\\sw2xfer on Windows). For
scripts, set SW2XFER_PASSWORD instead.

If a file is already at the destination you are asked once, when its turn
comes: Overwrite all, Skip all or Cancel transfer (which removes the files it
had started). For scripts: --overwrite-existing or --skip-existing.
  sw2xfer.py bench [/remote/file] [--size 512M]    upload + download speed test (file deleted after)

Options: --host <switch-ip> (shown on the Switch screen; or set SW2XFER_HOST), --port 6967,
-n/--connections 8, --chunk 2M (fastest in tests: 8 connections, 2 MB chunks).
A transfer uses at most 8 connections: more than 8 was slower in tests.
"""
import argparse
import collections
import getpass
import http.client
import json
import math
import os
import posixpath
import queue
import shutil
import struct
import sys
import threading
import time
import urllib.parse
import uuid

DEFAULT_HOST = os.environ.get("SW2XFER_HOST")  # the Switch's address; shown on its screen


def parse_size(s):
    s = s.strip().upper()
    mult = 1
    for suf, m in (("K", 1 << 10), ("M", 1 << 20), ("G", 1 << 30)):
        if s.endswith(suf) or s.endswith(suf + "B"):
            s = s.rstrip("B")[:-1]
            mult = m
            break
    return int(float(s) * mult)


def human(n):
    for unit in ("B", "KB", "MB", "GB"):
        if abs(n) < 1024 or unit == "GB":
            return f"{n:.1f} {unit}" if unit != "B" else f"{n} B"
        n /= 1024


class Cancelled(RuntimeError):
    """The transfer was cancelled (Cancel transfers on the Switch, the web page or `cancel`)."""


class Unreadable(RuntimeError):
    """The Switch can't read this file (a system file in use): left out, the rest carries on."""


def server_error(r, data):
    try:
        return json.loads(data or b"{}").get("error") or f"HTTP {r.status}"
    except ValueError:
        return f"HTTP {r.status}"


def token_path():
    base = os.environ.get("APPDATA") or os.path.join(os.path.expanduser("~"), ".config")
    return os.path.join(base, "sw2xfer", "tokens.json")


def load_tokens():
    try:
        with open(token_path()) as f:
            t = json.load(f)
        now = time.time()
        return {k: v for k, v in t.items() if v.get("expires", 0) > now + 60}  # drop expired ones
    except (OSError, ValueError):
        return {}


def save_tokens(t):
    path = token_path()
    os.makedirs(os.path.dirname(path), exist_ok=True)
    fd = os.open(path + ".tmp", os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)  # readable by you only
    with os.fdopen(fd, "w") as f:
        json.dump(t, f)
    os.replace(path + ".tmp", path)


class Client:
    def __init__(self, host, port, timeout=60):
        self.host, self.port, self.timeout = host, port, timeout
        self.local = threading.local()
        self.key = f"{host}:{port}"
        self.token = load_tokens().get(self.key, {}).get("token")
        self.auth_lock = threading.Lock()
        self.zstd = None  # a Zstd: uploads go compressed

    def login(self, seen):
        """Ask for the password (once, even with many connections waiting) and keep the sign-in."""
        with self.auth_lock:
            if self.token != seen:
                return  # another connection signed in meanwhile
            env = os.environ.get("SW2XFER_PASSWORD")
            for attempt in range(3):
                try:
                    pw = env if env is not None else getpass.getpass("Enter your password to connect to SW2Transfer: ")
                except EOFError:
                    raise RuntimeError("this Switch needs a password: run in a terminal, or set SW2XFER_PASSWORD")
                c = http.client.HTTPConnection(self.host, self.port, timeout=self.timeout)
                try:
                    c.request("POST", "/api/login", headers={"X-SW2-Password": urllib.parse.quote(pw, safe="")})
                    r = c.getresponse()
                    j = json.loads(r.read() or b"{}")
                except (OSError, http.client.HTTPException, ValueError) as e:
                    raise RuntimeError(f"login: {e}")
                finally:
                    c.close()
                if r.status == 200 and j.get("ok"):
                    self.token = j.get("token") or None
                    t = load_tokens()
                    if self.token:
                        t[self.key] = {"token": self.token, "expires": j.get("expires", time.time() + 12 * 3600)}
                        save_tokens(t)
                    return
                if r.status == 429:
                    raise RuntimeError(j.get("error", "too many wrong passwords"))
                if env is not None:
                    raise RuntimeError("wrong password in SW2XFER_PASSWORD")
                print("Wrong password.", file=sys.stderr)
            raise RuntimeError("wrong password")

    def conn(self):
        c = getattr(self.local, "c", None)
        if c is None:
            c = http.client.HTTPConnection(self.host, self.port, timeout=self.timeout)
            self.local.c = c
        return c

    def drop(self):
        c = getattr(self.local, "c", None)
        if c:
            c.close()
        self.local.c = None

    def request(self, method, path, body=None, headers=None, tries=3):
        last = None
        logins = 0
        attempt = 0
        while attempt < tries:
            attempt += 1
            try:
                c = self.conn()
                h = dict(headers or {})
                h.setdefault("User-Agent", "sw2xfer")  # shown as "Command line" on the Switch
                seen = self.token
                if seen:
                    h["Authorization"] = "Bearer " + seen
                c.request(method, path, body=body, headers=h)
                r = c.getresponse()
                data = r.read()
                if r.status == 401 and logins < 3:
                    self.drop()
                    self.login(seen)
                    logins += 1
                    attempt -= 1  # signing in is not a failed try
                    continue
                if r.status == 410:
                    self.drop()
                    raise Cancelled("cancelled")
                if r.getheader("Connection", "").lower() == "close":
                    self.drop()
                return r, data
            except (OSError, http.client.HTTPException) as e:
                last = e
                self.drop()
                time.sleep(0.3 * attempt)
        raise RuntimeError(f"{method} {path}: {last}")

    def api(self, method, endpoint, **params):
        r, data = self.request(method, endpoint + "?" + urllib.parse.urlencode(params))
        try:
            j = json.loads(data or b"{}")
        except ValueError:
            j = {"ok": False, "error": data[:200].decode(errors="replace")}
        if r.status >= 300 or j.get("ok") is False:
            raise RuntimeError(f"{endpoint} {params}: {j.get('error', r.status)}")
        return j


def q(path):
    return urllib.parse.quote(path)


class Rate:
    """How fast something moves, from its running total (as Rate in the Switch's
    net.cpp): an average that forgets old samples over about 15 seconds."""

    def __init__(self):
        self.t = None

    def add(self, now, v):
        if self.t is None or now - self.t > 5 or v < self.v:
            self.t = self.start = now
            self.v, self.sum, self.w = v, 0.0, 0.0
            return
        dt = now - self.t
        if dt < 0.2:
            return
        a = 1 - math.exp(-dt / 15)
        self.sum += ((v - self.v) / dt - self.sum) * a
        self.w += (1 - self.w) * a
        self.t, self.v = now, v

    def eta(self, left):
        """Seconds, or -1: can't say (yet)."""
        if self.t is None or self.t - self.start < 3 or not self.w or self.sum / self.w < 1024:
            return -1
        s = max(0, left) / (self.sum / self.w)
        return s if s < 360000 else -1


def time_left(sec):
    if sec < 0:
        return ""
    step = 5 if sec < 60 else 10 if sec < 600 else 60
    s = math.ceil(sec / step) * step
    m = s // 60
    if s <= 5:
        return "a few seconds left"
    if s < 60:
        t = f"{s} s"
    elif s < 600 and s % 60:
        t = f"{m} min {s % 60} s"
    elif s < 3600 or not m % 60:
        t = f"{m} min" if s < 3600 else f"{m // 60} h"
    else:
        t = f"{m // 60} h {m % 60} min"
    return t + " left"


class QueueReport:
    """Tells the Switch how far the whole queue is, for its screen: each request
    carries the totals (?queue=, see QueueInfo in the Switch's net.h), and they
    go on their own when no request has for a while, and at the end."""

    def __init__(self, cl, prog, files):
        self.cl, self.prog = cl, prog
        self.files = self.left = files
        self.id, self.n, self.sent = uuid.uuid4().hex[:20], 0, time.time()
        self.lock = threading.Lock()
        self.over = threading.Event()
        threading.Thread(target=self.beat, daemon=True).start()

    def param(self):
        with self.lock:
            self.n += 1
            self.sent = time.time()
            done, total = self.prog.done, self.prog.total
            return f"{self.id}.{self.n}.{self.files}.{self.left}.0.{max(done, total)}.{done}"

    def file_over(self, moved=True):
        with self.lock:
            self.left -= 1
            if not moved:
                self.files -= 1

    def send(self, cl, end=None):
        try:
            cl.request("POST", f"/api/queue?queue={self.param()}" + (f"&end={end}" if end else ""),
                       tries=3 if end else 1)  # (the end: after a long queue the Switch has closed this idle connection)
        except Exception:  # noqa: BLE001  (only for the Switch's screen; an older SW2Transfer doesn't know it)
            pass

    def beat(self):
        while not self.over.wait(1):
            if time.time() - self.sent > 4:
                self.send(self.cl)
        self.cl.drop()

    def end(self, how):
        self.over.set()
        self.send(self.cl, how)


class ZstdMissing(RuntimeError):
    """Compressed transfers can't be used: this Python or the Switch lacks zstd."""


class Zstd:
    """Compressed transfers (the default where they can be; --no-zstd: never): a request's body is blocks of up to the size
    the Switch says it takes, each compressed on its own (or sent as it is when that is not
    at least 3% smaller) behind an 8-byte header: stored length (bit 31: not
    compressed), original length."""

    @staticmethod
    def start(cl, level):
        """A Zstd for this transfer, or None to go uncompressed. level None: nothing
        was asked for, so compress at level 1 if this computer and the Switch can,
        and carry on without a word if not. A level: --zstd was given, so say why not."""
        try:
            return Zstd(cl, 1 if level is None else level)
        except ZstdMissing:
            if level is None:
                return None
            raise

    def __init__(self, cl, level):
        info = cl.api("GET", "/api/info")
        if not info.get("zstd"):
            raise ZstdMissing("this SW2Transfer can't take compressed transfers: leave out --zstd, or update SW2Transfer on the Switch")
        self.block, self.level = info["zstd"], level
        # uploads: a request of whole blocks, so the Switch writes no small pieces in between
        self.fit = lambda chunk: max(1, chunk // self.block) * self.block
        self.local = threading.local()
        self.lock = threading.Lock()
        self.seconds = 0.0  # spent compressing, all threads together
        self.raw = self.wire = 0
        self.downloads = bool(info.get("zstdDownload"))
        self.down_raw = self.down_wire = 0
        try:
            from compression import zstd  # Python 3.14 and later
            self.make = lambda: zstd.ZstdCompressor(level=level)
            self.run = lambda c, d: c.compress(d, zstd.ZstdCompressor.FLUSH_FRAME)
            self.undo = lambda d, n: zstd.decompress(d)
        except ImportError:
            try:
                import zstandard
            except ImportError:
                raise ZstdMissing("--zstd needs Python 3.14, or the zstandard package: python3 -m pip install zstandard")
            self.make = lambda: zstandard.ZstdCompressor(level=level)
            self.run = lambda c, d: c.compress(d)
            self.undo = lambda d, n: zstandard.ZstdDecompressor().decompress(d, max_output_size=n)

    def pack(self, data):
        c = getattr(self.local, "c", None)
        if c is None:
            c = self.local.c = self.make()
        t0 = time.perf_counter()
        view, out = memoryview(data), []
        for off in range(0, len(data), self.block):
            d = view[off:off + self.block]
            z = self.run(c, d)
            if len(z) < len(d) * 0.97:
                out += [struct.pack("<II", len(z), len(d)), z]
            else:
                out += [struct.pack("<II", len(d) | 1 << 31, len(d)), d]
        body = b"".join(out)
        with self.lock:
            self.seconds += time.perf_counter() - t0
            self.raw += len(data)
            self.wire += len(body)
        return body


    def unpack(self, body, raw):
        """A compressed download's blocks, back as the bytes they were."""
        view, out, off = memoryview(body), [], 0
        while off < len(body):
            if len(body) - off < 8:
                raise RuntimeError("bad compressed data from the Switch")
            s, n = struct.unpack_from("<II", body, off)
            off += 8
            ln = s & 0x7FFFFFFF
            d = view[off:off + ln]
            off += ln
            if len(d) != ln:
                raise RuntimeError("bad compressed data from the Switch")
            d = bytes(d) if s >> 31 else self.undo(bytes(d), n)
            if len(d) != n:
                raise RuntimeError("bad compressed data from the Switch")
            out.append(d)
        data = b"".join(out)
        if len(data) != raw:
            raise RuntimeError("bad compressed data from the Switch")
        with self.lock:
            self.down_raw += raw
            self.down_wire += len(body)
        return data


def download_tag(cl):
    """What to add to a download's address to ask for it compressed."""
    return "&z=1" if cl.zstd and cl.zstd.downloads else ""


def download_body(cl, r, data):
    """A download's bytes, unpacked if the Switch sent them compressed."""
    if r.getheader("X-SW2-Zstd") == "1" and r.status in (200, 206):
        return cl.zstd.unpack(data, int(r.getheader("X-SW2-Raw")))
    return data


def upload_body(cl, data):
    """(what to send, what to add to the address) for a piece of an upload."""
    if not cl.zstd or not data:
        return data, ""
    return cl.zstd.pack(data), f"&z=1&raw={len(data)}"


class Progress:
    def __init__(self, label, total):
        self.label, self.total, self.done = label, total, 0
        self.t0 = self.last = time.time()
        self.rate = Rate()
        self.lock = threading.Lock()

    def add(self, n):
        with self.lock:
            self.done += n
            now = time.time()
            if now - self.last > 0.25 or self.done >= self.total:
                self.last = now
                self.rate.add(now, self.done)
                self.show()

    def show(self, final=False):
        el = max(time.time() - self.t0, 1e-6)
        pct = 100.0 * self.done / self.total if self.total else 100.0
        sp = self.done / el / (1 << 20)
        end = "\n" if final else "\r"
        left = "" if final else time_left(self.rate.eta(self.total - self.done))
        w = max(12, min(48, shutil.get_terminal_size().columns - 58))  # (a line that wraps can't be written over)
        sys.stderr.write(f"\r  {self.label[:w]:<{w}} {pct:5.1f}%  {human(self.done):>10}  {sp:7.2f} MB/s  {left:<18}")
        sys.stderr.write(end)
        sys.stderr.flush()


def run_parallel(n, jobs, fn):
    """Runs fn(job) over jobs with n worker threads; re-raises the first error."""
    qq = queue.Queue()
    for j in jobs:
        qq.put(j)
    errors = []

    def worker():
        while not errors:
            try:
                j = qq.get_nowait()
            except queue.Empty:
                return
            try:
                fn(j)
            except Exception as e:  # noqa: BLE001
                errors.append(e)
                return

    ts = [threading.Thread(target=worker, daemon=True) for _ in range(min(n, max(1, len(jobs))))]
    for t in ts:
        t.start()
    for t in ts:
        t.join()
    if errors:
        raise errors[0]


BINARY = getattr(os, "O_BINARY", 0)  # Windows: no newline translation


def read_at(path, fd, n, off):
    """Positional read; Windows has no os.pread, so open the file per chunk there."""
    if hasattr(os, "pread"):
        return os.pread(fd, n, off)
    with open(path, "rb") as f:
        f.seek(off)
        return f.read(n)


def write_at(path, fd, data, off):
    """Positional write; Windows has no os.pwrite, so open the file per chunk there."""
    if hasattr(os, "pwrite"):
        os.pwrite(fd, data, off)
        return
    with open(path, "r+b") as f:
        f.seek(off)
        f.write(data)


def upload_file(cl, local, remote, n, chunk):
    size = os.path.getsize(local)
    xid = uuid.uuid4().hex  # tags this file's requests so Cancel all can stop them
    cl.api("POST", "/api/create", path=remote, size=size, x=xid)
    prog = Progress(os.path.basename(local), size)
    fd = os.open(local, os.O_RDONLY | BINARY)
    try:
        def put(off):
            ln = min(chunk, size - off)
            data, z = upload_body(cl, read_at(local, fd, ln, off))
            r, body = cl.request("PUT", f"/ul{q(remote)}?offset={off}&total={size}&x={xid}{z}", body=data,
                                 headers={"Content-Length": str(len(data)), "Content-Type": "application/octet-stream"})
            if r.status != 200:
                raise RuntimeError(f"PUT {remote}@{off}: HTTP {r.status} {body[:200]!r}")
            prog.add(ln)
        offsets = list(range(0, size, chunk)) or []
        run_parallel(n, offsets, put)
    finally:
        os.close(fd)
    prog.show(final=True)
    return size


def download_file(cl, remote, local, n, chunk):
    xid = uuid.uuid4().hex
    r, _ = cl.request("HEAD", f"/dl{q(remote)}?x={xid}")
    if r.status != 200:
        raise RuntimeError(f"{remote}: HTTP {r.status}")
    size = int(r.getheader("Content-Length", "0"))
    os.makedirs(os.path.dirname(os.path.abspath(local)), exist_ok=True)
    fd = os.open(local, os.O_RDWR | os.O_CREAT | os.O_TRUNC | BINARY, 0o644)
    os.ftruncate(fd, size)
    prog = Progress(os.path.basename(remote), size)
    try:
        def get(off):
            end = min(off + chunk, size) - 1
            r, data = cl.request("GET", f"/dl{q(remote)}?x={xid}{download_tag(cl)}", headers={"Range": f"bytes={off}-{end}"})
            data = download_body(cl, r, data)
            if r.status not in (200, 206) or len(data) != end - off + 1:
                raise RuntimeError(f"GET {remote}@{off}: HTTP {r.status}, {len(data)} bytes")
            write_at(local, fd, data, off)
            prog.add(len(data))
        run_parallel(n, list(range(0, size, chunk)), get)
    except BaseException:
        os.close(fd)
        fd = None
        os.unlink(local)  # do not leave a half-downloaded file behind
        raise
    finally:
        if fd is not None:
            os.close(fd)
    prog.show(final=True)
    return size


# How many files are in flight at once. From tests on the Switch 2: four files
# on one connection each beat splitting every file across 8 connections at any
# size; splitting only wins for a file on its own (or the last ones of a queue).
FILES_AT_ONCE = 4


class _File:
    def __init__(self, src, dst, size):
        self.src, self.dst, self.size = src, dst, size
        self.xid = uuid.uuid4().hex  # tags this file's requests so Cancel all can stop them
        self.fd = None
        self.ready = False      # set up (created / opened) and ready for chunks
        self.next_off = 0       # next chunk to hand out
        self.left = size        # bytes not yet moved
        self.busy = 0           # requests in flight
        self.started = False    # past the duplicate check: something may have been written


def transfer_batch(cl, jobs, n, chunk, upload, on_exists=None):
    """Moves jobs [(src, dst, size)] with n connections: up to FILES_AT_ONCE
    files in flight, each started by one connection; a connection with no file
    to start helps one in flight with its next chunk. So a queue of files goes
    four at a time, and a file on its own gets all n connections.

    A file already at the destination is found when its turn comes (not for
    the whole queue up front); on_exists "overwrite" or "skip" decides, else
    the user is asked once: Overwrite all, Skip all or Cancel transfer."""
    if not jobs:
        return 0
    total = sum(size for _, _, size in jobs)
    label = os.path.basename(jobs[0][0].rstrip("/")) if len(jobs) == 1 else f"{len(jobs)} files"
    prog = Progress(label, total)
    rep = QueueReport(cl, prog, len(jobs))
    policy = [on_exists]
    ask_lock = threading.Lock()
    skipped = []
    unreadable = []  # (file, why): downloads only

    def exists(f):
        if not upload:
            return os.path.exists(f.dst)
        r, _ = cl.request("HEAD", f"/dl{q(f.dst)}?x={f.xid}")
        return r.status == 200

    def decide(f):  # "overwrite" or "skip"; raises Cancelled for Cancel transfer
        with ask_lock:
            if policy[0] == "cancel" or errors:  # someone already cancelled (or it failed)
                raise Cancelled("transfer cancelled")
            if policy[0]:
                return policy[0]
            where = "on the Switch" if upload else "here"
            if not sys.stdin.isatty():
                raise RuntimeError(f"{f.dst} already exists {where}: add --overwrite-existing or --skip-existing")
            with prog.lock:  # keeps the progress line out of the question
                sys.stderr.write("\n")
                while True:
                    try:
                        a = input(f"{f.dst} already exists {where}. Overwrite all, Skip all or Cancel transfer? [o/s/c] ").strip().lower()
                    except EOFError:
                        a = "c"
                    if a[:1] in ("o", "s", "c"):
                        break
            if a[:1] == "c":
                policy[0] = "cancel"
                raise Cancelled("transfer cancelled")
            policy[0] = "overwrite" if a[:1] == "o" else "skip"
            return policy[0]
    pending = collections.deque(_File(*j) for j in jobs)
    active = []
    cv = threading.Condition()
    errors = []
    at_once = max(1, min(FILES_AT_ONCE, n))

    def whole(f):  # files up to one chunk: one request
        if upload:
            with open(f.src, "rb") as fh:
                data = fh.read()
            # no offset: the Switch creates (or replaces) the file in this one request
            size = len(data)
            data, z = upload_body(cl, data)
            r, body = cl.request("PUT", f"/ul{q(f.dst)}?total={size}&x={f.xid}&queue={rep.param()}{z}", body=data,
                                 headers={"Content-Length": str(len(data)), "Content-Type": "application/octet-stream"})
            if r.status != 200:
                raise RuntimeError(f"PUT {f.dst}: HTTP {r.status} {body[:200]!r}")
        else:
            r, data = cl.request("GET", f"/dl{q(f.src)}?x={f.xid}&queue={rep.param()}{download_tag(cl)}")
            if r.status in (403, 404):
                raise Unreadable(f"{f.src}: {server_error(r, data)}")
            data = download_body(cl, r, data)
            if r.status != 200 or len(data) != f.size:
                raise RuntimeError(f"GET {f.src}: HTTP {r.status}, {len(data)} bytes")
            os.makedirs(os.path.dirname(os.path.abspath(f.dst)), exist_ok=True)
            with open(f.dst, "wb") as fh:  # written only once complete, so no half files
                fh.write(data)
        prog.add(f.size)

    def setup(f):  # bigger files: create / open, then chunks
        if upload:
            cl.api("POST", "/api/create", path=f.dst, size=f.size, x=f.xid)
            f.fd = os.open(f.src, os.O_RDONLY | BINARY)
        else:
            r, data = cl.request("GET", f"/dl{q(f.src)}?x={f.xid}", headers={"Range": "bytes=0-0"})  # can it be read?
            if r.status in (403, 404):
                raise Unreadable(f"{f.src}: {server_error(r, data)}")
            os.makedirs(os.path.dirname(os.path.abspath(f.dst)), exist_ok=True)
            f.fd = os.open(f.dst, os.O_RDWR | os.O_CREAT | os.O_TRUNC | BINARY, 0o644)
            os.ftruncate(f.fd, f.size)

    def move_chunk(f, off):
        ln = min(chunk, f.size - off)
        if upload:
            data, z = upload_body(cl, read_at(f.src, f.fd, ln, off))
            r, body = cl.request("PUT", f"/ul{q(f.dst)}?offset={off}&total={f.size}&x={f.xid}&queue={rep.param()}{z}", body=data,
                                 headers={"Content-Length": str(len(data)), "Content-Type": "application/octet-stream"})
            if r.status != 200:
                raise RuntimeError(f"PUT {f.dst}@{off}: HTTP {r.status} {body[:200]!r}")
        else:
            r, data = cl.request("GET", f"/dl{q(f.src)}?x={f.xid}&queue={rep.param()}{download_tag(cl)}", headers={"Range": f"bytes={off}-{off + ln - 1}"})
            data = download_body(cl, r, data)
            if r.status not in (200, 206) or len(data) != ln:
                raise RuntimeError(f"GET {f.src}@{off}: HTTP {r.status}, {len(data)} bytes")
            write_at(f.dst, f.fd, data, off)
        prog.add(ln)

    def close(f):
        if f.fd is not None:
            os.close(f.fd)
            f.fd = None

    def next_task():
        with cv:
            while not errors:
                if pending and len(active) < at_once:
                    f = pending.popleft()
                    active.append(f)
                    return ("start", f, 0)
                helpable = [f for f in active if f.ready and f.next_off < f.size]
                if helpable:
                    f = max(helpable, key=lambda f: f.size - f.next_off)  # the one with most left
                    off = f.next_off
                    f.next_off += chunk
                    f.busy += 1
                    return ("chunk", f, off)
                if not pending and not active:
                    return None
                cv.wait(0.5)
            return None

    def finish(f):  # with cv held
        close(f)
        active.remove(f)
        rep.file_over()
        cv.notify_all()

    def worker():
        while True:
            t = next_task()
            if t is None:
                return
            kind, f, off = t
            try:
                if kind == "start":
                    if exists(f) and decide(f) == "skip":
                        skipped.append(f)
                        with prog.lock:
                            prog.total -= f.size
                        rep.file_over(moved=False)
                        with cv:
                            active.remove(f)
                            cv.notify_all()
                        continue
                    f.started = True
                    if f.size <= chunk:
                        whole(f)
                        with cv:
                            f.left = 0
                            finish(f)
                    else:
                        setup(f)
                        with cv:
                            f.ready = True
                            cv.notify_all()
                else:
                    move_chunk(f, off)
                    with cv:
                        f.busy -= 1
                        f.left -= min(chunk, f.size - off)
                        if f.left <= 0:
                            finish(f)
            except Unreadable as e:  # left out; the rest carries on
                if upload or kind != "start":
                    with cv:
                        errors.append(e)
                        cv.notify_all()
                    return
                close(f)
                unreadable.append((f, str(e)))
                with prog.lock:
                    prog.total -= f.size
                rep.file_over(moved=False)
                with cv:
                    active.remove(f)
                    cv.notify_all()
            except Exception as e:  # noqa: BLE001
                with cv:
                    errors.append(e)
                    cv.notify_all()
                return

    ts = [threading.Thread(target=worker, daemon=True) for _ in range(max(1, n))]
    for t in ts:
        t.start()
    try:
        for t in ts:
            t.join()
    except KeyboardInterrupt:  # Ctrl+C: each connection ends with the piece it is moving
        with cv:
            errors.insert(0, KeyboardInterrupt())
            cv.notify_all()
        for t in ts:
            t.join(10)
    rep.end("cancelled" if any(isinstance(e, (Cancelled, KeyboardInterrupt)) for e in errors) else "failed" if errors else "finished")
    if errors:
        for f in list(active):
            close(f)
            if not f.started or f.left <= 0:
                continue
            try:  # do not leave a half-moved file behind
                if upload:
                    time.sleep(0.5)  # let the Switch notice the closed connection first
                    cl.api("POST", "/api/delete", path=f.dst)
                elif f.size > chunk and os.path.exists(f.dst):
                    os.unlink(f.dst)
            except (OSError, RuntimeError):
                pass
        raise errors[0]
    prog.show(final=True)
    if skipped:
        print(f"skipped {len(skipped)} file{'s' if len(skipped) > 1 else ''} already {'on the Switch' if upload else 'here'}", file=sys.stderr)
    if unreadable:
        print(f"left out {len(unreadable)} file{'s' if len(unreadable) > 1 else ''} the Switch can't read:", file=sys.stderr)
        for _, why in unreadable:
            print(f"  {why}", file=sys.stderr)
    return total - sum(f.size for f in skipped) - sum(f.size for f, _ in unreadable)


def remote_list(cl, path):
    return cl.api("GET", "/api/list", path=path)["entries"]


def remote_entry(cl, path):
    """The listing entry for path ({"name", "dir", "size", ...}), or None."""
    parent, name = os.path.split(path.rstrip("/")) if path.rstrip("/") else ("/", "")
    if not name:
        return {"name": "", "dir": True, "size": 0}
    try:
        for e in remote_list(cl, parent or "/"):
            if e["name"] == name:
                return e
    except RuntimeError:
        pass
    return None



# ---- file names Switch 2 can't store
# Switch 2 reads a name's UTF-8 as Shift-JIS: any non-ASCII character is stored
# garbled and the file is left out of every folder list (some names are refused).
# Same table as the web page.
PLAIN_TABLE = {int(k, 16): v for k, v in (e.split("=", 1) for e in "a0= ;a1=!;a2=c;a3=GBP;a4=_;a5=JPY;a6=_;a7=S;a8=;a9=(c);aa=a;ab=';ac=-;ad=;ae=(R);af=;b0=deg;b1=+-;b2=2;b3=3;b4=;b5=u;b6=P;b7=.;b8=;b9=1;ba=o;bb=';bc=1-4;bd=1-2;be=3-4;bf=_;c0=A;c1=A;c2=A;c3=A;c4=A;c5=A;c6=AE;c7=C;c8=E;c9=E;ca=E;cb=E;cc=I;cd=I;ce=I;cf=I;d0=D;d1=N;d2=O;d3=O;d4=O;d5=O;d6=O;d7=x;d8=O;d9=U;da=U;db=U;dc=U;dd=Y;de=Th;df=ss;e0=a;e1=a;e2=a;e3=a;e4=a;e5=a;e6=ae;e7=c;e8=e;e9=e;ea=e;eb=e;ec=i;ed=i;ee=i;ef=i;f0=d;f1=n;f2=o;f3=o;f4=o;f5=o;f6=o;f7=-;f8=o;f9=u;fa=u;fb=u;fc=u;fd=y;fe=th;ff=y;100=A;101=a;102=A;103=a;104=A;105=a;106=C;107=c;108=C;109=c;10a=C;10b=c;10c=C;10d=c;10e=D;10f=d;110=D;111=d;112=E;113=e;114=E;115=e;116=E;117=e;118=E;119=e;11a=E;11b=e;11c=G;11d=g;11e=G;11f=g;120=G;121=g;122=G;123=g;124=H;125=h;126=H;127=h;128=I;129=i;12a=I;12b=i;12c=I;12d=i;12e=I;12f=i;130=I;131=i;132=IJ;133=ij;134=J;135=j;136=K;137=k;138=k;139=L;13a=l;13b=L;13c=l;13d=L;13e=l;141=L;142=l;143=N;144=n;145=N;146=n;147=N;148=n;14a=N;14b=n;14c=O;14d=o;14e=O;14f=o;150=O;151=o;152=OE;153=oe;154=R;155=r;156=R;157=r;158=R;159=r;15a=S;15b=s;15c=S;15d=s;15e=S;15f=s;160=S;161=s;162=T;163=t;164=T;165=t;166=T;167=t;168=U;169=u;16a=U;16b=u;16c=U;16d=u;16e=U;16f=u;170=U;171=u;172=U;173=u;174=W;175=w;176=Y;177=y;178=Y;179=Z;17a=z;17b=Z;17c=z;17d=Z;17e=z;17f=s;1a0=O;1a1=o;1af=U;1b0=u;1c4=DZ;1c5=Dz;1c6=dz;1c7=LJ;1c8=Lj;1c9=lj;1ca=NJ;1cb=Nj;1cc=nj;1cd=A;1ce=a;1cf=I;1d0=i;1d1=O;1d2=o;1d3=U;1d4=u;1d5=U;1d6=u;1d7=U;1d8=u;1d9=U;1da=u;1db=U;1dc=u;1de=A;1df=a;1e0=A;1e1=a;1e6=G;1e7=g;1e8=K;1e9=k;1ea=O;1eb=o;1ec=O;1ed=o;1f0=j;1f1=DZ;1f2=Dz;1f3=dz;1f4=G;1f5=g;1f8=N;1f9=n;1fa=A;1fb=a;200=A;201=a;202=A;203=a;204=E;205=e;206=E;207=e;208=I;209=i;20a=I;20b=i;20c=O;20d=o;20e=O;20f=o;210=R;211=r;212=R;213=r;214=U;215=u;216=U;217=u;218=S;219=s;21a=T;21b=t;21e=H;21f=h;226=A;227=a;228=E;229=e;22a=O;22b=o;22c=O;22d=o;22e=O;22f=o;230=O;231=o;232=Y;233=y;2010=-;2011=-;2012=-;2013=-;2014=-;2015=-;2018=';2019=';201a=';201b=';201c=';201d=';201e=';201f=';2022=-;2026=...;2032=';2033=';2039=';203a=';20ac=EUR;2122=TM;2160=I;2161=II;2162=III;2163=IV;2164=V;2212=-;3000= ;301c=~;30fb=.;ff5e=~".split(";"))}


def plain_name(n):
    out, fill = [], False
    for ch in n:
        cp = ord(ch)
        if cp < 0x80:
            rep = ch
        elif 0x300 <= cp <= 0x36F:
            rep = ""
        elif 0xFF01 <= cp <= 0xFF5E:
            rep = chr(cp - 0xFEE0)
        else:
            rep = PLAIN_TABLE.get(cp)
        if rep is not None:
            out.append(rep)
            fill = False
        elif not fill:
            out.append("_")
            fill = True
    return "".join("_" if c in '\\/:*?"<>|' else c for c in "".join(out)) or "_"


class NamesCancelled(Exception):
    """Cancel the transfer queue, chosen while asking about names: nothing was sent."""


class Namer:
    """Settles the names of new files and folders on the Switch: names the
    Switch 2 can't read are collected first, then asked about all at once,
    unless --names says what to do."""
    KEEP_NOTE = "You won't see it on your Switch 2. You'll need to put the SD card in a computer to remove it."

    def __init__(self, cl, mode):
        self.cl, self.entries, self.renamed = cl, {}, []
        self.mode = mode or "ask"

    def exists(self, path):
        try:
            self.cl.api("GET", "/api/list", path=path)  # a folder (even one Switch 2 hides)
            return True
        except RuntimeError:
            return False

    def collect(self, path, folder=False):
        """Notes each part of path that needs asking about."""
        parts = path.split("/")
        for i, seg in enumerate(parts):
            orig = "/".join(parts[:i + 1])
            if seg.isascii() or orig in self.entries:
                continue
            last = i == len(parts) - 1
            # (an existing folder keeps its name: it is already there)
            self.entries[orig] = {"seg": seg, "folder": folder or not last, "value": seg if self.exists(orig) else None, "choice": None}

    def _shown(self):
        """What is asked about: not what is in a folder that won't be uploaded."""
        todo = [(o, e) for o, e in self.entries.items() if e["choice"] != "known"]
        skipped = [o for o, e in todo if e["folder"] and e["choice"] == "skip"]
        return [(o, e) for o, e in todo if not any(o.startswith(f + "/") for f in skipped)]

    @staticmethod
    def _say(text=""):
        print(text, file=sys.stderr)

    @staticmethod
    def _read(prompt):
        sys.stderr.write(prompt)
        sys.stderr.flush()
        line = sys.stdin.readline()
        if not line:
            raise NamesCancelled()
        return line.strip()

    def settle(self, single=False):
        """Asks about every name collected and not yet settled."""
        new = [e for e in self.entries.values() if e["choice"] is None]
        for e in self.entries.values():
            if e["value"] is not None and e["choice"] is None:
                e["choice"] = "known"
        new = [e for e in new if e["choice"] is None]
        if not new:
            return
        for e in new:
            e["choice"], e["text"] = "rename", plain_name(e["seg"])
        mode = self.mode
        if mode == "ask" and not sys.stdin.isatty():
            sys.exit(f"\u201c{new[0]['seg']}\u201d has characters or symbols in its name that the Switch 2 can't read. Choose what to do with --names plain, keep or skip")
        if mode in ("keep", "skip"):
            for e in new:
                e["choice"] = mode
        elif mode == "ask":
            self._ask(single)
        for o, e in self.entries.items():
            if e["choice"] == "known":
                continue
            e["value"] = None
        for o, e in self._shown():
            e["value"] = None if e["choice"] == "skip" else e["seg"] if e["choice"] == "keep" else e["text"]
            if e["value"] is not None and e["value"] != e["seg"]:
                self.renamed.append((e["seg"], e["value"]))
            e["choice"] = "known"
        for e in self.entries.values():
            e["choice"] = "known"

    def _ask(self, single):
        while True:  # the first screen
            shown = [e for _o, e in self._shown()]
            n, folders = len(shown), sum(e["folder"] for e in shown)
            noun = ("folder" if folders else "file") if n == 1 else "folders" if folders == n else "files and folders" if folders else "files"
            ex = shown[0]
            self._say()
            self._say(f"Rename this {noun}?" if n == 1 else f"Rename {n} {noun}?")
            self._say(f"The Switch 2 can't read some of the characters or symbols in {'its name' if n == 1 else 'their names'}.")
            self._say(("" if n == 1 else "For example, ") + f"\u201c{ex['seg']}\u201d will become \u201c{plain_name(ex['seg'])}\u201d.")
            self._say(f"  1  Automatically rename{'' if n == 1 else ' all'}")
            self._say("  2  More options...")
            self._say(f"  3  Cancel{'' if single else ' transfer queue'}")
            c = self._read("Choose 1-3 [1]: ") or "1"
            if c == "1":
                for e in shown:
                    e["choice"], e["text"] = "rename", plain_name(e["seg"])
                return
            if c == "3":
                raise NamesCancelled()
            if c == "2" and self._more(single):
                return

    def _more(self, single):
        """One file at a time. True when done, False: back to the first screen."""
        i = 0
        while True:
            shown = [(o, e) for o, e in self._shown()]
            if i >= len(shown):
                return True
            o, e = shown[i]
            n = len(shown)
            what = "folder" if e["folder"] else "file"
            self._say()
            self._say(f"What should happen to \u201c{e['seg']}\u201d?" + (f" ({what.capitalize()} {i + 1} of {n})" if n > 1 else ""))
            cur = {"rename": "1", "skip": "2", "keep": "3"}[e["choice"]]
            self._say(f"  1  Rename it to \u201c{e['text']}\u201d (you can type another name next)")
            if not single:
                self._say("  2  Don't upload it")
            self._say(f"  3  {'Keep its current name' if single else 'Upload it with its current name'}. {self.KEEP_NOTE}")
            self._say("  b  Back")
            c = self._read(f"Choose {'1 or 3' if single else '1-3'}, or b to go back [{cur}]: ").lower() or cur
            if c == "b":
                if i == 0:
                    return False
                i -= 1
                continue
            if c == "1":
                while True:
                    t = self._read(f"New name [{e['text']}]: ") or e["text"]
                    err = self._problem(o, e, t)
                    if not err:
                        break
                    self._say(err)
                e["choice"], e["text"] = "rename", t
            elif c == "2" and not single:
                e["choice"] = "skip"
            elif c == "3":
                e["choice"] = "keep"
            else:
                continue
            i += 1

    def _problem(self, orig, e, t):
        if any(ch in t for ch in '\\/:*?"<>|'):
            return 'A name can\'t have any of these in it: \\ / : * ? " < > |'
        if not t.isascii():
            return "This name still has characters or symbols the Switch 2 can't read."
        parent = orig.rsplit("/", 1)[0] if "/" in orig else ""
        for o, x in self._shown():
            if x is not e and x["choice"] == "rename" and (o.rsplit("/", 1)[0] if "/" in o else "") == parent and x["text"].lower() == t.lower():
                return "Another file in this upload already has this name."
        return ""

    def resolve(self, path):
        """path with every part settled; None if skipped."""
        out = []
        parts = path.split("/")
        for i, seg in enumerate(parts):
            orig = "/".join(parts[:i + 1])
            if seg.isascii():
                out.append(seg)
                continue
            v = self.entries[orig]["value"]
            if v is None:
                return None
            out.append(v)
        return "/".join(out)

    def path(self, path, folder=False, single=False):
        self.collect(path, folder)
        self.settle(single)
        return self.resolve(path)

    def name(self, name, single=False):
        e = {"seg": name}
        if name.isascii():
            return name
        key = "\0" + name  # (not a path on the Switch)
        self.entries[key] = {"seg": name, "folder": False, "value": None, "choice": None}
        self.settle(single)
        return self.entries[key]["value"]

    def report(self):
        if self.renamed:
            print("Renamed (the Switch 2 can't read some characters or symbols in the original names):", file=sys.stderr)
            for old, new in self.renamed:
                print(f"  {old} -> {new}", file=sys.stderr)


def remote_kind(cl, path):
    e = remote_entry(cl, path)
    return None if e is None else ("dir" if e["dir"] else "file")


def cmd_put(cl, a):
    *srcs, dest = a.paths
    if not srcs:
        sys.exit("upload: give local files or folders, then the destination folder on the Switch")
    t0, total = time.time(), 0
    # Several sources, a folder source or a trailing "/" mean "into this
    # folder" (created if needed); one file to a new name means "save as".
    namer = Namer(cl, a.names)
    into = len(srcs) > 1 or dest.endswith("/") or any(os.path.isdir(x) for x in srcs) or remote_kind(cl, dest) == "dir"
    # First every name, raw; then one question about all that need it; then the real names.
    raw_dest = dest.rstrip("/") or "/"
    raw_folders = [raw_dest] if into else []
    raw_jobs = []  # (local, remote, size)
    for s in srcs:
        s = s.rstrip("/\\") or s
        if os.path.isdir(s):
            base = os.path.basename(os.path.abspath(s))
            for root, _dirs, files in os.walk(s):
                rel = os.path.relpath(root, s).replace(os.sep, "/")  # Switch paths use "/"
                rdir = dest.rstrip("/") + "/" + "/".join(p for p in (base, "" if rel == "." else rel) if p)  # (dest "/" too)
                raw_folders.append(rdir or "/")
                for f in sorted(files):
                    if f.startswith("._") or f == ".DS_Store":
                        continue
                    raw_jobs.append((os.path.join(root, f), rdir + "/" + f, os.path.getsize(os.path.join(root, f))))
        else:
            raw_jobs.append((s, dest.rstrip("/") + "/" + os.path.basename(s) if into else dest, os.path.getsize(s)))
    for d in raw_folders:
        namer.collect(d, folder=True)
    for _l, r, _n in raw_jobs:
        namer.collect(r)
    namer.settle()
    folders = [x for x in (namer.resolve(d) for d in raw_folders) if x is not None]  # (a skipped folder: what is in it too)
    jobs = [(l, x, n) for l, r, n in raw_jobs for x in [namer.resolve(r)] if x is not None]
    namer.report()
    for d in folders:
        cl.api("POST", "/api/mkdir", path=d)
    total += transfer_batch(cl, jobs, a.connections, a.chunk, upload=True, on_exists=a.on_exists)
    el = time.time() - t0
    print(f"uploaded {human(total)} in {el:.1f} s = {total / max(el, 1e-6) / (1 << 20):.2f} MB/s with {a.connections} connections")


def confirm_in_use(left, verb="download"):
    """NAND and firmware: files the console has open, and installed system
    files (never read: that can lock up the console), can't be transferred.
    left: [(path, blocked)]. Lists them and asks whether to go on without them
    (scripts go on)."""
    if not left:
        return True
    n = len(left)
    for blocked, text in ((False, "in use by the console, so {they} can't currently be read or transferred:"),
                          (True, "installed system files, which SW2Transfer doesn't read because reading {them} can lock up the console:")):
        group = [p for p, b in left if b == blocked]
        if not group:
            continue
        k = len(group)
        head = (f"These {k} files are " if k > 1 else "This file is ") + text.format(they="they" if k > 1 else "it", them="them" if k > 1 else "it")
        if blocked and k == 1:
            head = head.replace("installed system files", "an installed system file")
        print(head, file=sys.stderr)
        for x in group:
            print(f"  {x}", file=sys.stderr)
    if not sys.stdin.isatty():
        print(f"starting the {verb} without {'them' if n > 1 else 'it'}", file=sys.stderr)
        return True
    try:
        a = input(f"Continuing will {verb} everything else you asked for, except {'these' if n > 1 else 'this one'}. Continue? [y/N] ").strip().lower()
    except EOFError:
        a = ""
    return a[:1] == "y"


def in_use(cl, srcs):
    """The files under srcs (/:... sources only) the console won't let be read."""
    out = []
    for s in srcs:
        if not s.startswith("/:"):
            continue
        name = posixpath.basename(s.rstrip("/"))
        if not name:
            continue
        j = cl.api("GET", "/api/check", dir=posixpath.dirname(s.rstrip("/")) or "/", names=name)
        parent = posixpath.dirname(s.rstrip("/"))
        out += [(parent.rstrip("/") + "/" + u["path"], bool(u.get("blocked"))) for u in j.get("unreadable", [])]
    return out


def cmd_get_zip(cl, srcs, dest, on_exists):
    """Everything in srcs as one zip, made by the Switch as it sends it."""
    parent = {posixpath.dirname(s.rstrip("/")) or "/" for s in srcs}
    if len(parent) > 1:
        sys.exit("download --zip: everything must be in the same folder on the Switch")
    names = [posixpath.basename(s.rstrip("/")) for s in srcs]
    if not all(names):
        sys.exit("download --zip: name the files or folders to zip, not a source's top")
    zname = (names[0] if len(names) == 1 else "transfer") + ".zip"
    local = os.path.join(dest, zname) if os.path.isdir(dest) or dest.endswith(("/", os.sep)) else dest
    if os.path.exists(local) and on_exists != "overwrite":
        if on_exists == "skip":
            print(f"skipped {local}: already here", file=sys.stderr)
            return 0
        sys.exit(f"{local} already exists here: add --overwrite-existing")
    base = parent.pop()
    j = cl.api("GET", "/api/zip", dir=base, names="\n".join(names))
    if not confirm_in_use([(base.rstrip("/") + "/" + u["path"], bool(u.get("blocked"))) for u in j.get("unreadable", [])]):
        print("cancelled", file=sys.stderr)
        return 0
    size = j["size"]
    os.makedirs(os.path.dirname(os.path.abspath(local)), exist_ok=True)
    c = http.client.HTTPConnection(cl.host, cl.port, timeout=120)
    h = {"User-Agent": "sw2xfer"}
    if cl.token:
        h["Authorization"] = "Bearer " + cl.token
    prog = Progress(zname, size)
    done = 0
    try:
        c.request("GET", f"/zip/{j['token']}/{urllib.parse.quote(zname)}?queue={uuid.uuid4().hex[:20]}.1.{max(1, j['files'])}.{max(1, j['files'])}.0.{size}.0", headers=h)
        r = c.getresponse()
        if r.status != 200:
            raise RuntimeError(f"zip: HTTP {r.status} {r.read()[:200]!r}")
        with open(local, "wb") as fh:
            while True:
                b = r.read(1 << 20)
                if not b:
                    break
                fh.write(b)
                done += len(b)
                prog.add(len(b))
        if done != size:
            raise RuntimeError(f"zip: the Switch stopped after {human(done)} of {human(size)}")
    except BaseException:
        if os.path.exists(local):
            os.unlink(local)  # no half zip left behind
        raise
    finally:
        c.close()
    prog.show(final=True)
    if j.get("left"):
        print(f"left out {j['left']} file{'s' if j['left'] > 1 else ''} the Switch can't read: see NOT INCLUDED.txt in the zip", file=sys.stderr)
    print(f"saved {local}")
    return size


def cmd_get(cl, a):
    *srcs, dest = a.paths if len(a.paths) > 1 else (a.paths + ["."])
    if a.zip:
        t0 = time.time()
        total = cmd_get_zip(cl, srcs, dest, a.on_exists)
        el = time.time() - t0
        print(f"downloaded {human(total)} in {el:.1f} s = {total / max(el, 1e-6) / (1 << 20):.2f} MB/s (one connection)")
        return
    t0, total = time.time(), 0
    # Same rule as upload: several sources or an existing folder = "into".
    into = len(srcs) > 1 or os.path.isdir(dest) or dest.endswith(("/", os.sep))
    if into:
        os.makedirs(dest, exist_ok=True)

    jobs = []  # (remote, local, size)

    def get_tree(rpath, ldir):
        os.makedirs(ldir, exist_ok=True)
        for e in remote_list(cl, rpath):
            rp = rpath.rstrip("/") + "/" + e["name"]
            if rp in locked:
                continue
            if e["dir"]:
                get_tree(rp, os.path.join(ldir, e["name"]))
            else:
                jobs.append((rp, os.path.join(ldir, e["name"]), e["size"]))

    locked = in_use(cl, srcs)
    if not confirm_in_use(locked):
        sys.exit("cancelled")
    locked = {p for p, _ in locked}

    for s in srcs:
        e = remote_entry(cl, s)
        if e is None:
            sys.exit(f"download: {s} not found on the Switch")
        if e["dir"]:
            get_tree(s, os.path.join(dest, os.path.basename(s.rstrip("/")) or "sd"))
        elif s not in locked:
            jobs.append((s, os.path.join(dest, os.path.basename(s)) if into else dest, e["size"]))
    # Firmware, NAND and game card (/:...): one connection, one request at a
    # time is safest for the console (the Switch also reads them one at a time).
    n = 1 if any(s.startswith("/:") for s in srcs) else a.connections
    total += transfer_batch(cl, jobs, n, a.chunk, upload=False, on_exists=a.on_exists)
    el = time.time() - t0
    print(f"downloaded {human(total)} in {el:.1f} s = {total / max(el, 1e-6) / (1 << 20):.2f} MB/s with {n} connection{'s' if n > 1 else ''}")


def cmd_ls(cl, a):
    path = a.paths[0] if a.paths else "/"
    for e in sorted(remote_list(cl, path), key=lambda e: (not e["dir"], e["name"].lower())):
        print(f"{'<dir>':>12}  {e['name']}/" if e["dir"] else f"{e['size']:>12}  {e['name']}")


def cmd_checksum(cl, a):
    # The Switch reads each file and works out its SHA-256; printed like sha256sum.
    if not a.paths:
        raise RuntimeError("give one or more files on the Switch, e.g. checksum /path/file")
    for path in a.paths:
        job = cl.api("POST", "/api/checksum", path=path)["job"]
        shown = False
        while True:
            j = next((j for j in cl.api("GET", "/api/jobs")["jobs"] if j["id"] == job), None)
            if j is None:
                raise RuntimeError(f"{path}: the Switch lost track of the checksum")
            if j["state"] == "done":
                if shown:
                    sys.stderr.write("\r" + " " * 60 + "\r")
                print(f"{j['sha256']}  {path}")
                break
            if j["state"] == "failed":
                if shown:
                    sys.stderr.write("\n")
                raise Cancelled() if j["error"] == "cancelled" else RuntimeError(f"{path}: {j['error']}")
            if j["total"] > (64 << 20) and sys.stderr.isatty():
                pct = 100 * j["done"] / j["total"] if j["total"] else 0
                sys.stderr.write(f"\rchecksum {pct:5.1f}%  {posixpath.basename(path)[:40]}")
                sys.stderr.flush()
                shown = True
            time.sleep(0.3)


def cmd_bench(cl, a):
    import tempfile
    size = a.size
    remote = a.paths[0] if a.paths else "/sw2transfer-bench.bin"
    if remote_kind(cl, remote) is not None:
        sys.exit(f"bench: {remote} already exists; pick a new file name")
    with tempfile.TemporaryDirectory() as td:
        src, back = os.path.join(td, "up.bin"), os.path.join(td, "down.bin")
        with open(src, "wb") as f:
            left = size
            while left:
                n = min(left, 8 << 20)
                f.write(os.urandom(n))
                left -= n
        for n in a.levels:
            t0 = time.time()
            upload_file(cl, src, remote, n, a.chunk)
            up = size / (time.time() - t0) / (1 << 20)
            t0 = time.time()
            download_file(cl, remote, back, n, a.chunk)
            down = size / (time.time() - t0) / (1 << 20)
            same = open(src, "rb").read() == open(back, "rb").read()
            print(f"{n:2d} connections: upload {up:7.2f} MB/s, download {down:7.2f} MB/s, {'verified' if same else 'MISMATCH'}")
    cl.api("POST", "/api/delete", path=remote)


MAX_CONNECTIONS = 8  # the most one transfer uses


def main():
    p = argparse.ArgumentParser(description="Multi-connection transfers to SW2Transfer on the Switch 2.",
                                formatter_class=argparse.RawDescriptionHelpFormatter, epilog=__doc__)
    p.add_argument("cmd", choices=["upload", "download", "ls", "mkdir", "rm", "mv", "checksum", "cancel", "logout", "bench", "info", "put", "get"], metavar="command",
                   help="upload, download, ls, mkdir, rm, mv, checksum, cancel, logout, bench, info")
    p.add_argument("paths", nargs="*")
    p.add_argument("--host", default=DEFAULT_HOST)
    p.add_argument("--port", type=int, default=6967)
    p.add_argument("-n", "--connections", type=int, default=8, help="connections for a transfer, 1 to 8 (default 8)")
    p.add_argument("--chunk", type=parse_size, default=2 << 20)
    p.add_argument("--zstd", type=int, nargs="?", const=1, metavar="LEVEL",
                   help="upload and download: compress on the way. This is already the default, at level 1, when this Python can (Python 3.14, or the zstandard package) and the Switch takes it; give a LEVEL of 1 (fastest) to 19 for uploads (downloads are always at 1)")
    p.add_argument("--no-zstd", dest="no_zstd", action="store_true", help="upload and download: don't compress on the way")
    p.add_argument("-r", "--recursive", action="store_true")
    p.add_argument("--names", choices=["ask", "plain", "keep", "skip"],
                   help="file names with characters or symbols the Switch 2 can't read (curly quotes, long dashes, accents...): ask (default), plain (rename, e.g. Cancion for Canci\u00f3n), keep, or skip those files")
    p.add_argument("--zip", action="store_true", help="download: everything as one zip (folders kept)")
    p.add_argument("--overwrite-existing", dest="on_exists", action="store_const", const="overwrite",
                   help="replace files that already exist at the destination (no question)")
    p.add_argument("--skip-existing", dest="on_exists", action="store_const", const="skip",
                   help="leave files that already exist at the destination (no question)")
    p.add_argument("--size", type=parse_size, default=256 << 20, help="bench file size")
    p.add_argument("--levels", type=lambda s: [int(x) for x in s.split(",")], default=[1, 4, 8], help="bench connection counts, each 1 to 8")
    a = p.parse_args()
    # More than 8 connections is slower, not faster: the Switch shares its transfer memory between them.
    if not 1 <= a.connections <= MAX_CONNECTIONS:
        n = min(max(a.connections, 1), MAX_CONNECTIONS)
        print(f"A transfer uses 1 to {MAX_CONNECTIONS} connections, so this one will use {n} instead of {a.connections}.", file=sys.stderr)
        a.connections = n
    if any(not 1 <= n <= MAX_CONNECTIONS for n in a.levels):
        print(f"A speed test uses 1 to {MAX_CONNECTIONS} connections, so the other levels will be left out.", file=sys.stderr)
        a.levels = [n for n in a.levels if 1 <= n <= MAX_CONNECTIONS] or [MAX_CONNECTIONS]
    if not a.host:
        p.error("give the Switch's address with --host <switch-ip> (it is shown on the Switch screen), or set SW2XFER_HOST")
    cl = Client(a.host, a.port)
    try:
        if a.cmd in ("upload", "put"):  # put/get: older names
            if not a.no_zstd:
                cl.zstd = Zstd.start(cl, a.zstd)
            if cl.zstd:
                a.chunk = cl.zstd.fit(a.chunk)
            cmd_put(cl, a)
            if cl.zstd and cl.zstd.raw and (a.zstd is not None or cl.zstd.wire < cl.zstd.raw * 0.97):  # (unasked: only when it helped)
                z = cl.zstd
                print(f"sent {human(z.wire)} for {human(z.raw)} ({100 * z.wire / z.raw:.0f}%), zstd level {z.level}")
        elif a.cmd in ("download", "get"):
            if not a.no_zstd and not a.zip:
                cl.zstd = Zstd.start(cl, a.zstd)
            cmd_get(cl, a)
            if cl.zstd and cl.zstd.down_raw and (a.zstd is not None or cl.zstd.down_wire < cl.zstd.down_raw * 0.97):
                z = cl.zstd
                print(f"received {human(z.down_wire)} for {human(z.down_raw)} ({100 * z.down_wire / z.down_raw:.0f}%), zstd level 1")
        elif a.cmd == "ls":
            cmd_ls(cl, a)
        elif a.cmd == "mkdir":
            namer = Namer(cl, a.names)
            for x in a.paths:
                x = namer.path(x, folder=True, single=True)
                cl.api("POST", "/api/mkdir", path=x)
                print(f"made {x}")
        elif a.cmd == "rm":
            for x in a.paths:
                cl.api("POST", "/api/delete", path=x, recursive="1" if a.recursive else "0")
                print(f"deleted {x}")
        elif a.cmd == "mv":
            to = a.paths[1]
            name = Namer(cl, a.names).name(posixpath.basename(to), single=True)
            if name is None:
                return  # (from: any existing name, even a hidden one)
            to = posixpath.join(posixpath.dirname(to), name)
            cl.api("POST", "/api/rename", **{"from": a.paths[0], "to": to})
            print(f"moved {a.paths[0]} -> {to}")
        elif a.cmd == "checksum":
            cmd_checksum(cl, a)
        elif a.cmd == "logout":
            t = load_tokens()
            t.pop(cl.key, None)
            save_tokens(t)
            print(f"signed out of {cl.key}")
        elif a.cmd == "cancel":
            cl.api("POST", "/api/cancel")
            print("cancelled all transfers and copies")
        elif a.cmd == "bench":
            cmd_bench(cl, a)
        elif a.cmd == "info":
            info = cl.api("GET", "/api/info")
            print(json.dumps(info, indent=2))
            if info.get("background"):
                print("Served by the SW2Transfer background plugin (runs from startup, without the app open).")
    except NamesCancelled:
        sys.exit("cancelled, nothing was uploaded")
    except Cancelled:
        sys.exit("\ncancelled (unfinished files removed)")
    except RuntimeError as e:
        sys.exit(f"error: {e}")
    except KeyboardInterrupt:
        sys.exit("\ninterrupted")


if __name__ == "__main__":
    main()
