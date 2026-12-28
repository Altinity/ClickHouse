"""Helpers of the live GCS gate that need no cluster, so the offline tests can import them without starting one."""

import hashlib
import json
import re

# The grammar this gate expects of a GCS object token: the dialect word and a generation (positive, no leading zero, at most 20 digits).
GENERATION_TOKEN = re.compile(r"generation:[1-9][0-9]{0,19}")

BATCH_DELETE_LOG_PATTERN = r"Objects with paths \["


def _opaque_generation_evidence(node, query):
    """Keep raw generations in a hidden frame and return only domain evidence plus one-way digests."""
    __tracebackhide__ = True
    node.query("SYSTEM FLUSH LOGS")
    raw = node.query(query)
    generations = raw.split("\n")
    if generations and generations[-1] == "":
        generations.pop()
    return (
        len(generations),
        bool(generations) and all(GENERATION_TOKEN.fullmatch(generation) for generation in generations),
        tuple(hashlib.sha256(generation.encode("utf-8")).hexdigest() for generation in generations),
    )


def _cas_generation_domain(node, disk):
    """Whether this disk recorded generations and every recorded value belongs to the numeric domain."""
    __tracebackhide__ = True
    count, all_numeric, _digests = _opaque_generation_evidence(
        node,
        "SELECT DISTINCT object_version FROM system.cas_log WHERE disk_name = '{}' AND object_version != '' FORMAT TSV".format(disk),
    )
    return count > 0, all_numeric


def _cas_event_generation_evidence(node, disk, blob_hash, event_type, status=""):
    """Return count, numeric-domain evidence, and an opaque digest for one CAS event generation."""
    __tracebackhide__ = True
    clauses = [
        "disk_name = '{}'".format(disk),
        "blob_hash = '{}'".format(blob_hash),
        "event_type = '{}'".format(event_type),
        "object_version != ''",
    ]
    if status:
        clauses.append("status = '{}'".format(status))
    count, all_numeric, digests = _opaque_generation_evidence(
        node,
        "SELECT object_version FROM system.cas_log WHERE {} ORDER BY event_time_microseconds FORMAT TSV".format(" AND ".join(clauses)),
    )
    return count, all_numeric, digests[0] if count == 1 else ""


def _cas_events(node, disk, query_id="", event_types=(), blob_hash=""):
    """Return attributable CAS events without ever reading configuration or authentication data."""
    __tracebackhide__ = True
    node.query("SYSTEM FLUSH LOGS")
    clauses = ["disk_name = '{}'".format(disk)]
    if query_id:
        clauses.append("query_id = '{}'".format(query_id))
    if event_types:
        clauses.append("event_type IN ({})".format(", ".join("'{}'".format(event_type) for event_type in event_types)))
    if blob_hash:
        clauses.append("blob_hash = '{}'".format(blob_hash))
    raw = node.query("SELECT event_type, blob_hash, status, reason, payload_bytes, transport FROM system.cas_log WHERE {} ORDER BY event_time_microseconds FORMAT JSONEachRow".format(" AND ".join(clauses)))
    events = [json.loads(line) for line in raw.splitlines() if line]
    for event in events:
        event.pop("object_version", None)
    return events
