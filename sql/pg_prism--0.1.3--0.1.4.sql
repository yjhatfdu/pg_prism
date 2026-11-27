\echo Use "ALTER EXTENSION pg_prism UPDATE TO '0.1.4'" to load this file. \quit

ALTER TABLE prism.mirrors ADD COLUMN schema_revision bigint NOT NULL DEFAULT 0,
                         ADD COLUMN last_schema_event text;

CREATE FUNCTION prism.capture_alter() RETURNS event_trigger
LANGUAGE plpgsql SECURITY DEFINER SET search_path = pg_catalog, pg_temp AS $$
BEGIN
    UPDATE prism.mirrors AS m
    SET schema_revision = m.schema_revision + 1, last_schema_event = TG_TAG
    WHERE m.source_oid::oid IN (
        SELECT d.objid FROM pg_catalog.pg_event_trigger_ddl_commands() AS d
        WHERE d.classid = 'pg_catalog.pg_class'::regclass AND NOT d.in_extension
    );
END;
$$;

CREATE FUNCTION prism.capture_drop() RETURNS event_trigger
LANGUAGE plpgsql SECURITY DEFINER SET search_path = pg_catalog, pg_temp AS $$
BEGIN
    IF pg_catalog.to_regclass('prism.mirrors') IS NULL THEN
        RETURN;
    END IF;
    UPDATE prism.mirrors AS m
    SET schema_revision = m.schema_revision + 1, last_schema_event = TG_TAG
    WHERE m.source_oid::oid IN (
        SELECT d.objid FROM pg_catalog.pg_event_trigger_dropped_objects() AS d
        WHERE d.classid = 'pg_catalog.pg_class'::regclass AND d.objsubid = 0
    );
END;
$$;

CREATE EVENT TRIGGER pg_prism_capture_alter ON ddl_command_end
WHEN TAG IN ('ALTER TABLE') EXECUTE FUNCTION prism.capture_alter();
CREATE EVENT TRIGGER pg_prism_capture_drop ON sql_drop EXECUTE FUNCTION prism.capture_drop();
REVOKE ALL ON FUNCTION prism.capture_alter(), prism.capture_drop() FROM PUBLIC;
