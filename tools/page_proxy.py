#!/usr/bin/env python3
"""Try web page changes without restarting the console.

Serves romfs/web/index.html from this Mac (read fresh on every load, so just
save and reload the browser) and passes everything else (/api, /dl, ...) on to
SW2Transfer on the Switch 2: the app if it is open, the background plugin
otherwise. Open http://localhost:8967/.

    python3 tools/page_proxy.py [--switch 192.168.1.168:6967] [--port 8967]
"""
import argparse
import http.client
import http.server
import os

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "romfs", "web")
HOP = {"connection", "keep-alive", "transfer-encoding", "te", "trailer", "upgrade",
       "proxy-authorization", "proxy-authenticate", "host"}


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def page(self):
        with open(os.path.join(ROOT, "index.html"), "rb") as f:
            body = f.read()
        self.send_response(200)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Cache-Control", "no-store")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def forward(self):
        if self.command in ("GET", "HEAD") and self.path.split("?")[0] in ("/", "/index.html"):
            return self.page()
        host, _, port = self.server.switch.partition(":")
        conn = http.client.HTTPConnection(host, int(port or 6967), timeout=120)
        length = int(self.headers.get("Content-Length") or 0)
        headers = {k: v for k, v in self.headers.items() if k.lower() not in HOP}
        conn.putrequest(self.command, self.path, skip_host=True, skip_accept_encoding=True)
        conn.putheader("Host", self.server.switch)
        for k, v in headers.items():
            conn.putheader(k, v)
        conn.endheaders()
        left = length
        while left > 0:  # stream uploads through
            chunk = self.rfile.read(min(left, 1 << 20))
            if not chunk:
                break
            conn.send(chunk)
            left -= len(chunk)
        r = conn.getresponse()
        self.send_response(r.status, r.reason)
        chunked = r.getheader("Content-Length") is None and self.command != "HEAD"
        for k, v in r.getheaders():
            if k.lower() not in HOP:
                self.send_header(k, v)
        if chunked:
            self.send_header("Transfer-Encoding", "chunked")
        self.end_headers()
        while self.command != "HEAD":
            data = r.read1(1 << 20) if hasattr(r, "read1") else r.read(1 << 20)
            if not data:
                break
            self.wfile.write(b"%x\r\n%s\r\n" % (len(data), data) if chunked else data)
        if chunked:
            self.wfile.write(b"0\r\n\r\n")
        conn.close()

    do_GET = do_HEAD = do_POST = do_PUT = do_DELETE = do_PATCH = forward

    def log_message(self, fmt, *args):
        pass


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--switch", default="192.168.1.168:6967")
    ap.add_argument("--port", type=int, default=8967)
    a = ap.parse_args()
    srv = http.server.ThreadingHTTPServer(("127.0.0.1", a.port), Handler)
    srv.switch = a.switch
    print(f"Page from this Mac, the rest from {a.switch}: http://localhost:{a.port}/", flush=True)
    srv.serve_forever()


if __name__ == "__main__":
    main()
