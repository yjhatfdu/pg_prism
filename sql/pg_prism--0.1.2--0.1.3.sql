\echo Use "ALTER EXTENSION pg_prism UPDATE TO '0.1.3'" to load this file. \quit

ALTER TABLE prism.mirrors RENAME COLUMN source_oid TO legacy_source_oid;
ALTER TABLE prism.mirrors ADD COLUMN source_oid regclass;
UPDATE prism.mirrors SET source_oid = legacy_source_oid::regclass;
ALTER TABLE prism.mirrors ALTER COLUMN source_oid SET NOT NULL;

CREATE FUNCTION prism.mirror_progress(
    source_oid oid,
    OUT source regclass, OUT state text, OUT applied_lsn pg_lsn, OUT worker_pid integer,
    OUT snapshot_rows bigint, OUT snapshot_rows_estimate double precision,
    OUT snapshot_complete boolean, OUT sync_state text,
    OUT decoded_lsn pg_lsn, OUT source_wal_lsn pg_lsn, OUT lag_bytes bigint,
    OUT rebuild_generation bigint, OUT node_role text
) RETURNS record
AS 'MODULE_PATHNAME', 'prism_mirror_progress'
LANGUAGE C VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE VIEW prism.status AS
SELECT s.* FROM prism.mirrors AS m CROSS JOIN LATERAL prism.mirror_progress(m.source_oid::oid) AS s
UNION ALL
SELECT * FROM prism.mirror_progress(NULL) WHERE NOT EXISTS (SELECT 1 FROM prism.mirrors);

CREATE OR REPLACE FUNCTION prism.drop_mirror(source_oid oid) RETURNS void
LANGUAGE SQL STRICT VOLATILE PARALLEL UNSAFE
BEGIN ATOMIC
    DELETE FROM prism.mirrors AS m WHERE m.source_oid::oid = $1;
END;

ALTER TABLE prism.mirrors DROP COLUMN legacy_source_oid, ADD PRIMARY KEY (source_oid);

-- regclass is dumped as the relation name and resolves to the restored OID.
-- Registrations whose source was dropped on the origin have no portable name.
SELECT pg_catalog.pg_extension_config_dump(
    'prism.mirrors',
    'WHERE EXISTS (SELECT 1 FROM pg_catalog.pg_class c WHERE c.oid = source_oid::oid)'
);

CREATE TABLE prism.rebuild_control (
    singleton boolean PRIMARY KEY DEFAULT true CHECK (singleton),
    generation bigint NOT NULL
);
INSERT INTO prism.rebuild_control (generation) VALUES (0);

CREATE FUNCTION prism.rebuild_mirrors() RETURNS bigint
LANGUAGE SQL VOLATILE PARALLEL UNSAFE
BEGIN ATOMIC
    UPDATE prism.rebuild_control SET generation = generation + 1 RETURNING generation;
END;

REVOKE ALL ON TABLE prism.rebuild_control FROM PUBLIC;
REVOKE ALL ON FUNCTION prism.mirror_progress(oid), prism.rebuild_mirrors() FROM PUBLIC;
