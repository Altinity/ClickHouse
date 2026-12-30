import json


def publications(node, uuid, previous=()):
    # ManifestWrite has no ref name. Join it to the transitions by manifest ID
    # within this table, and use ref-log order rather than event delivery time.
    node.query("SYSTEM FLUSH LOGS cas_log")
    rows = node.query(
        "SELECT event_type, ref_name, old_ref_name, manifest_id, ref_log_id, "
        "files.name AS paths, is_files_truncated FROM system.cas_log "
        f"WHERE disk_name = 'disk_cas_shared' AND position(namespace, '{uuid}') > 0 "
        "AND status = 'Ok' AND event_type IN ('ManifestWrite', 'RefPublish', 'RefMove', 'RefDrop', 'RefRepoint') "
        "ORDER BY ref_log_id FORMAT JSONEachRow"
    )
    files = {}
    transitions = []
    for event in map(json.loads, rows.splitlines()):
        manifest = event["manifest_id"]
        if manifest in previous:
            continue
        assert manifest, event
        if event["event_type"] == "ManifestWrite":
            assert not event["is_files_truncated"] and event["paths"], event
            assert manifest not in files
            files[manifest] = set(event["paths"])
        else:
            assert event["ref_log_id"], event
            transitions.append((event["event_type"], event["ref_name"], event["old_ref_name"], manifest))
    return files, transitions
