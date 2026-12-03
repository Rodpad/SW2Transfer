#!/usr/bin/env python3
"""Reads every file in the given read-only sources on the Switch, one request
at a time, to find any that lock the console up. Nothing is saved but a log.

Files the console has open, and the files SW2Transfer never reads, are
found first with /api/check (which opens each file without reading it) and
never requested. Before each file, and before each piece of it, a line goes to the log on this
computer and is forced to disk, so after a lockup the log's last lines say
exactly what was being read. Stops at the first request that gets no answer.

    python3 tools/readall.py --host <switch-ip> /:firmware /:nand --log readall.log
"""
import argparse
import http.client
import json
import os
import sys
import time
import urllib.parse
import zlib

PIECE = 1 << 20  # bytes per request


class Log:
    def __init__(self, path):
        self.f = open(path, "a", buffering=1)
        self.t0 = time.time()

    def __call__(self, msg):
        line = f"{time.strftime('%H:%M:%S')} {time.time() - self.t0:8.1f}  {msg}"
        self.f.write(line + "\n")
        self.f.flush()
        os.fsync(self.f.fileno())
        print(line, flush=True)


def q(path):
    return urllib.parse.quote(path, safe="/:")


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("roots", nargs="+")
    ap.add_argument("--host", required=True)
    ap.add_argument("--port", type=int, default=6967)
    ap.add_argument("--log", default="readall.log")
    ap.add_argument("--skip", action="append", default=["/:nand/Contents"], help="paths not to read (default: /:nand/Contents)")
    ap.add_argument("--timeout", type=float, default=60)
    ap.add_argument("--quiet", action="store_true", help="log each piece to the file only, not the screen")
    a = ap.parse_args()
    log = Log(a.log)
    conn = [None]

    def request(path, headers=None):
        if conn[0] is None:
            conn[0] = http.client.HTTPConnection(a.host, a.port, timeout=a.timeout)
        try:
            conn[0].request("GET", path, headers=headers or {})
            r = conn[0].getresponse()
            return r.status, r.read()
        except Exception:
            conn[0].close()
            conn[0] = None
            raise

    def listing(path):
        st, body = request("/api/list?path=" + urllib.parse.quote(path))
        j = json.loads(body or b"{}")
        if st != 200 or not j.get("ok"):
            raise RuntimeError(j.get("error") or f"HTTP {st}")
        return j["entries"]

    totals = {"read": 0, "bytes": 0, "refused": 0, "errors": 0, "in use": 0, "never read": 0}

    def unreadable(path, names):
        """{name: (why, blocked)} for the files in path the console won't let be read."""
        out = {}
        for i in range(0, len(names), 40):
            group = names[i:i + 40]
            log(f"CHECK {path}: {len(group)} file(s)")
            st, body = request("/api/check?" + urllib.parse.urlencode({"dir": path, "names": "\n".join(group)}))
            j = json.loads(body or b"{}")
            if st != 200 or not j.get("ok"):
                raise RuntimeError(f"/api/check {path}: {j.get('error') or st}")
            for u in j.get("unreadable", []):
                out[u["path"]] = (u["why"], bool(u.get("blocked")))
        return out

    def read_file(path, size):
        log(f"FILE  {path} ({size} bytes)")
        crc, off = 0, 0
        while True:
            end = min(off + PIECE, size) - 1 if size else 0
            msg = f"  piece {path} @ {off}"
            if a.quiet:
                log.f.write(f"{time.strftime('%H:%M:%S')} {time.time() - log.t0:8.1f}  {msg}\n"); log.f.flush(); os.fsync(log.f.fileno())
            else:
                log(msg)
            st, data = request(f"/dl{q(path)}", {"Range": f"bytes={off}-{end}"} if size else None)
            if st in (403, 404):
                try:
                    why = json.loads(data).get("error")
                except ValueError:
                    why = f"HTTP {st}"
                log(f"  REFUSED {path}: {why}")
                totals["refused"] += 1
                return
            if st not in (200, 206):
                log(f"  ERROR {path} @ {off}: HTTP {st} {data[:120]!r}")
                totals["errors"] += 1
                return
            crc = zlib.crc32(data, crc)
            off += len(data)
            if not data or off >= size:
                break
        log(f"  OK    {path}: {off} bytes, crc {crc:08x}")
        totals["read"] += 1
        totals["bytes"] += off

    def walk(path):
        if any(path == s or path.startswith(s.rstrip("/") + "/") for s in a.skip):
            log(f"SKIP  {path}")
            return
        log(f"DIR   {path}")
        try:
            ents = listing(path)
        except RuntimeError as e:  # an answer, just not a listing: note it and go on
            log(f"  CAN'T LIST {path}: {e}")
            totals["errors"] += 1
            return
        skip = unreadable(path, [e["name"] for e in ents if not e["dir"]])
        for e in ents:
            p = path.rstrip("/") + "/" + e["name"]
            if e["dir"]:
                walk(p)
            elif any(p == s for s in a.skip):
                log(f"SKIP  {p}")
            elif e["name"] in skip:
                why, blocked = skip[e["name"]]
                log(f"{'NEVER' if blocked else 'INUSE'} {p}: {why}")
                totals["never read" if blocked else "in use"] += 1
            else:
                read_file(p, e["size"])

    log(f"=== start: {' '.join(a.roots)} on {a.host}:{a.port}, skipping {', '.join(a.skip)}")
    try:
        for r in a.roots:
            walk(r)
    except Exception as e:  # noqa: BLE001
        log(f"!!! STOPPED: {e!r} (no answer: the console may be locked up; the lines above say what was being read)")
        try:
            c = http.client.HTTPConnection(a.host, a.port, timeout=5)
            c.request("GET", "/api/info")
            log(f"    /api/info afterwards: HTTP {c.getresponse().status}")
        except Exception as e2:  # noqa: BLE001
            log(f"    /api/info afterwards: no answer ({e2!r})")
        sys.exit(1)
    log(f"=== done: {totals['read']} files read ({totals['bytes'] / 1e6:.0f} MB), {totals['in use']} in use (not requested), "
        f"{totals['never read']} never read, {totals['refused']} refused when read, {totals['errors']} errors")


if __name__ == "__main__":
    main()
