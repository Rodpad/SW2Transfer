#!/usr/bin/env python3
"""Plain against zstd uploads to the SW2Transfer zstd test app, same files, taking turns.

  zstd_bench.py --host <switch-ip> [--port 6977] [--levels 1,3] [-n 8,1] [--runs 3] [--size 512M] [files...]

Adds two made-up files to the ones given: random data (can't be compressed: what
compression costs) and zeros (nearly nothing to send: the SD card's own limit).
First measures the network alone. Every upload is checked with its SHA-256 on
the Switch (not timed) and deleted. Writes only in /sw2transfer-zstd-bench.
"""
import argparse
import hashlib
import os
import statistics
import sys
import tempfile
import threading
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
        time.sleep(0.2)


def net_only(cl, n, size):
    """MB/s into the Switch's memory over n connections, nothing written."""
    data = os.urandom(2 << 20)
    count = size // len(data)
    t0 = time.time()

    def put(_):
        r, _b = cl.request("PUT", "/api/speed", body=data, headers={"Content-Length": str(len(data))})
        if r.status != 200:
            raise RuntimeError(f"speed test: HTTP {r.status}")
    x.run_parallel(n, list(range(count)), put)
    return count * len(data) / (time.time() - t0) / (1 << 20)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("files", nargs="*")
    p.add_argument("--host", required=True)
    p.add_argument("--port", type=int, default=6977)
    p.add_argument("--levels", type=lambda s: [int(v) for v in s.split(",")], default=[1, 3])
    p.add_argument("-n", type=lambda s: [int(v) for v in s.split(",")], default=[8, 1])
    p.add_argument("--runs", type=int, default=3)
    p.add_argument("--size", type=x.parse_size, default=512 << 20, help="size of the made-up files")
    a = p.parse_args()
    cl = x.Client(a.host, a.port)
    modes = [None] + [x.Zstd(cl, v) for v in a.levels]
    x.Progress.show = lambda self, final=False: None
    if x.remote_kind(cl, FOLDER) is not None:
        sys.exit(f"{FOLDER} is already on the Switch: delete it first")
    for n in a.n:
        print(f"network alone, {n} connection(s): {net_only(cl, n, a.size):.1f} MB/s", flush=True)
    bad = 0
    try:
        cl.api("POST", "/api/mkdir", path=FOLDER)
        with tempfile.TemporaryDirectory() as td:
            rnd, zero = os.path.join(td, "random"), os.path.join(td, "zeros")
            with open(rnd, "wb") as f:
                for _ in range(a.size >> 20):
                    f.write(os.urandom(1 << 20))
            with open(zero, "wb") as f:
                f.truncate(a.size)
            for path in a.files + [rnd, zero]:
                size, want = os.path.getsize(path), sha_local(path)
                print(f"\n{os.path.basename(path)}, {x.human(size)}")
                print(f"  {'':<8} {'conns':>5} {'MB/s: middle':>13} {'(each run)':<24} {'sent':>5} {'decode':>9} {'SD write':>9}")
                for n in a.n:
                    res = {i: [] for i in range(len(modes))}
                    for _ in range(a.runs):
                        for i, z in enumerate(modes):  # taking turns, so that drift hits all alike
                            cl.zstd = z
                            if z:
                                z.raw = z.wire = 0
                            remote = f"{FOLDER}/test.bin"
                            s0 = cl.api("GET", "/api/zstats")
                            t0 = time.time()
                            x.upload_file(cl, path, remote, n, z.fit(2 << 20) if z else 2 << 20)
                            mbs = size / (time.time() - t0) / (1 << 20)
                            s1 = cl.api("GET", "/api/zstats")
                            d = {k: s1[k] - s0[k] for k in s1 if k != "ok"}
                            ok = sha_switch(cl, remote) == want
                            bad += not ok
                            if not ok:
                                print(f"  MISMATCH: {'plain' if not z else f'zstd {z.level}'}, {n} connections")
                            cl.api("POST", "/api/delete", path=remote)
                            res[i].append((mbs, z.wire / z.raw if z else 1.0, d))
                    for i, z in enumerate(modes):
                        r = res[i]
                        dec = sum(v[2]["decodeNs"] for v in r)
                        packed = sum(v[2]["rawBytes"] for v in r) if z else 0
                        wr, wb = sum(v[2]["writeNs"] for v in r), sum(v[2]["writeBytes"] for v in r)
                        # decode, SD write: speed of one thread while it does that
                        print(f"  {'plain' if not z else f'zstd {z.level}':<8} {n:>5} {statistics.median(v[0] for v in r):>13.1f} "
                              f"{'(' + ', '.join(f'{v[0]:.0f}' for v in r) + ')':<24} {100 * r[0][1]:>4.0f}% "
                              f"{packed / dec * 1e9 / (1 << 20) if dec else 0:>9.0f} {wb / wr * 1e9 / (1 << 20) if wr else 0:>9.0f}", flush=True)
    finally:
        cl.zstd = None
        cl.api("POST", "/api/delete", path=FOLDER, recursive="1")
    print(f"\n{bad} upload(s) did NOT match" if bad else "\nevery upload matched its original (SHA-256)")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
