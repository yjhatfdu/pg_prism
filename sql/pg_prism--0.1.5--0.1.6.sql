\echo Use "ALTER EXTENSION pg_prism UPDATE TO '0.1.6'" to load this file. \quit

CREATE FUNCTION prism.wait_until_applied(target pg_lsn, timeout_ms integer DEFAULT 1000) RETURNS boolean
AS 'MODULE_PATHNAME', 'prism_wait_until_applied'
LANGUAGE C STRICT VOLATILE PARALLEL UNSAFE;

REVOKE ALL ON FUNCTION prism.wait_until_applied(pg_lsn, integer) FROM PUBLIC;
