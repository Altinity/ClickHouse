"""Forward local S3 traffic. The control port selects one fault for matching requests."""

import http.client
import json
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import unquote

lock = threading.Lock()
fault = {}
hits = 0


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def reply(self, status, body):
        self.send_response(status)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def body(self):
        if self.headers.get("Transfer-Encoding", "").lower() != "chunked":
            return self.rfile.read(int(self.headers.get("Content-Length", 0)))
        data = bytearray()
        while True:
            size = int(self.rfile.readline().split(b";")[0], 16)
            if not size:
                while self.rfile.readline() not in (b"", b"\r\n"):
                    pass
                return bytes(data)
            data.extend(self.rfile.read(size))
            if self.rfile.read(2) != b"\r\n":
                raise ValueError("invalid chunk")


class Control(Handler):
    def do_POST(self):
        global hits
        if self.path != "/config":
            return self.send_error(404)
        config = json.loads(self.body())
        with lock:
            fault.clear()
            fault.update(config)
            hits = 0
        self.reply(200, b"{}")

    def do_GET(self):
        with lock:
            body = json.dumps({"fault": fault, "hits": hits}).encode()
        self.reply(200, body)


class Proxy(Handler):
    def forward(self):
        global hits
        body = self.body()
        path = unquote(self.path)
        with lock:
            mode = None
            delay = 0
            if (
                self.command in fault.get("methods", [])
                and fault["path"] in path
                and (not fault.get("exclude") or fault["exclude"] not in path)
            ):
                mode = fault["mode"]
                delay = fault.get("delay_s", 3)
                hits += 1
        if mode in (503, 429):
            return self.reply(mode, b"<Error><Code>SlowDown</Code><Message>Slow down</Message></Error>")
        if mode == "slow":
            time.sleep(delay)

        # Preserve the signed Host header. We already handled Expect and decoded the body.
        hop = {"expect", "connection", "transfer-encoding", "keep-alive", "content-length", "trailer", "upgrade"}
        headers = {k: v for k, v in self.headers.items() if k.lower() not in hop}
        headers["Content-Length"] = str(len(body))
        conn = http.client.HTTPConnection("store:11121", timeout=60)
        try:
            conn.request(self.command, self.path, body, headers)
            response = conn.getresponse()
            data = response.read()
        finally:
            conn.close()
        self.send_response(response.status)
        for key, value in response.getheaders():
            if key.lower() not in hop or (self.command == "HEAD" and key.lower() == "content-length"):
                self.send_header(key, value)
        if self.command != "HEAD":
            self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    do_GET = do_PUT = do_POST = do_DELETE = do_HEAD = forward


if __name__ == "__main__":
    control = ThreadingHTTPServer(("", 8474), Control)
    threading.Thread(target=control.serve_forever, daemon=True).start()
    ThreadingHTTPServer(("", 11121), Proxy).serve_forever()
