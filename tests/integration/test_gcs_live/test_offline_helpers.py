"""Offline regressions of the live GCS gate's helpers: fake nodes and local files, no cluster and no credentials.

They live apart from `test.py` because its module fixture starts a real cluster whenever GCS credentials are set.
"""

import string

import pytest

from .evidence import (
    BATCH_DELETE_LOG_PATTERN,
    _cas_event_generation_evidence,
    _cas_events,
    _cas_generation_domain,
)


def test_batch_delete_log_pattern_matches_literal_prefix_via_grep_in_log(tmp_path):
    """The ordinary batch-delete matcher must survive `grep_in_log`'s regex-mode `zgrep`."""
    # Imported here: `helpers.cluster` needs the integration image's packages, which the other tests here do not.
    from helpers.cluster import ClickHouseInstance

    representative = "Objects with paths [/bucket/prefix/plain/a] were removed from S3"
    absent = "Object with path /bucket/prefix/plain/a was removed from S3"
    (tmp_path / "batch.log").write_text(representative + "\n", encoding="utf-8")
    (tmp_path / "absent.log").write_text(absent + "\n", encoding="utf-8")

    instance = object.__new__(ClickHouseInstance)
    instance.logs_dir = str(tmp_path)

    matched = instance.grep_in_log(
        BATCH_DELETE_LOG_PATTERN,
        from_host=True,
        filename="batch.log",
        only_latest=True,
    )
    missing = instance.grep_in_log(
        BATCH_DELETE_LOG_PATTERN,
        from_host=True,
        filename="absent.log",
        only_latest=True,
    )
    assert matched.strip() == representative
    assert missing == ""


def test_generation_evidence_does_not_cross_the_test_frame_boundary():
    """CAS generations stay inside traceback-hidden helpers; callers receive redacted evidence."""

    class GenerationEvidenceProbeNode:
        def query(self, query):
            if "FORMAT JSONEachRow" in query:
                return '{"event_type":"BlobCondemn","blob_hash":"probe-hash","object_version":"generation:7","status":"Ok","reason":"","payload_bytes":null,"transport":""}\n'
            return "generation:7\n"

    node = GenerationEvidenceProbeNode()
    events = _cas_events(
        node,
        "probe-disk",
        event_types=("BlobCondemn",),
        blob_hash="probe-hash",
    )
    assert events == [
        {
            "event_type": "BlobCondemn",
            "blob_hash": "probe-hash",
            "status": "Ok",
            "reason": "",
            "payload_bytes": None,
            "transport": "",
        }
    ]

    seen, all_numeric = _cas_generation_domain(node, "probe-disk")
    assert seen is True
    assert all_numeric is True

    count, numeric, generation_digest = _cas_event_generation_evidence(
        node,
        "probe-disk",
        "probe-hash",
        "BlobCondemn",
        status="Ok",
    )
    assert count == 1
    assert numeric is True
    assert len(generation_digest) == 64
    assert all(character in string.hexdigits for character in generation_digest)
    assert not any(
        value == "generation:7" or '"object_version":"generation:7"' in repr(value) for value in locals().values()
    ), "a raw generation reached the focused test frame"


@pytest.mark.parametrize(
    "body",
    [
        "generation:7\ngeneration:",
        "generation:7\netag:abc\n",
        "generation:\n",
        "generation:0\n",
        "generation:07\n",
        "generation:\u0663\n",
        "generation:123456789012345678901\n",
        '"generation:7"\n',
        'generation:7"\n',
        "generation:7 \n",
        " generation:7\n",
        "7\n",
        "",
    ],
)
def test_generation_evidence_rejects_tokens_outside_the_generation_grammar(body):
    class BodyNode:
        def query(self, query):
            return body

    _seen, all_numeric = _cas_generation_domain(BodyNode(), "probe-disk")
    assert all_numeric is False


def test_generation_evidence_accepts_the_widest_generation():
    class BodyNode:
        def query(self, query):
            return "generation:7\ngeneration:12345678901234567890\n"

    seen, all_numeric = _cas_generation_domain(BodyNode(), "probe-disk")
    assert seen is True
    assert all_numeric is True
