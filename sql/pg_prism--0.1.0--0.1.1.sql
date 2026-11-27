\echo Use "ALTER EXTENSION pg_prism UPDATE TO '0.1.1'" to load this file. \quit

CREATE FUNCTION prism.drop_mirror() RETURNS void
LANGUAGE SQL VOLATILE PARALLEL UNSAFE
BEGIN ATOMIC
    DELETE FROM prism.mirrors;
END;

REVOKE ALL ON FUNCTION prism.drop_mirror() FROM PUBLIC;
