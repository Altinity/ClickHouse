"""Controller side of the paced-body mode of `s3_fault_proxy.py`.

The proxy reads one selected upload body at a fixed rate and traces it (`paced_trace` in `/stats`). A request is
described by a record: `request_id`, `method`, `key`, `upload_id`, `part_number`, `content_length`,
`rate_bytes_per_s`, `received`, `outcome` (None while the body is still being read, else `complete`, `peer_eof`,
`peer_reset`, `timeout` or `proxy_error`), `t_unpaced_mono_ms`, `t_began_mono_ms` and `t_ended_mono_ms` on the proxy's
clock, and `forwarded` (True when the proxy starts forwarding the complete body). For a paused PUT, only
`upstream_result` says whether the store accepted this particular attempt.

`peer_eof` is a close by the sender, and a client-side request timeout looks the same: a caller keeps its client
timeouts far above the paced time and runs a no-signal control for every paced path.

Cutting a paced request, the pattern of a case: `wait_body_gate`, then the signal (and the statement that sets the stop
flag returns), then `release_pace`, then `wait_cut`. The bytes the sender had already queued in the kernel arrive before
its close is seen, and at the paced rate that can take longer than the deadline; `release_pace` drains them at full
speed, so a sender that stopped ends the request short (`peer_eof`, `peer_reset`) and one that did not finishes the body
(`complete`).
"""

import json
import logging
import time
import urllib.request
from contextlib import contextmanager

DEFAULT_RATE_BYTES_PER_S = 256 * 1024
CUT_OUTCOMES = ("peer_eof", "peer_reset")


def control_call(control_url, path, patch=None):
    """A JSON `GET` (no `patch`) or `POST` to the control port of the proxy; returns the decoded reply."""
    data = None if patch is None else json.dumps(patch).encode()
    request = urllib.request.Request(
        control_url + path, data=data, headers={"Content-Type": "application/json"},
        method="GET" if data is None else "POST")
    with urllib.request.urlopen(request, timeout=10) as response:
        return json.loads(response.read().decode())


def arm_paced_body(control_url, prefix, min_content_length, rate_bytes_per_s=DEFAULT_RATE_BYTES_PER_S, *, pause_after_bytes=None):
    """Arms the proxy to pace the first `PutObject` or `UploadPart` whose path starts with `prefix` and whose
    `Content-Length` is at least `min_content_length` (above 0). The mode disarms itself when it claims a request.
    Returns the request id to wait for with `wait_body_gate` or, with a pause, `wait_body_paused`."""
    assert min_content_length > 0, "a paced body needs a size lower bound, or any small PUT would be claimed"
    config = {"prefix": prefix, "min_content_length": min_content_length, "rate_bytes_per_s": rate_bytes_per_s}
    if pause_after_bytes is not None:
        config["pause_after_bytes"] = pause_after_bytes
    reply = control_call(control_url, "/config", {"paced_body": config})
    return reply["config"]["paced_body"]["request_id"]


def now_mono_ms(control_url):
    """The proxy's monotonic clock, the clock of every `t_*_mono_ms` field."""
    return control_call(control_url, "/stats")["now_mono_ms"]


def release_pace(control_url, record):
    """Remove the rate limit. A paused reader still needs an explicit `/resume_paced`."""
    control_call(control_url, "/config", {"unpace": {"request_id": record["request_id"]}})


def paced_requests(control_url):
    """The records of every claimed request, oldest first."""
    records = {}
    stats = control_call(control_url, "/stats")
    for event in stats["paced_trace"]:
        record = records.setdefault(event["request_id"], {"received": 0, "outcome": None, "t_ended_mono_ms": None, "forwarded": False})
        if event["event"] == "began":
            record.update(
                request_id=event["request_id"], method=event["method"], key=event["key"],
                upload_id=event["upload_id"], part_number=event["part_number"],
                content_length=event["content_length"], rate_bytes_per_s=event["rate_bytes_per_s"],
                t_began_mono_ms=event["t_mono_ms"])
        elif event["event"] == "forwarded":
            record["forwarded"] = True
        elif event["event"] == "upstream_result":
            record["upstream_result"] = event
        else:
            record["received"] = event["bytes_read"]
            if event["event"] == "paused":
                # The control thread removes the id before the reader wakes up and records 'resumed'.
                record["pause_active"] = event["request_id"] in stats["paused_ids"]
                record["t_paused_mono_ms"] = event["t_mono_ms"]
            if event["event"] == "resumed":
                record["t_resumed_mono_ms"] = event["t_mono_ms"]
            if event["event"] == "unpaced":
                record["t_unpaced_mono_ms"] = event["t_mono_ms"]
                record["received_at_unpace"] = event["bytes_read"]
            if event["event"] == "ended":
                record["outcome"] = event["outcome"]
                record["t_ended_mono_ms"] = event["t_mono_ms"]
    return list(records.values())


def _record(control_url, request_id):
    return next((r for r in paced_requests(control_url) if r["request_id"] == request_id), None)


def record_of(control_url, record):
    """The current record of the request that `record` describes. Fails when the proxy has no such record."""
    current = _record(control_url, record["request_id"])
    assert current is not None, "the proxy has no record of request {}".format(record["request_id"])
    return current


def wait_body_paused(control_url, request_id, pause_after_bytes, timeout_s=60):
    """Return only a pause still owned by this request in the same snapshot as its trace."""
    end = time.monotonic() + timeout_s
    last = None
    while time.monotonic() < end:
        last = _record(control_url, request_id)
        if last is not None:
            assert (last["outcome"] is None and not last["forwarded"]
                    and "t_resumed_mono_ms" not in last and "upstream_result" not in last), \
                "request has already resumed or ended: {}".format(last)
            if "t_paused_mono_ms" in last:
                assert last["pause_active"], "request is no longer paused: {}".format(last)
                assert last["received"] == pause_after_bytes < last["content_length"], last
                return last
        time.sleep(0.2)
    raise AssertionError("request {} did not pause within {} s: {}".format(request_id, timeout_s, last))


@contextmanager
def resume_paced_on_exit(control_url, record):
    """Resume even if the listing failed, keeping its exception as the primary failure."""
    succeeded = False
    try:
        yield
        succeeded = True
    finally:
        try:
            control_call(control_url, "/resume_paced", {"request_id": record["request_id"]})
        except Exception as error:
            # A timeout can end the PUT during the listing. Keep the original snapshot if the proxy is gone.
            try:
                current = _record(control_url, record["request_id"]) or record
            except Exception:
                current = record
            if succeeded:
                raise AssertionError("failed to resume paced PUT: {} ({})".format(current, error)) from error
            logging.exception("Failed to resume paced PUT after a failed check: %s", current)


def wait_upstream_ok(control_url, record, timeout_s):
    """A retry to the same key must not hide a failed attempt after the proxy read the entire body."""
    end = time.monotonic() + timeout_s
    current = record
    while time.monotonic() < end:
        current = record_of(control_url, record)
        if "upstream_result" in current:
            assert current["upstream_result"]["status"] == 200, "PUT failed: {}".format(current)
            return current
        time.sleep(0.2)
    raise AssertionError("no upstream result within {} s: {}".format(timeout_s, current))


def wait_body_gate(control_url, request_id, min_received=256 << 10, min_left_s=5, timeout_s=60):
    """Waits for the claimed request `request_id` (from `arm_paced_body`) to have received `min_received` bytes while
    at least `min_left_s` seconds of body are left at its rate: the body must outlast the signal that follows. Returns
    its record. Fails when the request ended or the time left is already too short."""
    end = time.monotonic() + timeout_s
    last = None
    while time.monotonic() < end:
        last = _record(control_url, request_id)
        if last is not None and "content_length" in last:
            assert last["outcome"] is None, "the paced request ended before the gate: {}".format(last)
            if last["received"] >= min_received:
                left_s = (last["content_length"] - last["received"]) / last["rate_bytes_per_s"]
                assert left_s >= min_left_s, "only {:.0f} s of body left at the gate: {}".format(left_s, last)
                return last
        time.sleep(0.2)
    raise AssertionError("request {} did not reach {} bytes within {} s: {}".format(request_id, min_received, timeout_s, last))


def _wait_ended(control_url, record, timeout_s):
    end = time.monotonic() + timeout_s
    current = record
    while time.monotonic() < end:
        current = _record(control_url, record["request_id"])
        if current is not None and current["outcome"] is not None:
            return current
        time.sleep(0.2)
    return None


def wait_cut(control_url, record, deadline_s, not_before_mono_ms=None, signal_mono_ms=None):
    """Asserts that the proxy saw the sender close the request early within `deadline_s` seconds from now: outcome
    `peer_eof` or `peer_reset` with fewer bytes than `Content-Length`, ended at or after `not_before_mono_ms` (the
    proxy's clock, read just before the signal) when given. A `timeout`, a `proxy_error` and a `complete` body fail.
    With `signal_mono_ms` (the proxy's clock, read before the signal statement was issued) the end must also be within
    `deadline_s` seconds of it, so a statement that itself takes long to cut cannot pass."""
    ended = _wait_ended(control_url, record, deadline_s)
    assert ended is not None, "the body was not cut within {} s: {}".format(
        deadline_s, _record(control_url, record["request_id"]))
    assert ended["outcome"] in CUT_OUTCOMES, "the body ended as {}, not cut: {}".format(ended["outcome"], ended)
    assert ended["received"] < ended["content_length"], "the cut body was complete: {}".format(ended)
    assert not_before_mono_ms is None or ended["t_ended_mono_ms"] >= not_before_mono_ms, \
        "the body ended before the signal: {}".format(ended)
    assert signal_mono_ms is None or ended["t_ended_mono_ms"] - signal_mono_ms <= deadline_s * 1000, \
        "the body ended {:.1f} s after the signal statement was issued, over {} s: {}".format(
            (ended["t_ended_mono_ms"] - signal_mono_ms) / 1000.0, deadline_s, ended)
    return ended


def wait_complete(control_url, record, timeout_s):
    """Asserts that the whole body arrived within `timeout_s` seconds from now. Returns its final record."""
    ended = _wait_ended(control_url, record, timeout_s)
    assert ended is not None, "the body did not end within {} s: {}".format(
        timeout_s, _record(control_url, record["request_id"]))
    assert ended["outcome"] == "complete", "the body ended as {}, not complete: {}".format(ended["outcome"], ended)
    assert ended["received"] == ended["content_length"], ended
    return ended
