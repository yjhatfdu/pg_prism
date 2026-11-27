\echo Use "ALTER EXTENSION pg_prism UPDATE TO '0.1.5'" to load this file. \quit

CREATE FUNCTION prism.resume_mirrors() RETURNS void
AS 'MODULE_PATHNAME', 'prism_request_resume'
LANGUAGE C VOLATILE PARALLEL UNSAFE;

CREATE FUNCTION prism.rebuild_mirror(source regclass) RETURNS void
AS 'MODULE_PATHNAME', 'prism_request_rebuild'
LANGUAGE C STRICT VOLATILE PARALLEL UNSAFE;

CREATE FUNCTION prism.node_progress(
    OUT state text, OUT reason text, OUT worker_pid integer, OUT node_role text,
    OUT slot_acquired boolean, OUT retained_wal_bytes bigint, OUT wal_limit_bytes bigint,
    OUT paused_wal_bytes bigint, OUT resume_pending boolean, OUT last_worker_error text
) RETURNS record
AS 'MODULE_PATHNAME', 'prism_node_progress'
LANGUAGE C VOLATILE PARALLEL RESTRICTED;

CREATE VIEW prism.node_status AS SELECT * FROM prism.node_progress();

CREATE FUNCTION prism.mirror_status(
    source_oid oid,
    OUT source regclass, OUT state text, OUT applied_lsn pg_lsn, OUT worker_pid integer,
    OUT snapshot_rows bigint, OUT snapshot_rows_estimate double precision,
    OUT snapshot_complete boolean, OUT sync_state text,
    OUT decoded_lsn pg_lsn, OUT source_wal_lsn pg_lsn, OUT lag_bytes bigint,
    OUT rebuild_generation bigint, OUT node_role text, OUT reason text, OUT rebuild_pending boolean
) RETURNS record
AS 'MODULE_PATHNAME', 'prism_mirror_progress'
LANGUAGE C VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE VIEW prism.status AS
SELECT s.* FROM prism.mirrors AS m CROSS JOIN LATERAL prism.mirror_status(m.source_oid::oid) AS s
UNION ALL
SELECT * FROM prism.mirror_status(NULL) WHERE NOT EXISTS (SELECT 1 FROM prism.mirrors);

REVOKE ALL ON prism.node_status FROM PUBLIC;
REVOKE ALL ON FUNCTION prism.resume_mirrors(), prism.rebuild_mirror(regclass),
    prism.node_progress(), prism.mirror_status(oid) FROM PUBLIC;

-- Preserve EXECUTE for roles that could already query prism.status.
DO $$
DECLARE
    access record;
BEGIN
    FOR access IN
        SELECT a.grantee, a.is_grantable
        FROM pg_catalog.pg_proc AS p CROSS JOIN LATERAL pg_catalog.aclexplode(p.proacl) AS a
        WHERE p.oid = 'prism.mirror_progress(oid)'::regprocedure
          AND a.privilege_type = 'EXECUTE' AND a.grantee <> p.proowner
    LOOP
        EXECUTE pg_catalog.format('GRANT EXECUTE ON FUNCTION prism.mirror_status(oid) TO %s%s',
            CASE WHEN access.grantee = 0 THEN 'PUBLIC'
                 ELSE pg_catalog.quote_ident(pg_catalog.pg_get_userbyid(access.grantee)) END,
            CASE WHEN access.is_grantable THEN ' WITH GRANT OPTION' ELSE '' END);
    END LOOP;
END;
$$;
