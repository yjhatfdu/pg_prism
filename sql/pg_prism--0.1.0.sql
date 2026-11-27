\echo Use "CREATE EXTENSION pg_prism" to load this file. \quit

CREATE TABLE prism.mirrors (
    singleton boolean PRIMARY KEY DEFAULT true CHECK (singleton),
    source_oid oid NOT NULL
);

CREATE FUNCTION prism.create_mirror(source regclass) RETURNS regclass
AS 'MODULE_PATHNAME', 'prism_create_mirror'
LANGUAGE C STRICT VOLATILE PARALLEL UNSAFE;

CREATE FUNCTION prism.worker_status(
    OUT source regclass, OUT state text, OUT applied_lsn pg_lsn, OUT worker_pid integer
) RETURNS record
AS 'MODULE_PATHNAME', 'prism_worker_status'
LANGUAGE C VOLATILE PARALLEL RESTRICTED;

CREATE VIEW prism.status AS SELECT * FROM prism.worker_status();

CREATE FUNCTION prism.reader_sql(aggregate boolean DEFAULT false) RETURNS text
AS 'MODULE_PATHNAME', 'prism_reader_sql'
LANGUAGE C STRICT VOLATILE PARALLEL UNSAFE;

REVOKE ALL ON SCHEMA prism FROM PUBLIC;
REVOKE ALL ON TABLE prism.mirrors, prism.status FROM PUBLIC;
REVOKE ALL ON FUNCTION prism.create_mirror(regclass), prism.worker_status(),
    prism.reader_sql(boolean) FROM PUBLIC;
