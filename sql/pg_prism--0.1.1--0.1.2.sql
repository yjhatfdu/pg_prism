\echo Use "ALTER EXTENSION pg_prism UPDATE TO '0.1.2'" to load this file. \quit

ALTER TABLE prism.mirrors DROP COLUMN singleton, ADD PRIMARY KEY (source_oid);

CREATE FUNCTION prism.table_status(
    source_oid oid, OUT source regclass, OUT state text, OUT applied_lsn pg_lsn, OUT worker_pid integer
) RETURNS record
AS 'MODULE_PATHNAME', 'prism_table_status'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE VIEW prism.status AS
SELECT s.* FROM prism.mirrors AS m CROSS JOIN LATERAL prism.table_status(m.source_oid) AS s
UNION ALL
SELECT * FROM prism.worker_status() WHERE NOT EXISTS (SELECT 1 FROM prism.mirrors);

CREATE FUNCTION prism.reader_sql(source regclass, aggregate boolean DEFAULT false) RETURNS text
AS 'MODULE_PATHNAME', 'prism_table_reader_sql'
LANGUAGE C STRICT VOLATILE PARALLEL UNSAFE;

CREATE FUNCTION prism.drop_mirror(source_oid oid) RETURNS void
LANGUAGE SQL STRICT VOLATILE PARALLEL UNSAFE
BEGIN ATOMIC
    DELETE FROM prism.mirrors AS m WHERE m.source_oid = $1;
END;

CREATE OR REPLACE FUNCTION prism.drop_mirror() RETURNS void
LANGUAGE plpgsql VOLATILE PARALLEL UNSAFE AS $$
BEGIN
    LOCK TABLE prism.mirrors IN SHARE ROW EXCLUSIVE MODE;
    IF (SELECT count(*) FROM prism.mirrors) > 1 THEN
        RAISE EXCEPTION 'specify the pg_prism mirror source OID';
    END IF;
    DELETE FROM prism.mirrors;
END;
$$;

REVOKE ALL ON FUNCTION prism.table_status(oid), prism.reader_sql(regclass, boolean),
    prism.drop_mirror(oid) FROM PUBLIC;
