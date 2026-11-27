\echo Use "ALTER EXTENSION pg_prism UPDATE TO '0.1.7'" to load this file. \quit

CREATE FUNCTION prism.file_storage(
    OUT database_name text, OUT database_bytes bigint, OUT wal_bytes bigint,
    OUT temp_bytes bigint, OUT total_bytes bigint, OUT allocated_bytes bigint
) RETURNS SETOF record
AS 'MODULE_PATHNAME', 'prism_file_storage'
LANGUAGE C VOLATILE PARALLEL RESTRICTED;

CREATE FUNCTION prism.table_storage(
    OUT source_oid bigint, OUT checkpointed_data_bytes bigint
) RETURNS SETOF record
AS 'MODULE_PATHNAME', 'prism_table_storage'
LANGUAGE C VOLATILE PARALLEL RESTRICTED;

CREATE VIEW prism.disk_usage AS SELECT * FROM prism.file_storage();

CREATE VIEW prism.table_disk_usage AS
SELECT m.source_oid AS source, s.checkpointed_data_bytes
FROM prism.mirrors AS m
LEFT JOIN prism.table_storage() AS s ON s.source_oid = m.source_oid::oid::bigint;

REVOKE ALL ON prism.disk_usage, prism.table_disk_usage FROM PUBLIC;
REVOKE ALL ON FUNCTION prism.file_storage(), prism.table_storage() FROM PUBLIC;
