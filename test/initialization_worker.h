/* Included only in the experiment's temporary build of prism_worker.c. */
static bool
experiment_scanner(void)
{
    return strcmp(getenv("PRISM_INIT_MODE"), "heap") != 0;
}

static void
experiment_start(instr_time *started)
{
    elog(LOG, "PRISM_INIT_SNAPSHOT %X/%08X", LSN_FORMAT_ARGS(applied_lsn));
    DirectFunctionCall1(pg_advisory_xact_lock_int8, Int64GetDatum(19002001));
    INSTR_TIME_SET_CURRENT(*started);
    if (experiment_scanner())
    {
        char *dsn = quote_literal_cstr(getenv("PRISM_INIT_DSN"));
        char *sql = psprintf("ATTACH %s AS scan_source (TYPE postgres, READ_ONLY, "
                             "ISOLATION_LEVEL 'REPEATABLE READ')", dsn);

        run_duckdb("LOAD postgres; SET pg_use_binary_copy = true; SET pg_pages_per_task = 128");
        run_duckdb(sql);
    }
}

static void
experiment_import_snapshot(void)
{
    if (experiment_scanner() && strcmp(getenv("PRISM_INIT_MODE"), "unpaired") != 0)
    {
        char *snapshot = ExportSnapshot(GetActiveSnapshot());
        char *sql = psprintf("CALL postgres_execute('scan_source', "
                             "'SET TRANSACTION SNAPSHOT ''%s''', modifies_database=false)", snapshot);

        run_duckdb(sql);
    }
}

static void
experiment_copy(Relation relation, PrismSource *source)
{
    StringInfoData sql;
    duckdb_result result;

    initStringInfo(&sql);
    appendStringInfo(&sql, "INSERT INTO prism_mirror.r_%u SELECT * FROM scan_source.", source->oid);
    prism_quote_identifier(&sql, get_namespace_name(RelationGetNamespace(relation)));
    appendStringInfoChar(&sql, '.');
    prism_quote_identifier(&sql, RelationGetRelationName(relation));
    if (duckdb_query(mirror_writer, sql.data, &result) == DuckDBError)
    {
        char *error = pstrdup(duckdb_result_error(&result));

        duckdb_destroy_result(&result);
        elog(ERROR, "experimental postgres scan: %s", error);
    }
    source->snapshot_rows = duckdb_value_int64(&result, 0, 0);
    source->snapshot_complete = true;
    duckdb_destroy_result(&result);
}

static void
experiment_finish(instr_time started)
{
    instr_time ended;
    const char *snapshot_path = getenv("PRISM_INIT_CSV");

    if (experiment_scanner())
        run_duckdb("DETACH scan_source");
    INSTR_TIME_SET_CURRENT(ended);
    INSTR_TIME_SUBTRACT(ended, started);
    elog(LOG, "PRISM_INIT_END %.3f", INSTR_TIME_GET_MILLISEC(ended));

    /* Capture the committed base image before the first CDC apply. Untimed. */
    if (snapshot_path && source_count == 1)
    {
        char *path = quote_literal_cstr(snapshot_path);
        char *sql = psprintf("COPY (SELECT * FROM prism_mirror.r_%u ORDER BY id) TO %s (FORMAT CSV, HEADER false)",
                             sources[0].oid, path);

        run_duckdb(sql);
    }
}
