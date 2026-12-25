#!/usr/bin/env python3
"""S3 fault-injection / list-anomaly proxy for the CA scenario suite (S22, S27).

Sits between ClickHouse and RustFS: ClickHouse's `ca` disk endpoint points at this proxy, which
forwards every request verbatim to the real RustFS upstream. SigV4 signs the `host` header, so the
proxy MUST preserve the client's Host header on the forwarded request; RustFS validates the signature
against the received Host, so forwarding it unchanged keeps auth valid while the TCP connection goes
to the upstream container.

Two fault families, both DISARMED by default (rate 0) so cluster bring-up + the CA capability probe
are never disturbed. The scenario ARMS faults for the workload window via the control port, then
disarms before the checkpoint.

- S22 (fault injection): with probability `rate`, a matched request gets a bounded transient fault:
  `503 SlowDown` / `429 SlowDown` (S3-style retryable body), artificial latency (`slow`), or a
  mid-response connection close (`reset`). Applied to GET/PUT/HEAD/POST/LIST per `methods`.
- S27 (list anomaly): for `LIST` (GET with `list-type=2`) whose `prefix` matches `list_prefix`,
  rewrite the returned XML to inject a duplicate key, or drop the continuation token — so the CA GC
  discovery/token-diff path must treat the page as ambiguous and re-read (never skip a fold).

Focused tests can additionally restrict S22 faults to a `path_substring` and an atomic
`remaining_faults` budget. The `drop_after_forward` mode records the upstream result and request
body digest, then closes the downstream connection so retry recovery can prove response-loss cases.

`slow_then_drop` waits `slow_ms`, forwards, then closes without the response. `trickle` forwards, then
sends the response in pieces spread over `slow_ms`. `trace: true` records every request at ingress
(optionally scoped by `trace_path_substring`) and `/stats` returns it as `trace`, with the proxy's
monotonic clock as `now_mono_ms`. A record names the fault it got; after a trickle, `outcome` is
`delivered` once the last piece is flushed or `disconnected` when a write fails, and
`t_last_piece_mono_ms` is when the last piece started to be written. `t_done_mono_ms` is when the
handler finished the request (response written, or a failure). With `trace_bodies: true` a record
also carries the request body as Latin-1 text when it is at most `TRACE_BODY_MAX_BYTES`, else None.

`rules` is an ordered script of `{method, path_substring, action, count}` with an optional
`body_substring`. Only the first rule with `count > 0` is consulted: a request it matches consumes one
count and gets its action, any other request gets the random decision above. `path_substring`,
`trace_path_substring` and `body_substring` are each a string or a list of strings that must all occur.
Actions: `forward`; `403`, an S3 `AccessDenied` without forwarding; `412`, an S3 `PreconditionFailed` without forwarding; `503`, a `SlowDown` without
forwarding; `hold`, which parks the request until `POST /release {id, respond: forward|503}`. A traced
parked request gets `t_release_mono_ms` when it is released. `GET /parked` lists the parked requests;
`/stats` returns the rules with their remaining counts.

Three modes for the tests that cut an upload or a download (each is armed through `/config`, claims exactly one
request atomically before its body is read, and disarms itself):

- `paced_body: {prefix, min_content_length, rate_bytes_per_s, recv_buffer_bytes, read_timeout_s, pause_after_bytes}` claims the first
  `PutObject` (a `PUT` with no query, no `x-amz-copy-source`) or `UploadPart` (`partNumber` and `uploadId` only)
  whose path starts with `prefix` and whose `Content-Length` is at least `min_content_length` (required, above 0).
  Arming answers with the `request_id` the claimed request will carry. It reads the body in small chunks on a timer
  at `rate_bytes_per_s` (default 128 KiB/s). A complete body is forwarded; a short one is never forwarded.
  Optional `pause_after_bytes` stops the reader once, until `POST /resume_paced {request_id}` resumes it at the
  same rate. `/stats` lists active `paused_ids` and traces `paused`, `resumed` and the store's `upstream_result`
  (HTTP status or null with a transport error) for that request.
  `{"unpace": {"request_id": ...}}` removes the rate limit. A paused reader still waits for `/resume_paced`
  before reading at full speed. The `unpaced` event records the byte count when the reader applies the change.
  `/stats` carries `paced_trace`: records with `event` `began` (request id, method, key, upload id, part number,
  content length, receive buffer), `progress` (bytes read, about once a second), `unpaced` and `ended` (bytes read,
  `outcome`).
  Outcomes of `ended`: `complete`; `peer_eof` (the sender closed: FIN); `peer_reset` (connection error); `timeout`
  (the proxy's read or pause expired); `proxy_error` (any other exception). A client-side request
  timeout looks like an early close (`peer_eof`), so a caller keeps its client timeouts far above the paced time and
  runs a no-signal control for each paced path. When the server closes an upload, the bytes already queued in its
  kernel send buffer are delivered before the close is seen; `unpace` drains them quickly.
- `hold_get: {prefix}` forwards the response headers of the first object `GET` under `prefix`, waits until
  `POST /release_get {id}`, then sends half of the body and closes. `/stats` carries `held_gets`.
- `fail_abort: {key, upload_id, remaining}` answers `remaining` (default 1) `DELETE`s of that key with that
  `uploadId` with 503. `/stats` carries `abort_trace` with every such `DELETE` and the status it got.

Control plane (separate port): POST /config {json}, GET /stats, GET /healthz. Deterministic: fault
decisions are driven by a seeded PRNG keyed per-request-index, so a given (seed, rate) is reproducible.
"""

import hashlib
import http.client
import http.server
import io
import json
import os
import random
import socket
import socketserver
import sys
import threading
import time
import urllib.parse

UPSTREAM = os.environ.get("RUSTFS_UPSTREAM", "rustfs1:11121")  # host:port of the real store
S3_PORT = int(os.environ.get("S3_PROXY_PORT", "11121"))
CTL_PORT = int(os.environ.get("S3_PROXY_CTL_PORT", "8474"))
TRICKLE_INTERVAL_MS = 250
TRACE_BODY_MAX_BYTES = 64 * 1024

# Runtime-mutable fault config (guarded by _cfg_lock). rate=0 => pure pass-through.
_cfg_lock = threading.Lock()
_DEFAULT_CFG = {
    "rate": 0.0,                       # fraction of matched requests that get a fault
    # subset of {503,429,slow,reset,drop_after_forward,slow_then_drop,trickle}:
    # slow_then_drop waits slow_ms, forwards, then closes without the response;
    # trickle forwards, then sends the response in pieces spread over slow_ms.
    "modes": ["503"],
    "methods": ["GET", "PUT", "HEAD", "POST"],  # HTTP methods eligible for S22 faults
    "slow_ms": 1500,                   # latency for the "slow" mode
    "seed": 1,
    "path_substring": None,            # optional request-path scope
    "trace": False,                    # record every request at ingress; returned by /stats
    "trace_path_substring": None,      # optional scope of the trace
    "trace_bodies": False,             # record small request bodies in the trace
    "remaining_faults": None,          # optional exact finite fault budget; None = legacy unlimited
    # S27 list-anomaly config (independent of the S22 fault rate):
    "list_anomaly": None,              # None | "duplicate" | "drop_token"
    "list_prefix": "roots/",           # only LIST calls whose prefix contains this are perturbed
    "rules": [],                       # ordered script; see the module docstring
    "paced_body": None,                # see the module docstring
    "hold_get": None,
    "fail_abort": None,
}
_DEFAULT_STATS = {
    "forwarded": 0,
    "faults": 0,
    "list_perturbed": 0,
    "by_mode": {},
    "drop_after_forward": [],
    "trace": [],
    "paced_trace": [],
    "abort_trace": [],
}
_cfg = dict(_DEFAULT_CFG)
_stats = dict(_DEFAULT_STATS)
_stats["by_mode"] = {}
_stats["drop_after_forward"] = []
_stats["trace"] = []
_stats["paced_trace"] = []
_stats["abort_trace"] = []
_req_index = [0]
_idx_lock = threading.Lock()
# id -> {"id", "method", "path", "t_mono_ms", "event", "respond", "trace"}; guarded by _cfg_lock.
_parked = {}
_parked_ids = [0]
# id -> {"id", "key", "t_headers_mono_ms", "t_release_mono_ms", "state", "event"}; guarded by _cfg_lock.
_held_gets = {}
_held_get_ids = [0]
_paced_ids = [0]
# Bumped by `_reset`: a claimed paced request of an earlier generation drops its connection and records nothing.
_generation = [0]
# Ids of claimed paced requests whose pacing was released by `unpace`; guarded by `_cfg_lock`.
_unpaced_ids = set()
_paused_ids = set()
_paced_condition = threading.Condition(_cfg_lock)
# If the test never resumes the PUT, the proxy should report the timeout well before the client's
# `request_timeout_ms` expires (300 s in `storage_conf_cut.xml`).
PACED_PAUSE_TIMEOUT_S = 120
PACED_DEFAULT_RATE = 128 * 1024
PACED_TICK_S = 0.1
PACED_UNPACED_CHUNK = 1 << 20
PACED_UNPACED_RECV_BUFFER = 4 << 20
PACED_PROGRESS_S = 1.0
PACED_DEFAULT_RECV_BUFFER = 4096
PACED_DEFAULT_READ_TIMEOUT_S = 30
HELD_GET_MAX_WAIT_S = 600
# Hop-by-hop headers and `Expect`: the proxy sends the buffered body at once, so a relayed `Expect: 100-continue`
# would make the upstream reply with an interim 100 that `getresponse` would misread.
_HOP_HEADERS = {"transfer-encoding", "expect", "connection", "keep-alive", "proxy-connection",
                "te", "trailer", "upgrade"}


def _get_cfg():
    with _cfg_lock:
        return dict(_cfg)


def _next_index():
    with _idx_lock:
        _req_index[0] += 1
        return _req_index[0]


def _bump(stat, key=None):
    with _cfg_lock:
        if key is None:
            _stats[stat] = _stats.get(stat, 0) + 1
        else:
            _stats[stat][key] = _stats[stat].get(key, 0) + 1


def _record_drop_after_forward(method, path, body, upstream_status, upstream_etag):
    record = {
        "method": method,
        "path": path,
        "request_body_sha256": hashlib.sha256(body).hexdigest(),
        "upstream_status": upstream_status,
        "upstream_etag": upstream_etag,
    }
    with _cfg_lock:
        records = _stats["drop_after_forward"]
        records.append(record)
        del records[:-64]


def _release(record, respond):
    record["respond"] = respond
    if record["trace"] is not None:
        record["trace"]["t_release_mono_ms"] = time.monotonic() * 1000.0
    record["event"].set()


def _reset():
    with _cfg_lock:
        # A parked handler thread must not outlive the test that parked it.
        for record in _parked.values():
            _release(record, "503")
        _parked.clear()
        for held in _held_gets.values():
            held["event"].set()
        _held_gets.clear()
        _generation[0] += 1
        _unpaced_ids.clear()
        _paused_ids.clear()
        _paced_condition.notify_all()
        _cfg.clear()
        _cfg.update(_DEFAULT_CFG)
        _stats.clear()
        _stats.update(_DEFAULT_STATS)
        _stats["by_mode"] = {}
        _stats["drop_after_forward"] = []
        _stats["trace"] = []
        _stats["paced_trace"] = []
        _stats["abort_trace"] = []
        with _idx_lock:
            _req_index[0] = 0


_SLOWDOWN_BODY = (b'<?xml version="1.0" encoding="UTF-8"?>'
                  b'<Error><Code>SlowDown</Code><Message>Please reduce your request rate.</Message>'
                  b'<Resource>/</Resource><RequestId>fault-proxy</RequestId></Error>')
_ACCESS_DENIED_BODY = (b'<?xml version="1.0" encoding="UTF-8"?>'
                       b'<Error><Code>AccessDenied</Code><Message>Access Denied</Message>'
                       b'<Resource>/</Resource><RequestId>fault-proxy</RequestId></Error>')
_PRECONDITION_FAILED_BODY = (b'<?xml version="1.0" encoding="UTF-8"?>'
                             b'<Error><Code>PreconditionFailed</Code>'
                             b'<Message>At least one of the pre-conditions you specified did not hold</Message>'
                             b'<Resource>/</Resource><RequestId>fault-proxy</RequestId></Error>')


def _path_matches(path, substring):
    if substring is None:
        return True
    substrings = [substring] if isinstance(substring, str) else substring
    return all(s in (path or "") for s in substrings)


def _body_matches(body, substring):
    return _path_matches(body.decode("latin-1"), substring)


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *a):
        pass  # quiet

    # --- fault decision -----------------------------------------------------
    def _admit(self, ingress_mono_ms):
        """Consumes the head rule, publishes the trace record and parks a held request in one critical section, so
        a concurrent `/config` reset or `/release` sees all three or none of them. Returns the rule's action and the
        parked record."""
        with _cfg_lock:
            action = None
            head = next((r for r in _cfg["rules"] if r["count"] > 0), None)
            if (head is not None and head["method"] == self.command and _path_matches(self.path, head["path_substring"])
                    and _body_matches(self._cached_body, head.get("body_substring"))):
                head["count"] -= 1
                action = head["action"]
            if _cfg["trace"] and _path_matches(self.path, _cfg.get("trace_path_substring")):
                body = None
                if _cfg.get("trace_bodies") and len(self._cached_body) <= TRACE_BODY_MAX_BYTES:
                    body = self._cached_body.decode("latin-1")
                # Every key exists before the record is published; later fields start as None.
                self._trace_record = {"t_mono_ms": ingress_mono_ms, "method": self.command, "path": self.path,
                                      "fault": None, "rule": action, "status": None, "outcome": None,
                                      "t_last_piece_mono_ms": None, "t_release_mono_ms": None, "t_done_mono_ms": None,
                                      "body": body}
                _stats["trace"].append(self._trace_record)
            parked = None
            if action == "hold":
                _parked_ids[0] += 1
                parked = {"id": _parked_ids[0], "method": self.command, "path": self.path, "t_mono_ms": ingress_mono_ms,
                          "event": threading.Event(), "respond": None, "trace": self._trace_record}
                _parked[parked["id"]] = parked
            return action, parked

    def _should_fault(self, cfg):
        # Keep the original unscoped decision path byte-for-byte: existing scenario configs omit
        # both new fields and therefore retain their request-index/seed behavior.
        if cfg.get("path_substring") is None and cfg.get("remaining_faults") is None:
            if cfg["rate"] <= 0 or self.command not in cfg["methods"]:
                return None
            idx = _next_index()
            rng = random.Random(f"{cfg['seed']}:{idx}")
            if rng.random() < cfg["rate"]:
                return rng.choice(cfg["modes"]) if cfg["modes"] else None
            return None

        # A scoped finite rule is one atomic decision. In particular, concurrent matching requests
        # cannot all observe the same positive remaining count and over-consume the configured budget.
        with _cfg_lock:
            current = _cfg
            if current["rate"] <= 0 or self.command not in current["methods"]:
                return None
            if not _path_matches(self.path, current.get("path_substring")):
                return None
            remaining = current.get("remaining_faults")
            if remaining is not None and remaining <= 0:
                return None
            idx = _next_index()
            rng = random.Random(f"{current['seed']}:{idx}")
            if rng.random() >= current["rate"]:
                return None
            mode = rng.choice(current["modes"]) if current["modes"] else None
            if mode is not None and remaining is not None:
                current["remaining_faults"] = remaining - 1
            return mode

    def _send_error(self, code, body):
        self._trace_status(code)
        self.send_response(code)
        self.send_header("Content-Type", "application/xml")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "keep-alive")
        self.end_headers()
        self.wfile.write(body)

    def _hold(self, parked):
        parked["event"].wait()
        if parked["respond"] == "forward":
            self._forward()
        else:
            self._send_error(503, _SLOWDOWN_BODY)

    def _apply_rule(self, action, parked):
        _bump("by_mode", "rule_" + action)
        if action == "forward":
            self._forward()
        elif action == "403":
            self._send_error(403, _ACCESS_DENIED_BODY)
        elif action == "412":
            self._send_error(412, _PRECONDITION_FAILED_BODY)
        elif action == "503":
            self._send_error(503, _SLOWDOWN_BODY)
        elif action == "hold":
            self._hold(parked)
        else:
            raise ValueError(f"unknown rule action {action}")

    def _emit_fault(self, mode):
        _bump("faults")
        _bump("by_mode", mode)
        if mode in ("503", "429"):
            self._send_error(503 if mode == "503" else 429, _SLOWDOWN_BODY)
        elif mode == "slow":
            time.sleep(_get_cfg()["slow_ms"] / 1000.0)
            self._forward()  # after the delay, serve the real response
        elif mode == "reset":
            # Abruptly close the connection with no valid response -> client sees a transport error.
            try:
                self.close_connection = True
                self.connection.close()
            except Exception:
                pass
        elif mode == "drop_after_forward":
            self._forward(drop_after_forward=True)
        elif mode == "slow_then_drop":
            time.sleep(_get_cfg()["slow_ms"] / 1000.0)
            self._forward(drop_after_forward=True)
        elif mode == "trickle":
            self._forward(trickle=True)

    # --- paced body, held GET, failed abort ---------------------------------
    def _claim_paced(self):
        """Atomically disarms `paced_body` and returns its config when this request is the one to pace: a
        `PutObject` or an `UploadPart` with the armed prefix and size. Tagging, ACL and copy requests never match."""
        if self.command != "PUT" or self.headers.get("x-amz-copy-source") is not None:
            return None
        length = self.headers.get("Content-Length")
        if length is None:
            return None
        parsed = urllib.parse.urlparse(self.path)
        query = set(urllib.parse.parse_qs(parsed.query, keep_blank_values=True))
        if query not in (set(), {"partNumber", "uploadId"}):
            return None
        with _cfg_lock:
            armed = _cfg.get("paced_body")
            if (armed is None or not parsed.path.startswith(armed["prefix"])
                    or int(length) < armed["min_content_length"]):
                return None
            _cfg["paced_body"] = None
            return dict(armed, generation=_generation[0])

    def _paced_event_locked(self, claim, **fields):
        if claim["generation"] != _generation[0]:
            return False
        _stats["paced_trace"].append(dict(fields, request_id=claim["request_id"], t_mono_ms=time.monotonic() * 1000.0))
        return True

    def _paced_event(self, claim, **fields):
        """Append the event. Return False if a reset invalidated the claim."""
        with _cfg_lock:
            return self._paced_event_locked(claim, **fields)

    def _pause_paced(self, claim, received):
        """Return the time excluded from pacing, or None if reset invalidated this request."""
        request_id = claim["request_id"]
        with _paced_condition:
            if not self._paced_event_locked(claim, event="paused", bytes_read=received):
                return None
            _paused_ids.add(request_id)
            paused_at = time.monotonic()
            try:
                resumed = _paced_condition.wait_for(
                    lambda: request_id not in _paused_ids or claim["generation"] != _generation[0],
                    timeout=PACED_PAUSE_TIMEOUT_S)
            finally:
                _paused_ids.discard(request_id)
            if claim["generation"] != _generation[0]:
                return None
            if not resumed:
                raise TimeoutError("paced body was not resumed")
            self._paced_event_locked(claim, event="resumed", bytes_read=received)
            return time.monotonic() - paused_at

    def _paced_body(self, claim):
        """Reads the claimed body at the configured rate. A complete body goes upstream; any other end closes the
        connection and forwards nothing."""
        length = int(self.headers["Content-Length"])
        rate = int(claim.get("rate_bytes_per_s", PACED_DEFAULT_RATE))
        query = urllib.parse.parse_qs(urllib.parse.urlparse(self.path).query)
        sock = self.connection
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, int(claim.get("recv_buffer_bytes", PACED_DEFAULT_RECV_BUFFER)))
        sock.settimeout(claim.get("read_timeout_s", PACED_DEFAULT_READ_TIMEOUT_S))
        self._paced_event(
            claim, event="began", method=self.command, key=urllib.parse.unquote(urllib.parse.urlparse(self.path).path),
            upload_id=(query.get("uploadId") or [None])[0], part_number=(query.get("partNumber") or [None])[0],
            content_length=length, rate_bytes_per_s=rate, rcvbuf=sock.getsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF))
        body = bytearray()
        start = next_progress = time.monotonic()
        outcome = None
        error = None
        unpaced = False
        pause_after = claim.get("pause_after_bytes")
        try:
            while len(body) < length:
                if not unpaced:
                    with _cfg_lock:
                        unpaced = claim["request_id"] in _unpaced_ids
                    if unpaced:
                        self._paced_event(claim, event="unpaced", bytes_read=len(body))
                        # The small receive buffer of the paced read caps the transfer by itself (measured: tens of
                        # KiB/s); raising it alone does not help, the window clamp has to be raised as well.
                        sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, PACED_UNPACED_RECV_BUFFER)
                        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_WINDOW_CLAMP, PACED_UNPACED_RECV_BUFFER)
                chunk = PACED_UNPACED_CHUNK if unpaced else max(1, int(rate * PACED_TICK_S))
                if pause_after is not None and len(body) < pause_after:
                    chunk = min(chunk, pause_after - len(body))
                data = self.rfile.read1(min(chunk, length - len(body)))
                if not data:
                    outcome = "peer_eof"
                    break
                body += data
                now = time.monotonic()
                if now >= next_progress:
                    next_progress = now + PACED_PROGRESS_S
                    if not self._paced_event(claim, event="progress", bytes_read=len(body)):
                        self._abandon()
                        return
                pause = start + len(body) / rate - now
                if pause > 0 and not unpaced:
                    time.sleep(pause)
                if len(body) == pause_after:
                    elapsed = self._pause_paced(claim, len(body))
                    if elapsed is None:
                        self._abandon()
                        return
                    # Exclude the listing from elapsed time so the reader cannot catch up in a burst.
                    start += elapsed
            else:
                outcome = "complete"
        except TimeoutError:
            outcome = "timeout"
        except ConnectionError as e:
            outcome = "peer_reset"
            error = repr(e)
        except Exception as e:
            outcome = "proxy_error"
            error = repr(e)
        if not self._paced_event(claim, event="ended", bytes_read=len(body), outcome=outcome, error=error):
            self._abandon()
            return
        if outcome != "complete":
            self._abandon()
            return
        sock.settimeout(None)
        self._cached_body = bytes(body)
        if not self._paced_event(claim, event="forwarded"):
            self._abandon()
            return
        self._forward(paced_claim=claim if pause_after is not None else None)

    def _abandon(self):
        self.close_connection = True
        try:
            self.connection.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass

    def _claim_held_get(self):
        if self.command != "GET":
            return None
        parsed = urllib.parse.urlparse(self.path)
        if "list-type" in parsed.query or "uploads" in parsed.query:
            return None
        with _cfg_lock:
            armed = _cfg.get("hold_get")
            if armed is None or not parsed.path.startswith(armed["prefix"]):
                return None
            _cfg["hold_get"] = None
            _held_get_ids[0] += 1
            held = {"id": _held_get_ids[0], "key": urllib.parse.unquote(parsed.path), "t_headers_mono_ms": None,
                    "t_release_mono_ms": None, "state": "claimed", "content_length": None, "event": threading.Event()}
            _held_gets[held["id"]] = held
            return held

    def _hold_get(self, held):
        """Sends the real response headers, waits for `/release_get`, then sends half of the body and closes."""
        conn = http.client.HTTPConnection(UPSTREAM, timeout=60)
        try:
            conn.request("GET", self.path, headers=self._upstream_headers(0))
            resp = conn.getresponse()
            data = resp.read()
        finally:
            conn.close()
        self.send_response(resp.status)
        for k, v in resp.getheaders():
            if k.lower() not in ("transfer-encoding", "connection", "content-length"):
                self.send_header(k, v)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.flush()
        with _cfg_lock:
            held["t_headers_mono_ms"] = time.monotonic() * 1000.0
            held["content_length"] = len(data)
            held["state"] = "waiting"
        held["event"].wait(HELD_GET_MAX_WAIT_S)
        try:
            self.wfile.write(data[:len(data) // 2])
            self.wfile.flush()
        except OSError:
            pass
        with _cfg_lock:
            held["state"] = "truncated"
        self._abandon()

    def _match_abort(self):
        """The key and upload id of a `DELETE` that `fail_abort` is about, else None."""
        if self.command != "DELETE":
            return None
        parsed = urllib.parse.urlparse(self.path)
        upload_id = (urllib.parse.parse_qs(parsed.query).get("uploadId") or [None])[0]
        with _cfg_lock:
            armed = _cfg.get("fail_abort")
        if armed is None or upload_id != armed["upload_id"] or urllib.parse.unquote(parsed.path) != armed["key"]:
            return None
        return armed["key"], upload_id

    def _fail_abort(self, key, upload_id):
        """Records the `DELETE`, answers it 503 while the budget lasts and forwards it afterwards."""
        with _cfg_lock:
            armed = _cfg["fail_abort"]
            inject = armed.get("remaining", 1) > 0
            if inject:
                armed["remaining"] = armed.get("remaining", 1) - 1
            self._abort_record = {"t_mono_ms": time.monotonic() * 1000.0, "key": key, "upload_id": upload_id,
                                  "injected": inject, "status": None}
            _stats["abort_trace"].append(self._abort_record)
        if inject:
            self._send_error(503, _SLOWDOWN_BODY)
        else:
            self._forward()

    # --- request body -------------------------------------------------------
    def _read_body(self):
        length = self.headers.get("Content-Length")
        if length is not None:
            return self.rfile.read(int(length))
        if self.headers.get("Transfer-Encoding", "").lower() == "chunked":
            # De-chunk into a flat body (dev-scale payloads are small).
            data = bytearray()
            while True:
                line = self.rfile.readline().strip()
                if not line:
                    continue
                size = int(line.split(b";")[0], 16)
                if size == 0:
                    self.rfile.readline()  # trailing CRLF
                    break
                data += self.rfile.read(size)
                self.rfile.readline()
            return bytes(data)
        return b""

    # --- forward to upstream ------------------------------------------------
    def _upstream_headers(self, body_length):
        """The client's headers verbatim, including `Host` so that SigV4 stays valid, minus the hop-by-hop ones."""
        headers = {k: v for k, v in self.headers.items() if k.lower() not in _HOP_HEADERS}
        headers["Content-Length"] = str(body_length)
        return headers

    def _forward(self, drop_after_forward=False, trickle=False, paced_claim=None):
        body = getattr(self, "_cached_body", None)
        if body is None:
            body = self._read_body()
        cfg = _get_cfg()
        conn = http.client.HTTPConnection(UPSTREAM, timeout=60)
        # Preserve headers verbatim (incl. Host, so SigV4 stays valid); strip hop-by-hop + Expect.
        # Expect: 100-continue MUST be dropped: http.client sends the body immediately (no 100 wait),
        # so relaying Expect makes the upstream reply with an interim 100 that getresponse() would
        # misread — corrupting the upload (observed: size-0 blobs on >=64 KiB PUTs). We already
        # buffered the full body and send it directly, so no 100-continue negotiation is needed.
        fwd_headers = self._upstream_headers(len(body))
        try:
            conn.request(self.command, self.path, body=body, headers=fwd_headers)
            resp = conn.getresponse()
            data = resp.read()
        except Exception as e:
            if paced_claim is not None:
                self._paced_event(paced_claim, event="upstream_result", status=None, error=repr(e))
            self.send_response(502)
            msg = f"proxy upstream error: {e}".encode()
            self.send_header("Content-Length", str(len(msg)))
            self.end_headers()
            self.wfile.write(msg)
            conn.close()
            return
        if paced_claim is not None:
            self._paced_event(paced_claim, event="upstream_result", status=resp.status)
        # S27: perturb LIST XML if configured and this is a matching list call.
        if (cfg.get("list_anomaly") and self.command == "GET"
                and "list-type=2" in (self.path or "") and cfg["list_prefix"] in _decode_prefix(self.path)):
            perturbed = _perturb_list_xml(data, cfg["list_anomaly"])
            if perturbed is not None:
                data = perturbed
                _bump("list_perturbed")
        _bump("forwarded")
        if os.environ.get("S3_PROXY_DEBUG") and self.command in ("HEAD", "POST"):
            print(f"[dbg-resp] {self.command} {self.path[:50]} -> {resp.status} "
                  f"upstreamCL={resp.getheader('Content-Length')} bodylen={len(data)}", flush=True)
        if drop_after_forward:
            _record_drop_after_forward(
                self.command,
                self.path,
                body,
                resp.status,
                resp.getheader("ETag") or "",
            )
            conn.close()
            self.close_connection = True
            try:
                self.connection.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            self.connection.close()
            return
        self._trace_status(resp.status)
        real_wfile = self.wfile
        if trickle:
            self.wfile = io.BytesIO()
        self.send_response(resp.status)
        is_head = (self.command == "HEAD")
        for k, v in resp.getheaders():
            # For HEAD, rustfs returns the object's real Content-Length with an EMPTY body — preserve
            # it verbatim (the CA dedup probe reads it). For methods with a body, we resend the actual
            # byte count below. Always drop hop-by-hop framing headers.
            if k.lower() in ("transfer-encoding", "connection"):
                continue
            if k.lower() == "content-length" and not is_head:
                continue
            self.send_header(k, v)
        if not is_head:
            self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        if not is_head:
            self.wfile.write(data)
        if trickle:
            # Keeps the socket active, so only a total-time bound ends the attempt.
            raw = self.wfile.getvalue()
            self.wfile = real_wfile
            pieces = max(1, int(cfg["slow_ms"] // TRICKLE_INTERVAL_MS))
            step = max(1, -(-len(raw) // pieces))
            outcome = "disconnected"
            try:
                for i in range(0, len(raw), step):
                    time.sleep(TRICKLE_INTERVAL_MS / 1000.0)
                    if i + step >= len(raw) and self._trace_record is not None:
                        self._trace_record["t_last_piece_mono_ms"] = time.monotonic() * 1000.0
                    self.wfile.write(raw[i:i + step])
                    self.wfile.flush()
                outcome = "delivered"
            finally:
                if self._trace_record is not None:
                    self._trace_record["outcome"] = outcome
        conn.close()

    def _trace_status(self, status):
        if self._trace_record is not None:
            self._trace_record["status"] = status
        if self._abort_record is not None:
            self._abort_record["status"] = status

    def _handle(self):
        self._trace_record = None
        try:
            self._dispatch()
        finally:
            if self._trace_record is not None:
                self._trace_record["t_done_mono_ms"] = time.monotonic() * 1000.0

    def _dispatch(self):
        cfg = _get_cfg()
        self._abort_record = None
        ingress_mono_ms = time.monotonic() * 1000.0
        # Claimed before the body is read: a paced body must never be buffered at full speed first.
        claim = self._claim_paced()
        if claim is not None:
            return self._paced_body(claim)
        held = self._claim_held_get()
        if held is not None:
            return self._hold_get(held)
        # Cache body once (fault paths + forward both may need it).
        try:
            self._cached_body = self._read_body()
        except Exception:
            self._cached_body = b""
        if os.environ.get("S3_PROXY_DEBUG"):
            print(f"[dbg] {self.command} {self.path[:60]} CL={self.headers.get('Content-Length')} "
                  f"TE={self.headers.get('Transfer-Encoding')} CE={self.headers.get('Content-Encoding')} "
                  f"Expect={self.headers.get('Expect')} read={len(self._cached_body)}", flush=True)
        abort = self._match_abort()
        if abort is not None:
            return self._fail_abort(*abort)
        action, parked = self._admit(ingress_mono_ms)
        mode = self._should_fault(cfg) if action is None else None
        if self._trace_record is not None:
            self._trace_record["fault"] = mode
        if action is not None:
            self._apply_rule(action, parked)
        elif mode is None:
            self._forward()
        else:
            self._emit_fault(mode)

    do_GET = _handle
    do_PUT = _handle
    do_POST = _handle
    do_HEAD = _handle
    do_DELETE = _handle


def _decode_prefix(path):
    # extract the `prefix=` query value (URL-encoded); good enough to match "roots/"
    import urllib.parse
    q = urllib.parse.urlparse(path).query
    params = urllib.parse.parse_qs(q)
    return urllib.parse.unquote(params.get("prefix", [""])[0])


def _perturb_list_xml(xml_bytes, anomaly):
    """Inject a LIST-page anomaly. 'duplicate' repeats the first <Contents> key; 'drop_token' removes
    the continuation token so the client cannot prove it saw the whole listing. Returns perturbed
    bytes, or None if there was nothing to perturb (caller keeps the original)."""
    try:
        s = xml_bytes.decode("utf-8", "replace")
    except Exception:
        return None
    if anomaly == "duplicate":
        i = s.find("<Contents>")
        j = s.find("</Contents>")
        if i == -1 or j == -1:
            return None
        block = s[i:j + len("</Contents>")]
        return (s[:j + len("</Contents>")] + block + s[j + len("</Contents>"):]).encode()
    if anomaly == "drop_token":
        import re
        out = re.sub(r"<NextContinuationToken>.*?</NextContinuationToken>", "", s)
        out = re.sub(r"<IsTruncated>true</IsTruncated>", "<IsTruncated>false</IsTruncated>", out)
        return out.encode()
    return None


class ThreadingHTTPServer(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True


class CtlHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *a):
        pass

    def _json(self, code, obj):
        body = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path.startswith("/healthz"):
            return self._json(200, {"ok": True, "upstream": UPSTREAM})
        if self.path.startswith("/stats"):
            with _cfg_lock:
                snapshot = dict(_stats)
                snapshot["by_mode"] = dict(_stats["by_mode"])
                snapshot["drop_after_forward"] = list(_stats["drop_after_forward"])
                snapshot["trace"] = [dict(r) for r in _stats["trace"]]
                snapshot["paced_trace"] = [dict(r) for r in _stats["paced_trace"]]
                snapshot["paused_ids"] = list(_paused_ids)
                snapshot["abort_trace"] = [dict(r) for r in _stats["abort_trace"]]
                snapshot["held_gets"] = [{k: v for k, v in r.items() if k != "event"} for r in _held_gets.values()]
                snapshot["rules"] = [dict(r) for r in _cfg["rules"]]
                snapshot["now_mono_ms"] = time.monotonic() * 1000.0
            return self._json(200, snapshot)
        if self.path.startswith("/parked"):
            with _cfg_lock:
                parked = [{k: r[k] for k in ("id", "method", "path", "t_mono_ms")}
                          for r in _parked.values() if r["respond"] is None]
            return self._json(200, {"parked": parked})
        self._json(404, {"error": "not found"})

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        try:
            patch = json.loads(self.rfile.read(length) or b"{}")
        except Exception as e:
            return self._json(400, {"error": f"bad json: {e}"})
        if self.path == "/resume_paced":
            request_id = patch.get("request_id")
            with _paced_condition:
                waiting = type(request_id) is int and request_id in _paused_ids
                if waiting:
                    _paused_ids.remove(request_id)
                    _paced_condition.notify_all()
            if not waiting:
                return self._json(404, {"error": "no paused PUT"})
            return self._json(200, {"ok": True})
        if self.path.startswith("/release_get"):
            with _cfg_lock:
                held = _held_gets.get(patch.get("id"))
                if held is None or held["state"] != "waiting" or held["event"].is_set():
                    return self._json(404, {"error": "no waiting held GET"})
                held["t_release_mono_ms"] = time.monotonic() * 1000.0
                held["event"].set()
            return self._json(200, {"ok": True})
        if self.path.startswith("/release"):
            respond = patch.get("respond", "forward")
            if respond not in ("forward", "503"):
                return self._json(400, {"error": f"bad respond {respond}"})
            with _cfg_lock:
                record = _parked.pop(patch.get("id"), None)
                if record is None:
                    return self._json(404, {"error": "not parked"})
                _release(record, respond)
            return self._json(200, {"ok": True})
        if not self.path.startswith("/config"):
            return self._json(404, {"error": "not found"})
        reset = bool(patch.pop("reset", False))
        if reset:
            _reset()
        unpace = patch.pop("unpace", None)
        if unpace is not None:
            with _cfg_lock:
                _unpaced_ids.add(unpace["request_id"])
        paced = patch.get("paced_body")
        if paced is not None:
            min_length = int(paced.get("min_content_length") or 0)
            if min_length <= 0:
                return self._json(400, {"error": "paced_body needs min_content_length above 0"})
            if "pause_after_bytes" in paced:
                threshold = paced["pause_after_bytes"]
                if type(threshold) is not int or not 0 < threshold < min_length:
                    return self._json(400, {"error": "pause_after_bytes must be an integer between 0 and min_content_length (exclusive)"})
            with _cfg_lock:
                _paced_ids[0] += 1
                patch["paced_body"] = dict(paced, request_id=_paced_ids[0])
        with _cfg_lock:
            if "rules" in patch:
                patch["rules"] = [dict(r) for r in patch["rules"]]
            _cfg.update(patch)
            snap = dict(_cfg)
        self._json(200, {"ok": True, "config": snap})


def main():
    s3 = ThreadingHTTPServer(("0.0.0.0", S3_PORT), Handler)
    ctl = ThreadingHTTPServer(("0.0.0.0", CTL_PORT), CtlHandler)
    print(f"[s3_fault_proxy] S3 :{S3_PORT} -> {UPSTREAM}; control :{CTL_PORT}", flush=True)
    threading.Thread(target=ctl.serve_forever, daemon=True).start()
    s3.serve_forever()


if __name__ == "__main__":
    sys.exit(main())
