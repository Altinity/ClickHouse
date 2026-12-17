import json
import pytest
from datetime import datetime, timezone
import time

from helpers.iceberg_utils import (
    create_iceberg_table,
    default_upload_directory,
    default_download_directory,
    get_uuid_str,
    get_last_snapshot,
    parse_manifest_entry
)

@pytest.mark.parametrize("storage_type", ["local", "s3", "azure"])
def test_optimize(started_cluster_iceberg_with_spark, storage_type):
    instance = started_cluster_iceberg_with_spark.instances["node1"]
    spark = started_cluster_iceberg_with_spark.spark_session
    TABLE_NAME = "test_optimize_" + storage_type + "_" + get_uuid_str()

    spark.sql(
        f"""
        CREATE TABLE {TABLE_NAME} (id long, data string) USING iceberg TBLPROPERTIES ('format-version' = '2', 'write.update.mode'=
        'merge-on-read', 'write.delete.mode'='merge-on-read', 'write.merge.mode'='merge-on-read')
        """
    )
    spark.sql(f"INSERT INTO {TABLE_NAME} select id, char(id + ascii('a')) from range(10, 100)")

    default_upload_directory(
        started_cluster_iceberg_with_spark,
        storage_type,
        f"/iceberg_data/default/{TABLE_NAME}/",
        f"/iceberg_data/default/{TABLE_NAME}/",
    )

    create_iceberg_table(storage_type, instance, TABLE_NAME, started_cluster_iceberg_with_spark)
    snapshot_id = get_last_snapshot(f"/var/lib/clickhouse/user_files/iceberg_data/default/{TABLE_NAME}/")
    snapshot_timestamp = datetime.now(timezone.utc)

    time.sleep(0.1)
    assert int(instance.query(f"SELECT count() FROM {TABLE_NAME}")) == 90

    spark.sql(f"DELETE FROM {TABLE_NAME} WHERE id < 20")
    default_upload_directory(
        started_cluster_iceberg_with_spark,
        storage_type,
        f"/iceberg_data/default/{TABLE_NAME}/",
        f"/iceberg_data/default/{TABLE_NAME}/",
    )
    spark.sql(f"INSERT INTO {TABLE_NAME} select id, char(id + ascii('a')) from range(100, 110)")
    default_upload_directory(
        started_cluster_iceberg_with_spark,
        storage_type,
        f"/iceberg_data/default/{TABLE_NAME}/",
        f"/iceberg_data/default/{TABLE_NAME}/",
    )

    assert int(instance.query(f"SELECT count() FROM {TABLE_NAME}")) == 90

    instance.query(f"OPTIMIZE TABLE {TABLE_NAME};", settings={"allow_experimental_iceberg_compaction" : 1})

    assert int(instance.query(f"SELECT count() FROM {TABLE_NAME}")) == 90
    assert instance.query(f"SELECT id FROM {TABLE_NAME} ORDER BY id") == instance.query(
        "SELECT number FROM numbers(20, 90)"
    )

    # check that timetravel works with previous snapshot_ids and timestamps
    assert instance.query(f"SELECT id FROM {TABLE_NAME} ORDER BY id SETTINGS iceberg_snapshot_id = {snapshot_id}") == instance.query(
        "SELECT number FROM numbers(20, 80)"
    )

    assert instance.query(f"SELECT id FROM {TABLE_NAME} ORDER BY id SETTINGS iceberg_timestamp_ms = {int(snapshot_timestamp.timestamp() * 1000)}") == instance.query(
        "SELECT number FROM numbers(20, 80)"
    )
    if storage_type == "azure":
        return

    default_download_directory(
        started_cluster_iceberg_with_spark,
        storage_type,
        f"/var/lib/clickhouse/user_files/iceberg_data/default/{TABLE_NAME}/",
        f"/var/lib/clickhouse/user_files/iceberg_data/default/{TABLE_NAME}/",
    )
    df = spark.read.format("iceberg").load(f"/var/lib/clickhouse/user_files/iceberg_data/default/{TABLE_NAME}").collect()
    assert len(df) == 90


def get_current_manifest_entries(instance, table_name, query_id):
    """
    Live manifest entries of the table's current snapshot, as logged by a read with
    `iceberg_metadata_log_level = 'manifest_file_entry'`: a list of (raw entry JSON, ManifestEntry).
    `system.iceberg_files` is not available on this branch.
    """
    instance.query(
        f"SELECT count() FROM {table_name} SETTINGS iceberg_metadata_log_level = 'manifest_file_entry'",
        query_id=query_id,
    )
    instance.query("SYSTEM FLUSH LOGS")
    raw_entries = [
        json.loads(line)
        for line in instance.query(
            f"""
            SELECT DISTINCT content FROM system.iceberg_metadata_log
            WHERE content != '' AND content IS NOT NULL
              AND content_type = 'ManifestFileEntry' AND query_id = '{query_id}'
            """
        )
        .strip()
        .splitlines()
        if line
    ]
    # Status 2 is DELETED: such entries are logged too but are not part of the snapshot.
    return [(raw, parse_manifest_entry(raw)) for raw in raw_entries if raw.get("status") != 2]


def get_file_format(raw_entry):
    return str(raw_entry.get("data_file", {}).get("file_format", "")).upper()


def test_optimize_mixed_format_position_delete_reference_bounds(
    started_cluster_iceberg_with_spark,
):
    instance = started_cluster_iceberg_with_spark.instances["node1"]
    spark = started_cluster_iceberg_with_spark.spark_session
    storage_type = "local"
    TABLE_NAME = "test_optimize_mixed_format_bounds_" + get_uuid_str()

    # An ORC data file whose sequence number is below a position delete that references only the
    # Parquet data file. Every write is Spark's: ClickHouse refuses its own DELETE while a
    # non-Parquet data file is live in the current snapshot.
    spark.sql(
        f"""
        CREATE TABLE {TABLE_NAME} (id long, data string) USING iceberg TBLPROPERTIES (
            'format-version' = '2',
            'write.update.mode' = 'merge-on-read',
            'write.delete.mode' = 'merge-on-read',
            'write.merge.mode' = 'merge-on-read',
            'write.format.default' = 'orc',
            'write.delete.format.default' = 'parquet'
        )
        """
    )
    spark.sql(f"INSERT INTO {TABLE_NAME} select id, char(id + ascii('a')) from range(0, 10)")
    spark.sql(f"ALTER TABLE {TABLE_NAME} SET TBLPROPERTIES ('write.format.default' = 'parquet')")
    spark.sql(f"INSERT INTO {TABLE_NAME} select id, char(id + ascii('a')) from range(10, 20)")
    spark.sql(f"DELETE FROM {TABLE_NAME} WHERE id = 15")

    default_upload_directory(
        started_cluster_iceberg_with_spark,
        storage_type,
        f"/iceberg_data/default/{TABLE_NAME}/",
        f"/iceberg_data/default/{TABLE_NAME}/",
    )
    create_iceberg_table(
        storage_type, instance, TABLE_NAME, started_cluster_iceberg_with_spark
    )

    # Arming condition: the current snapshot mixes one ORC and one Parquet data file (the ORC one,
    # written first, is older than the position delete). Without that, compaction never reaches the
    # data-file format restriction and this test would pass whatever the planning pass decides.
    entries = get_current_manifest_entries(instance, TABLE_NAME, TABLE_NAME + "_manifest_entries")
    orc = [e for raw, e in entries if e.content_type == 0 and get_file_format(raw) == "ORC"]
    parquet = [e for raw, e in entries if e.content_type == 0 and get_file_format(raw) == "PARQUET"]
    deletes = [e for raw, e in entries if e.content_type == 1]
    assert (
        len(orc) == len(parquet) == len(deletes) == 1
    ), f"not the mixed-format carrier: {[raw for raw, _ in entries]}"

    # Arming condition: the position delete records reference-data-file bounds that exclude the
    # ORC data file. With no bounds recorded, a read of this snapshot throws too, and compaction
    # is then right to refuse it.
    lower, upper = deletes[0].lower_bound, deletes[0].upper_bound
    orc_path, parquet_path = orc[0].file_path, parquet[0].file_path
    assert (
        lower is not None and upper is not None
    ), f"the position delete records no reference-data-file bounds: {deletes[0].file_path}"
    # The Parquet file being inside the bounds is what makes the ORC file being outside them a
    # real exclusion.
    assert lower <= parquet_path <= upper, f"bounds ({lower}, {upper}) miss {parquet_path}"
    assert not lower <= orc_path <= upper, f"bounds ({lower}, {upper}) cover {orc_path}"

    expected_ids = instance.query("SELECT number FROM numbers(20) WHERE number != 15")
    assert instance.query(f"SELECT id FROM {TABLE_NAME} ORDER BY id") == expected_ids

    instance.query(
        f"OPTIMIZE TABLE {TABLE_NAME};",
        settings={"allow_experimental_iceberg_compaction": 1},
    )

    assert instance.query(f"SELECT id FROM {TABLE_NAME} ORDER BY id") == expected_ids
    entries = get_current_manifest_entries(instance, TABLE_NAME, TABLE_NAME + "_after_optimize")
    assert entries
    assert not [e for _, e in entries if e.content_type == 1], [raw for raw, _ in entries]


def test_optimize_position_delete_other_partition_spec(started_cluster_iceberg_with_spark):
    instance = started_cluster_iceberg_with_spark.instances["node1"]
    spark = started_cluster_iceberg_with_spark.spark_session
    TABLE_NAME = "test_optimize_delete_other_spec_" + get_uuid_str()
    table_path = f"/var/lib/clickhouse/user_files/iceberg_data/default/{TABLE_NAME}"

    # OPTIMIZE must not apply a position delete to a data file of another partition spec. An ORC
    # data file under `identity(region)` and a position delete under `truncate(1, region)` share the
    # partition tuple, and `write.data.path` places the ORC file between the two Parquet files the
    # delete references, so only the partition spec tells the ORC file apart.
    spark.sql(
        f"""
        CREATE TABLE {TABLE_NAME} (id long, region string) USING iceberg PARTITIONED BY (region)
        TBLPROPERTIES (
            'format-version' = '2',
            'write.delete.mode' = 'merge-on-read',
            'write.delete.granularity' = 'partition',
            'write.format.default' = 'orc',
            'write.data.path' = '{table_path}/data_b'
        )
        """
    )
    spark.sql(f"INSERT INTO {TABLE_NAME} VALUES (0, 'a')")
    spark.sql(f"ALTER TABLE {TABLE_NAME} REPLACE PARTITION FIELD region WITH truncate(1, region)")
    for data_dir, rows in [("data_a", "(1, 'ab'), (3, 'ab')"), ("data_c", "(2, 'ac'), (4, 'ac')")]:
        spark.sql(
            f"ALTER TABLE {TABLE_NAME} SET TBLPROPERTIES "
            f"('write.format.default' = 'parquet', 'write.data.path' = '{table_path}/{data_dir}')"
        )
        spark.sql(f"INSERT INTO {TABLE_NAME} VALUES {rows}")
    spark.sql(f"DELETE FROM {TABLE_NAME} WHERE id IN (1, 2)")

    default_upload_directory(
        started_cluster_iceberg_with_spark,
        "local",
        f"/iceberg_data/default/{TABLE_NAME}/",
        f"/iceberg_data/default/{TABLE_NAME}/",
    )
    create_iceberg_table("local", instance, TABLE_NAME, started_cluster_iceberg_with_spark)

    # Arming condition: the ORC file sorting between the two Parquet files whose deleted rows the
    # single position delete records.
    entries = get_current_manifest_entries(instance, TABLE_NAME, TABLE_NAME + "_manifest_entries")
    raw_entries = [raw for raw, _ in entries]
    orc = [e.file_path for raw, e in entries if e.content_type == 0 and get_file_format(raw) == "ORC"]
    parquet = sorted(
        e.file_path for raw, e in entries if e.content_type == 0 and get_file_format(raw) == "PARQUET"
    )
    deletes = [e for _, e in entries if e.content_type == 1]
    assert len(orc) == 1 and len(parquet) == 2 and len(deletes) == 1, raw_entries
    assert parquet[0] < orc[0] < parquet[1], raw_entries

    expected_ids = "0\n3\n4\n"
    assert instance.query(f"SELECT id FROM {TABLE_NAME} ORDER BY id") == expected_ids

    instance.query(
        f"OPTIMIZE TABLE {TABLE_NAME};",
        settings={"allow_experimental_iceberg_compaction": 1},
    )

    assert instance.query(f"SELECT id FROM {TABLE_NAME} ORDER BY id") == expected_ids
    entries = get_current_manifest_entries(instance, TABLE_NAME, TABLE_NAME + "_after_optimize")
    assert entries
    assert not [e for _, e in entries if e.content_type == 1], [raw for raw, _ in entries]
