-- `system.cas_pool_members` exposes typed columns for the lease identity and timing fields
-- (`server_uuid` as UUID, the lease times as DateTime64(3)) instead of raw String/UInt64, and the
-- repeated names as `LowCardinality(String)`, like `server_root_id` of the other `system.cas_*` tables.
-- No CA disk needs to be mounted -- the table's ColumnsDescription is static.

SELECT name, type FROM system.columns
WHERE database = 'system' AND table = 'cas_pool_members'
  AND name IN ('server_uuid', 'lease_renewal_time', 'lease_expiration_time', 'server_root_id', 'hostname')
ORDER BY name;
