#!/usr/bin/env python3
"""A real file both ways, plain against zstd, with the SW2Transfer zstd test app.

  zstd_game.py --host <switch-ip> /path/on/switch/file <local folder> [--port 6977] [--level 1] [-n 8] [--rest 60]

Downloads the file plain and compressed (taking turns), then uploads the copy
back plain and compressed to /sw2transfer-zstd-bench/ under another name. The
original on the Switch is only read. Every copy is checked by SHA-256 (the
Switch works out its own, once for the original and once for each upload).
The uploaded copies and, unless --keep, the local copy are deleted at the end.
"""
import argparse
import hashlib
import os
import posixpath
import sys
import time

import sw2xfer as x

FOLDER = "/sw2transfer-zstd-bench"


def sha_local(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while b := f.read(8 << 20):
            h.update(b)
    return h.hexdigest()


def sha_switch(cl, path):
    job = cl.api("POST", "/api/checksum", path=path)["job"]
    while True:
        j = next(j for j in cl.api("GET", "/api/jobs")["jobs"] if j["id"] == job)
        if j["state"] == "done":
            return j["sha256"]
        if j["state"] == "failed":
            raise RuntimeError(f"checksum: {j['error']}")
        time.sleep(1)


def rate(b, ns):
    return f"{b / ns * 1e9 / (1 << 20):7.0f}" if ns else "      -"


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("remote")
    p.add_argument("folder")
    p.add_argument("--host", required=True)
    p.add_argument("--port", type=int, default=6977)
    p.add_argument("--level", type=int, default=1)
    p.add_argument("-n", type=int, default=8)
    p.add_argument("--rest", type=int, default=60, help="seconds the SD card rests before each transfer")
    p.add_argument("--keep", action="store_true", help="keep the local copy")
    p.add_argument("--skip", default="", help="comma list of passes to leave out: down-plain,down-zstd,up-plain,up-zstd")
    a = p.parse_args()
    skip = set(filter(None, a.skip.split(",")))
    cl = x.Client(a.host, a.port, timeout=120)
    z = x.Zstd(cl, a.level)
    if not z.downloads:
        sys.exit("this test app can't compress downloads: it needs the newer build")
    x.Progress.show = lambda self, final=False: None
    e = x.remote_entry(cl, a.remote)
    if e is None or e["dir"]:
        sys.exit(f"{a.remote}: no such file on the Switch")
    size = e["size"]
    free = cl.api("GET", "/api/info")["free"]
    local = os.path.join(a.folder, posixpath.basename(a.remote))
    st = os.statvfs(a.folder)
    print(f"{a.remote}: {x.human(size)} ({size} bytes); card free {x.human(free)}, Mac free {x.human(st.f_bavail * st.f_frsize)}", flush=True)
    if free < size + (2 << 30) or st.f_bavail * st.f_frsize < size + (2 << 30):
        sys.exit("not enough free space for a copy")
    if x.remote_kind(cl, FOLDER) is not None:
        sys.exit(f"{FOLDER} is already on the Switch: delete it first")
    copy = f"{FOLDER}/{posixpath.basename(a.remote)}.copy"
    print("  pass        MB/s    secs   sent  plain blocks   Switch: compress / unpack, read / write (MB/s, one thread)", flush=True)

    def run(name, mode, fn):
        if name in skip:
            return None
        time.sleep(a.rest)
        cl.zstd = mode
        if mode:
            mode.raw = mode.wire = mode.down_raw = mode.down_wire = 0
        s0 = cl.api("GET", "/api/zstats")
        t0 = time.time()
        fn()
        el = time.time() - t0
        s1 = cl.api("GET", "/api/zstats")
        d = {k: s1[k] - s0[k] for k in s1 if k != "ok"}
        cl.zstd = None
        up = name.startswith("up")
        sent = 1.0
        if mode:
            sent = mode.wire / mode.raw if up else mode.down_wire / max(mode.down_raw, 1)
        blocks, plain = (d["blocks"], d["plainBlocks"]) if up else (d["outBlocks"], d["outPlainBlocks"])
        work = (f"unpack {rate(d['rawBytes'], d['decodeNs'])}, write {rate(d['writeBytes'], d['writeNs'])}" if up
                else f"compress {rate(d['outRawBytes'], d['encodeNs'])}, read {rate(d['outRawBytes'], d['readNs'])}")
        print(f"  {name:<10} {size / el / (1 << 20):6.1f} {el:7.1f} {100 * sent:5.1f}%  {plain:>6} of {blocks:<6} {work}", flush=True)
        return el

    bad = 0
    try:
        want = None
        for name, mode in (("down-plain", None), ("down-zstd", z)):
            if run(name, mode, lambda: x.download_file(cl, a.remote, local, a.n, 2 << 20)) is None:
                continue
            got = sha_local(local)
            if want is None:
                want = got
                print(f"    local copy sha256 {got}", flush=True)
            elif got != want:
                bad += 1
                print(f"    MISMATCH: {name} gave {got}", flush=True)
        if not os.path.exists(local):
            sys.exit("no local copy to upload")
        if want is None:
            want = sha_local(local)
        orig = sha_switch(cl, a.remote)
        print(f"    original on the Switch sha256 {orig}: {'same as the downloads' if orig == want else 'DIFFERENT from the downloads'}", flush=True)
        bad += orig != want
        cl.api("POST", "/api/mkdir", path=FOLDER)
        for name, mode in (("up-plain", None), ("up-zstd", z)):
            if run(name, mode, lambda: x.upload_file(cl, local, copy, a.n, z.fit(2 << 20) if mode else 2 << 20)) is None:
                continue
            ok = sha_switch(cl, copy) == want
            bad += not ok
            print(f"    uploaded copy {'matches' if ok else 'does NOT match'}", flush=True)
            cl.api("POST", "/api/delete", path=copy)
    finally:
        cl.zstd = None
        try:
            if x.remote_kind(cl, FOLDER) is not None:
                cl.api("POST", "/api/delete", path=FOLDER, recursive="1")
        except RuntimeError as err:
            print(f"could not remove {FOLDER}: {err}", flush=True)
        if not a.keep and os.path.exists(local):
            os.unlink(local)
    e2 = x.remote_entry(cl, a.remote)
    print(f"original still on the Switch: {'yes, ' + str(e2['size']) + ' bytes' if e2 else 'NO'}")
    print(f"{bad} check(s) FAILED" if bad else "every copy matched (SHA-256)")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
