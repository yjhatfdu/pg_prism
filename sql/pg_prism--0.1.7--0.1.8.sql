\echo Use "ALTER EXTENSION pg_prism UPDATE TO '0.1.8'" to load this file. \quit

CREATE FUNCTION prism.register_database() RETURNS void
AS 'MODULE_PATHNAME', 'prism_register_database'
LANGUAGE C VOLATILE PARALLEL UNSAFE;

CREATE FUNCTION prism.register_database_on_insert() RETURNS trigger
AS 'MODULE_PATHNAME', 'prism_register_database'
LANGUAGE C VOLATILE PARALLEL UNSAFE;

REVOKE ALL ON FUNCTION prism.register_database(), prism.register_database_on_insert() FROM PUBLIC;

CREATE TRIGGER prism_register_database
AFTER INSERT ON prism.mirrors
REFERENCING NEW TABLE AS inserted_mirrors
FOR EACH STATEMENT EXECUTE FUNCTION prism.register_database_on_insert();

ALTER TABLE prism.mirrors ENABLE ALWAYS TRIGGER prism_register_database;

SELECT prism.register_database() WHERE EXISTS (SELECT 1 FROM prism.mirrors);
