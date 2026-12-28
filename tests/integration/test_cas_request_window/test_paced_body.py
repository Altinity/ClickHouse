"""Exercise the proxy and controller without a ClickHouse cluster or a live object store."""

import http.client
import http.server
import threading
import urllib.error
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack

import pytest

from helpers import cas_paced_body as paced
from helpers.s3_mocks import s3_fault_proxy as proxy


class Store(http.server.BaseHTTPRequestHandler):
    def do_PUT(self):
        self.server.puts.append((self.path, self.rfile.read(int(self.headers["Content-Length"]))))
        if self.server.status is None:
            self.close_connection = True
            return
        self.send_response(self.server.status)
        self.send_header("Content-Length", "0")
        self.end_headers()


@pytest.fixture
def servers(monkeypatch):
    with ExitStack() as stack:
        def serve(handler):
            server = stack.enter_context(proxy.ThreadingHTTPServer(("127.0.0.1", 0), handler))
            thread = threading.Thread(target=server.serve_forever, args=(0.01,))
            thread.start()
            stack.callback(thread.join)
            stack.callback(server.shutdown)
            return server

        store = serve(Store)
        store.puts = []
        store.status = 200
        monkeypatch.setattr(proxy, "UPSTREAM", "127.0.0.1:{}".format(store.server_port))
        data = serve(proxy.Handler)
        control = "http://127.0.0.1:{}".format(serve(proxy.CtlHandler).server_port)

        def put(path="/test/first", body=b"abcdef"):
            conn = http.client.HTTPConnection("127.0.0.1", data.server_port, timeout=10)
            try:
                conn.request("PUT", path, body)
                response = conn.getresponse()
                response.read()
                return response.status
            finally:
                conn.close()

        pool = stack.enter_context(ThreadPoolExecutor(max_workers=1))
        stack.callback(proxy._reset)
        yield control, store, put, pool


@pytest.mark.parametrize("threshold", [0, 6, -1, 1.5, True, None])
def test_invalid_pause_threshold(servers, threshold):
    control, _, _, _ = servers
    with pytest.raises(urllib.error.HTTPError) as error:
        paced.control_call(control, "/config", {"paced_body": {
            "prefix": "/test/", "min_content_length": 6, "pause_after_bytes": threshold}})
    assert error.value.code == 400


def assert_not_paused(control, request_id):
    with pytest.raises(urllib.error.HTTPError) as error:
        paced.control_call(control, "/resume_paced", {"request_id": request_id})
    assert error.value.code == 404


def test_pause_only_the_claimed_put(servers):
    control, store, put, pool = servers
    request_id = paced.arm_paced_body(control, "/test/", 6, pause_after_bytes=2)
    first = pool.submit(put)
    record = paced.wait_body_paused(control, request_id, 2, timeout_s=5)
    with paced.resume_paced_on_exit(control, record):
        assert_not_paused(control, request_id + 1)
        assert put("/test/second") == 200
        assert store.puts == [("/test/second", b"abcdef")]
        assert paced.wait_body_paused(control, request_id, 2, timeout_s=5)["received"] == 2
    assert_not_paused(control, request_id)
    assert first.result(timeout=5) == 200
    paced.wait_complete(control, record, timeout_s=5)
    paced.wait_upstream_ok(control, record, timeout_s=5)
    assert store.puts[-1] == ("/test/first", b"abcdef")
    events = [e for e in paced.control_call(control, "/stats")["paced_trace"] if e["event"] != "progress"]
    assert {e["request_id"] for e in events} == {request_id}
    assert [e["event"] for e in events] == ["began", "paused", "resumed", "ended", "forwarded", "upstream_result"]
    assert events[1]["bytes_read"] == events[2]["bytes_read"] == 2


@pytest.mark.parametrize("status", [503, None])
def test_successful_retry_cannot_mask_failed_put(servers, status):
    control, store, put, pool = servers
    store.status = status
    request_id = paced.arm_paced_body(control, "/test/", 6, pause_after_bytes=2)
    first = pool.submit(put)
    record = paced.wait_body_paused(control, request_id, 2, timeout_s=5)
    paced.control_call(control, "/resume_paced", {"request_id": request_id})
    assert first.result(timeout=5) == (503 if status else 502)
    store.status = 200
    assert put() == 200
    paced.wait_complete(control, record, timeout_s=5)
    with pytest.raises(AssertionError, match="503" if status else "RemoteDisconnected"):
        paced.wait_upstream_ok(control, record, timeout_s=5)
    assert paced.record_of(control, record)["upstream_result"]["status"] == status


def test_resume_is_visible_before_reader_wakes(monkeypatch):
    trace = [
        dict(event="began", request_id=1, method="PUT", key="/test/first", upload_id=None,
             part_number=None, content_length=6, rate_bytes_per_s=512, t_mono_ms=0),
        dict(event="paused", request_id=1, bytes_read=2, t_mono_ms=1),
    ]
    stats = {"paced_trace": trace, "paused_ids": [1]}
    monkeypatch.setattr(paced, "control_call", lambda *args: stats)
    assert paced.wait_body_paused("", 1, 2)["received"] == 2
    stats["paused_ids"] = []
    with pytest.raises(AssertionError, match="no longer paused"):
        paced.wait_body_paused("", 1, 2, timeout_s=1)


def test_pause_does_not_count_toward_the_upload_rate(servers, monkeypatch):
    control, _, put, pool = servers

    class Clock:
        now = 0.0

        def monotonic(self):
            return self.now

        def sleep(self, seconds):
            self.now += seconds

    clock = Clock()
    monkeypatch.setattr(proxy, "time", clock)
    monkeypatch.setattr(proxy, "PACED_DEFAULT_RECV_BUFFER", 4 << 20)
    request_id = paced.arm_paced_body(control, "/test/", 1 << 20, 512 << 10, pause_after_bytes=256 << 10)
    first = pool.submit(put, "/test/first", bytes(2 << 20))
    record = paced.wait_body_paused(control, request_id, 256 << 10, timeout_s=5)
    with paced.resume_paced_on_exit(control, record):
        assert clock.now == pytest.approx(0.5)
        clock.sleep(6)
    assert first.result(timeout=5) == 200
    ended = paced.wait_complete(control, record, timeout_s=5)
    assert ended["t_ended_mono_ms"] - ended["t_resumed_mono_ms"] == pytest.approx(3500)


@pytest.mark.parametrize("reset", [True, False])
def test_reset_or_timeout_abandons_paused_put(servers, monkeypatch, reset):
    control, store, put, pool = servers
    if not reset:
        monkeypatch.setattr(proxy, "PACED_PAUSE_TIMEOUT_S", 0.05)
    request_id = paced.arm_paced_body(control, "/test/", 6, pause_after_bytes=2)
    first = pool.submit(put)
    if reset:
        paced.wait_body_paused(control, request_id, 2, timeout_s=5)
        paced.control_call(control, "/config", {"reset": True})
    with pytest.raises((http.client.RemoteDisconnected, ConnectionResetError)):
        first.result(timeout=5)
    stats = paced.control_call(control, "/stats")
    assert stats["paused_ids"] == []
    if reset:
        assert stats["paced_trace"] == []
    else:
        assert stats["paced_trace"][-1]["outcome"] == "timeout"
    assert_not_paused(control, request_id)
    assert put("/test/next") == 200
    assert store.puts == [("/test/next", b"abcdef")]


def test_list_failure_releases_the_reader(servers):
    control, _, put, pool = servers
    request_id = paced.arm_paced_body(control, "/test/", 6, pause_after_bytes=2)
    first = pool.submit(put)
    record = paced.wait_body_paused(control, request_id, 2, timeout_s=5)
    with pytest.raises(RuntimeError, match="list failed"):
        with paced.resume_paced_on_exit(control, record):
            raise RuntimeError("list failed")
    assert first.result(timeout=5) == 200
    with pytest.raises(RuntimeError, match="list failed"):
        with paced.resume_paced_on_exit(control, record):
            raise RuntimeError("list failed")
    with pytest.raises(AssertionError, match="failed to resume paced PUT"):
        with paced.resume_paced_on_exit(control, record):
            pass
