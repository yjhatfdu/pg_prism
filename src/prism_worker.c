#include "postgres.h"

#ifdef USE_ICU
#include <unicode/ucasemap.h>
#include <unicode/uloc.h>
#endif

#include <sys/stat.h>

#include "access/sysattr.h"
#include "access/table.h"
#include "access/tableam.h"
#include "access/xact.h"
#include "access/xlog.h"
#include "access/xlogreader.h"
#include "access/xlogrecovery.h"
#include "access/xlogutils.h"
#include "catalog/namespace.h"
#include "catalog/pg_extension_d.h"
#include "catalog/pg_type_d.h"
#include "commands/extension.h"
#include "common/hashfn.h"
#include "common/int.h"
#include "executor/spi.h"
#include "lib/stringinfo.h"
#include "miscadmin.h"
#include "nodes/bitmapset.h"
#include "portability/instr_time.h"
#include "postmaster/bgworker.h"
#include "postmaster/interrupt.h"
#include "replication/decode.h"
#include "replication/logical.h"
#if PG_VERSION_NUM >= 190000
#include "replication/logicalctl.h"
#endif
#include "replication/output_plugin.h"
#include "replication/slot.h"
#include "replication/snapbuild.h"
#include "storage/fd.h"
#include "storage/ipc.h"
#include "storage/latch.h"
#include "storage/lmgr.h"
#include "storage/proc.h"
#include "storage/waiteventset.h"
#include "tcop/tcopprot.h"
#include "utils/builtins.h"
#include "utils/hsearch.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"
#include "utils/timestamp.h"
#include "utils/uuid.h"
#include "utils/wait_classes.h"
#include "varatt.h"

#include "duckdb.h"
#include "pg_prism.h"
#include "prism_numeric.h"
#include "prism_percentile.h"

#define PRISM_BATCH_RECORDS 4096
#define PRISM_MAX_PENDING_ROWS 1000000
#define PRISM_ACTIVE_POLL_MS 5
#define PRISM_PROGRESS_ROWS 1024
/* Older images can contain stale keys or misinterpreted BC timestamps. */
#define PRISM_MIRROR_STATE_VERSION 3
#define PRISM_BATCH_APPEND 1
#define PRISM_BATCH_REMOVE 2

typedef struct PrismKey
{
    Oid source;
    int length;
    char *data;
} PrismKey;

typedef struct PrismRow
{
    PrismKey key;
    struct PrismCell *cells;
    struct PrismRow *next;
    bool deleted;
} PrismRow;

typedef struct PrismCell
{
    Datum value;
    bool is_null;
} PrismCell;

typedef struct PrismVisibility
{
    TransactionId xmin;
    TransactionId xmax;
    int count;
    TransactionId running[FLEXIBLE_ARRAY_MEMBER];
} PrismVisibility;

typedef struct PrismTable
{
    PrismSchema *schema;
    PrismVisibility *copy_snapshot;
    TupleDesc added_columns;
    AttrNumber old_last_attnum;
    XLogRecPtr copy_fence;
    PrismRow *rows;
    uint8 batch_actions;
    bool local_rebuild;
    bool recopy;
    bool truncate;
} PrismTable;

typedef enum PrismWalAction
{
    WAL_CONTINUE,
    WAL_CAUGHT_UP,
    WAL_NO_SOURCES,
    WAL_PAUSE,
    WAL_REBUILD
} PrismWalAction;

static XLogReaderRoutine prism_wal_reader = {
    .page_read = read_local_xlog_page,
    .segment_open = wal_segment_open,
    .segment_close = wal_segment_close,
};

static duckdb_database mirror_db;
static duckdb_connection mirror_writer;
static int applied_duckdb_threads;
static duckdb_appender active_appender;
static char *quack_stop_sql;
static PrismReadCredentials mirror_credentials;
static bool quack_started;
static PrismSource *sources;
static PrismTable *tables;
static int source_count;
static Size source_capacity;
static HTAB *pending_rows;
static MemoryContext pending_context;
static instr_time batch_started;
static XLogRecPtr applied_lsn;
static XLogRecPtr decoded_lsn;
static XLogRecPtr target_lsn;
static XLogRecPtr incomplete_wal_boundary;
static TimeLineID source_timeline;
static bool source_in_recovery;
static int64 rebuild_generation;
static uint64 paused_wal_bytes;
static bool rebuild_requested;
static bool worker_ready;
static bool durable_manifest;
static char slot_name[NAMEDATALEN];

PGDLLEXPORT void _PG_output_plugin_init(OutputPluginCallbacks *callbacks);

static XLogRecPtr
wal_boundary(TimeLineID *timeline, bool *in_recovery)
{
    *in_recovery = RecoveryInProgress();
    return *in_recovery ? GetXLogReplayRecPtr(timeline) : GetFlushRecPtr(timeline);
}

static int
read_streaming_wal_page(XLogReaderState *reader, XLogRecPtr page, int length,
                        XLogRecPtr record, char *buffer)
{
    int available;

    /*
     * The flush position can fall inside a record. Leave it for the next
     * pass so complete transactions already decoded can be applied now.
     */
    if (page + length > target_lsn)
    {
        incomplete_wal_boundary = target_lsn;
        return -1;
    }
    available = read_local_xlog_page(reader, page, length, record, buffer);
    return available < 0 ? available : (int) Min((XLogRecPtr) available, target_lsn - page);
}

static XLogReaderRoutine prism_streaming_wal_reader = {
    .page_read = read_streaming_wal_page,
    .segment_open = wal_segment_open,
    .segment_close = wal_segment_close,
};

static uint64
retained_wal_bytes(void)
{
    XLogRecPtr restart;
    XLogRecPtr saved;

    SpinLockAcquire(&MyReplicationSlot->mutex);
    restart = MyReplicationSlot->data.restart_lsn;
    saved = MyReplicationSlot->last_saved_restart_lsn;
    SpinLockRelease(&MyReplicationSlot->mutex);

    if (!XLogRecPtrIsInvalid(saved) && !XLogRecPtrIsInvalid(restart))
        restart = Min(restart, saved);
    return !XLogRecPtrIsInvalid(restart) && target_lsn > restart ? target_lsn - restart : 0;
}

static bool
retention_exceeded(void)
{
    return prism_max_slot_wal_keep_size_mb >= 0 &&
        retained_wal_bytes() > (uint64) prism_max_slot_wal_keep_size_mb * 1024 * 1024;
}

static void
publish_worker(PrismPhase phase)
{
    bool slot_acquired = MyReplicationSlot != NULL &&
        phase != PRISM_PAUSED && phase != PRISM_STOPPED && phase != PRISM_INVALID;
    PrismProgress progress = {
        .applied_lsn = phase == PRISM_BUILDING ? InvalidXLogRecPtr : applied_lsn,
        .decoded_lsn = phase == PRISM_BUILDING ? InvalidXLogRecPtr : decoded_lsn,
        .target_lsn = target_lsn,
        .rebuild_generation = rebuild_generation,
        .retained_wal_bytes = slot_acquired ? retained_wal_bytes() : 0,
        .paused_wal_bytes = paused_wal_bytes,
        .slot_acquired = slot_acquired,
        .in_recovery = source_in_recovery,
    };

    prism_publish(phase, sources, source_count, &progress,
                  phase == PRISM_READY ? &mirror_credentials : NULL);
}

static void
query_duckdb(const char *sql, duckdb_result *result)
{
    if (duckdb_query(mirror_writer, sql, result) == DuckDBError)
    {
        char *message = pstrdup(duckdb_result_error(result));

        duckdb_destroy_result(result);
        ereport(ERROR, (errmsg("pg_prism DuckDB statement failed"), errdetail_internal("%s", message)));
    }
}

static void
run_duckdb(const char *sql)
{
    duckdb_result result;

    query_duckdb(sql, &result);
    duckdb_destroy_result(&result);
}

static void
report_duckdb_threads(void)
{
    duckdb_result result;
    int64 threads;

    query_duckdb("SELECT current_setting('threads')", &result);
    threads = duckdb_value_int64(&result, 0, 0);
    duckdb_destroy_result(&result);
    applied_duckdb_threads = prism_duckdb_threads;
    elog(LOG, "pg_prism DuckDB threads for database %u: " INT64_FORMAT, MyDatabaseId, threads);
}

static void
reload_worker_config(void)
{
    duckdb_result result;
    duckdb_state state;
    char sql[64];

    if (!ConfigReloadPending)
        return;
    ConfigReloadPending = false;
    ProcessConfigFile(PGC_SIGHUP);
    prism_set_percentile_budget(prism_percentile_memory_mb);
    if (prism_duckdb_threads == applied_duckdb_threads)
        return;

    if (prism_duckdb_threads == 0)
        strlcpy(sql, "RESET GLOBAL threads", sizeof(sql));
    else
        snprintf(sql, sizeof(sql), "SET GLOBAL threads = %d", prism_duckdb_threads);
    /* New DuckDB threads must inherit the same signal mask as at startup. */
    BackgroundWorkerBlockSignals();
    state = duckdb_query(mirror_writer, sql, &result);
    BackgroundWorkerUnblockSignals();
    if (state == DuckDBError)
    {
        char *message = pstrdup(duckdb_result_error(&result));

        duckdb_destroy_result(&result);
        ereport(WARNING, (errmsg("could not reload pg_prism DuckDB thread count"),
                          errdetail_internal("%s", message)));
        pfree(message);
        return;
    }
    duckdb_destroy_result(&result);
    report_duckdb_threads();
}

static void
open_appender(const char *schema, const char *table)
{
    if (duckdb_appender_create(mirror_writer, schema, table, &active_appender) == DuckDBError)
        ereport(ERROR, (errmsg("could not open pg_prism Appender for %s", table)));
}

static bool
by_value_column(Oid type)
{
    return type == INT2OID || type == INT4OID || type == INT8OID ||
        type == BOOLOID || type == FLOAT4OID || type == FLOAT8OID ||
        type == TIMESTAMPOID || type == TIMESTAMPTZOID;
}

/* Both timestamp types store microseconds. pg_duckdb's result conversion
 * accepts finite Unix times strictly before 294247-01-01. */
static bool
timestamp_representable(Timestamp value)
{
    return TIMESTAMP_NOT_FINITE(value) ||
        value < INT64CONST(9223371244800000000) - USECS_PER_DAY * (POSTGRES_EPOCH_JDATE - UNIX_EPOCH_JDATE);
}

static int64
timestamp_micros(Timestamp value)
{
    Assert(timestamp_representable(value));
    if (TIMESTAMP_IS_NOBEGIN(value))
        return -PG_INT64_MAX;
    if (TIMESTAMP_IS_NOEND(value))
        return PG_INT64_MAX;
    return value + USECS_PER_DAY * (POSTGRES_EPOCH_JDATE - UNIX_EPOCH_JDATE);
}

static duckdb_state
append_cell(const PrismColumn *column, const PrismCell *cell)
{
    if (!cell || cell->is_null)
        return duckdb_append_null(active_appender);
    switch (column->type)
    {
        case BOOLOID:
            return duckdb_append_bool(active_appender, DatumGetBool(cell->value));
        case INT2OID:
            return duckdb_append_int16(active_appender, DatumGetInt16(cell->value));
        case INT4OID:
            return duckdb_append_int32(active_appender, DatumGetInt32(cell->value));
        case INT8OID:
            return duckdb_append_int64(active_appender, DatumGetInt64(cell->value));
        case FLOAT4OID:
            return duckdb_append_float(active_appender, DatumGetFloat4(cell->value));
        case FLOAT8OID:
            return duckdb_append_double(active_appender, DatumGetFloat8(cell->value));
        case TIMESTAMPOID:
        case TIMESTAMPTZOID:
            return duckdb_append_timestamp(active_appender,
                (duckdb_timestamp) {.micros = timestamp_micros(DatumGetTimestamp(cell->value))});
        default:
            return duckdb_append_varchar(active_appender, DatumGetCString(cell->value));
    }
}

static void
append_row(const PrismSchema *schema, const PrismRow *row, bool staging)
{
    if (staging && duckdb_append_bool(active_appender, row->deleted) == DuckDBError)
        ereport(ERROR, (errmsg("could not append pg_prism change type")));
    for (int i = 0; i < schema->count; i++)
        if (append_cell(&schema->columns[i], &row->cells[i]) == DuckDBError)
            ereport(ERROR, (errmsg("could not append pg_prism column \"%s\"", schema->columns[i].name)));
    if (duckdb_appender_end_row(active_appender) == DuckDBError)
        ereport(ERROR, (errmsg("could not append pg_prism mirror row")));
}

static void
finish_appender(void)
{
    if (duckdb_appender_destroy(&active_appender) == DuckDBError)
        ereport(ERROR, (errmsg("could not flush pg_prism Appender")));
}

static void
close_worker(int code, Datum arg)
{
    source_count = 0;
    publish_worker(code == 0 ? PRISM_STOPPED : PRISM_INVALID);
    if (active_appender)
    {
        /* A failed batch must roll back with its writer connection. */
        duckdb_appender_clear(active_appender);
        duckdb_appender_destroy(&active_appender);
    }
    if (mirror_writer)
        duckdb_query(mirror_writer, "ROLLBACK", NULL);
    if (quack_started)
        duckdb_query(mirror_writer, quack_stop_sql, NULL);
    if (mirror_writer)
        duckdb_disconnect(&mirror_writer);
    if (mirror_db)
        duckdb_close(&mirror_db);
}

/* DuckDB executes this function on its own threads. Keep the calculation
 * independent of PostgreSQL memory contexts and error reporting. */
static void
mirror_date_bin(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector output)
{
    duckdb_vector source = duckdb_data_chunk_get_vector(input, 0);
    duckdb_vector stride = duckdb_data_chunk_get_vector(input, 1);
    duckdb_vector origin = duckdb_data_chunk_get_vector(input, 2);
    const duckdb_timestamp *timestamps = duckdb_vector_get_data(source);
    const int64 *strides = duckdb_vector_get_data(stride);
    const duckdb_timestamp *origins = duckdb_vector_get_data(origin);
    uint64 *source_valid = duckdb_vector_get_validity(source);
    uint64 *stride_valid = duckdb_vector_get_validity(stride);
    uint64 *origin_valid = duckdb_vector_get_validity(origin);
    duckdb_timestamp *results = duckdb_vector_get_data(output);
    idx_t rows = duckdb_data_chunk_get_size(input);
    uint64 *result_valid;

    duckdb_vector_ensure_validity_writable(output);
    result_valid = duckdb_vector_get_validity(output);
    for (idx_t i = 0; i < rows; i++)
    {
        int64 difference;
        int64 remainder;

        if ((source_valid && !duckdb_validity_row_is_valid(source_valid, i)) ||
            (stride_valid && !duckdb_validity_row_is_valid(stride_valid, i)) ||
            (origin_valid && !duckdb_validity_row_is_valid(origin_valid, i)))
        {
            duckdb_validity_set_row_invalid(result_valid, i);
            continue;
        }
        duckdb_validity_set_row_valid(result_valid, i);
        results[i] = timestamps[i];
        if (!duckdb_is_finite_timestamp(timestamps[i]))
            continue;
        if (strides[i] <= 0 || !duckdb_is_finite_timestamp(origins[i]) ||
            pg_sub_s64_overflow(timestamps[i].micros, origins[i].micros, &difference))
        {
            duckdb_scalar_function_set_error(info, "PostgreSQL date_bin interval out of range");
            return;
        }
        remainder = difference % strides[i];
        results[i].micros -= remainder;
        if (remainder < 0 &&
            (pg_sub_s64_overflow(results[i].micros, strides[i], &results[i].micros) ||
             results[i].micros < MIN_TIMESTAMP + USECS_PER_DAY * (POSTGRES_EPOCH_JDATE - UNIX_EPOCH_JDATE)))
        {
            duckdb_scalar_function_set_error(info, "PostgreSQL date_bin timestamp out of range");
            return;
        }
    }
}

static void
register_date_bin(duckdb_type type)
{
    duckdb_scalar_function function = duckdb_create_scalar_function();
    duckdb_logical_type timestamp = duckdb_create_logical_type(type);
    duckdb_logical_type bigint = duckdb_create_logical_type(DUCKDB_TYPE_BIGINT);
    duckdb_state state;

    duckdb_scalar_function_set_name(function, type == DUCKDB_TYPE_TIMESTAMP ?
                                    "prism_pg_date_bin" : "prism_pg_date_bin_tz");
    duckdb_scalar_function_add_parameter(function, timestamp);
    duckdb_scalar_function_add_parameter(function, bigint);
    duckdb_scalar_function_add_parameter(function, timestamp);
    duckdb_scalar_function_set_return_type(function, timestamp);
    duckdb_scalar_function_set_function(function, mirror_date_bin);
    state = duckdb_register_scalar_function(mirror_writer, function);
    duckdb_destroy_logical_type(&timestamp);
    duckdb_destroy_logical_type(&bigint);
    duckdb_destroy_scalar_function(&function);
    if (state == DuckDBError)
        elog(ERROR, "could not register the pg_prism date bin function");
}

#ifdef USE_ICU
/* PostgreSQL and the worker use the same ICU library. Keep a separate case
 * map and buffer per callback, with no PostgreSQL allocation on Duck threads. */
static void
mirror_icu_lower(duckdb_function_info info, duckdb_data_chunk input, duckdb_vector output)
{
    duckdb_vector strings = duckdb_data_chunk_get_vector(input, 0);
    duckdb_vector locales = duckdb_data_chunk_get_vector(input, 1);
    duckdb_string_t *values = duckdb_vector_get_data(strings);
    duckdb_string_t *names = duckdb_vector_get_data(locales);
    uint64 *string_valid = duckdb_vector_get_validity(strings);
    uint64 *locale_valid = duckdb_vector_get_validity(locales);
    uint64 *output_valid;
    idx_t rows = duckdb_data_chunk_get_size(input);
    UCaseMap *mapping = NULL;
    char name[ULOC_FULLNAME_CAPACITY];
    char local[256];
    char *buffer = local;
    int32 size = sizeof(local);
    const char *error = NULL;

    duckdb_vector_ensure_validity_writable(output);
    output_valid = duckdb_vector_get_validity(output);
    for (idx_t i = 0; i < rows; ++i)
    {
        UErrorCode status = U_ZERO_ERROR;
        uint32 length;
        int32 written;
        const char *value;

        if ((string_valid && !duckdb_validity_row_is_valid(string_valid, i)) ||
            (locale_valid && !duckdb_validity_row_is_valid(locale_valid, i)))
        {
            duckdb_validity_set_row_invalid(output_valid, i);
            continue;
        }
        if (!mapping)
        {
            /* The deparser supplies one constant locale per expression. */
            length = duckdb_string_t_length(names[i]);
            if (length >= sizeof(name))
            {
                error = "pg_prism ICU locale is too long";
                break;
            }
            memcpy(name, duckdb_string_t_data(&names[i]), length);
            name[length] = '\0';
            mapping = ucasemap_open(name, 0, &status);
            if (U_FAILURE(status))
            {
                error = "could not initialize pg_prism ICU case mapping";
                break;
            }
        }
        length = duckdb_string_t_length(values[i]);
        if (length > PG_INT32_MAX)
        {
            error = "pg_prism ICU input is too long";
            break;
        }
        value = duckdb_string_t_data(&values[i]);
        written = ucasemap_utf8ToLower(mapping, buffer, size, value, length, &status);
        if (status == U_BUFFER_OVERFLOW_ERROR)
        {
            char *larger = malloc(written);

            if (!larger)
            {
                error = "could not allocate pg_prism ICU case mapping buffer";
                break;
            }
            if (buffer != local)
                free(buffer);
            buffer = larger;
            size = written;
            status = U_ZERO_ERROR;
            written = ucasemap_utf8ToLower(mapping, buffer, size, value, length, &status);
        }
        if (U_FAILURE(status))
        {
            error = "pg_prism ICU case mapping failed";
            break;
        }
        duckdb_validity_set_row_valid(output_valid, i);
        duckdb_vector_assign_string_element_len(output, i, buffer, written);
    }
    if (mapping)
        ucasemap_close(mapping);
    if (buffer != local)
        free(buffer);
    if (error)
        duckdb_scalar_function_set_error(info, error);
}

static void
register_icu_lower(void)
{
    duckdb_scalar_function function = duckdb_create_scalar_function();
    duckdb_logical_type text = duckdb_create_logical_type(DUCKDB_TYPE_VARCHAR);
    duckdb_state state;

    duckdb_scalar_function_set_name(function, "prism_pg_icu_lower");
    duckdb_scalar_function_add_parameter(function, text);
    duckdb_scalar_function_add_parameter(function, text);
    duckdb_scalar_function_set_return_type(function, text);
    duckdb_scalar_function_set_function(function, mirror_icu_lower);
    state = duckdb_register_scalar_function(mirror_writer, function);
    duckdb_destroy_logical_type(&text);
    duckdb_destroy_scalar_function(&function);
    if (state == DuckDBError)
        elog(ERROR, "could not register pg_prism ICU case mapping");
}
#endif

static void
open_mirror(void)
{
    unsigned char random[32];
    char *path;
    char *error = NULL;
    duckdb_config config = NULL;
    duckdb_state state;
    struct stat info;

    if (prism_directory_is_default && MakePGDirectory(prism_directory) != 0 && errno != EEXIST)
        ereport(ERROR, (errcode_for_file_access(),
                        errmsg("could not create pg_prism mirror directory \"%s\": %m", prism_directory)));
    if (!is_absolute_path(prism_directory) || stat(prism_directory, &info) != 0 || !S_ISDIR(info.st_mode))
        ereport(ERROR, (errmsg("prism.directory must name an existing absolute directory")));
    if (!is_absolute_path(prism_extension_directory))
        ereport(ERROR, (errmsg("prism.extension_directory must name the DuckDB extension directory")));
    if (!pg_strong_random(random, sizeof(random)) ||
        !pg_strong_random(mirror_credentials.signing_key, sizeof(mirror_credentials.signing_key)))
        ereport(ERROR, (errmsg("could not generate pg_prism Quack credentials")));
    prism_hex_encode(mirror_credentials.token, random, sizeof(random));

    path = prism_local_mirror_path();
    if (duckdb_create_config(&config) == DuckDBError)
        ereport(ERROR, (errmsg("could not allocate pg_prism DuckDB configuration")));

    state = duckdb_set_config(config, "default_null_order", "postgres");
    if (state == DuckDBSuccess && prism_duckdb_threads > 0)
    {
        char threads[16];

        snprintf(threads, sizeof(threads), "%d", prism_duckdb_threads);
        state = duckdb_set_config(config, "threads", threads);
    }
    if (state == DuckDBSuccess)
        state = duckdb_set_config(config, "extension_directory", prism_extension_directory);
    if (state == DuckDBSuccess)
        state = duckdb_set_config(config, "autoinstall_known_extensions", "false");
    if (state == DuckDBSuccess)
        state = duckdb_open_ext(path, &mirror_db, config, &error);
    duckdb_destroy_config(&config);

    if (state == DuckDBError)
    {
        char *message = error ? pstrdup(error) : NULL;

        if (error)
            duckdb_free(error);
        ereport(ERROR, (errmsg("could not open pg_prism DuckDB file"),
                        message ? errdetail_internal("%s", message) : 0));
    }
    if (duckdb_connect(mirror_db, &mirror_writer) == DuckDBError)
        ereport(ERROR, (errmsg("could not connect pg_prism writer")));
    prism_register_numeric_average(mirror_writer);
    prism_set_percentile_budget(prism_percentile_memory_mb);
    if (!prism_register_percentiles(mirror_writer))
        elog(ERROR, "could not register pg_prism percentile aggregates");
    register_date_bin(DUCKDB_TYPE_TIMESTAMP);
    register_date_bin(DUCKDB_TYPE_TIMESTAMP_TZ);
#ifdef USE_ICU
    register_icu_lower();
#endif
    report_duckdb_threads();
}

static void
load_duckdb_extension(const char *name)
{
    struct stat info;
    char *path = psprintf("%s/%s.duckdb_extension", prism_extension_directory, name);
    char *quoted = NULL;
    char *sql;

    if (stat(path, &info) == 0 && S_ISREG(info.st_mode))
        quoted = quote_literal_cstr(path);
    sql = psprintf("LOAD %s", quoted ? quoted : name);
    run_duckdb(sql);
    pfree(sql);
    if (quoted)
        pfree(quoted);
    pfree(path);
}

static void
start_quack(void)
{
    uint8 inner[64];
    uint8 outer[64];
    char inner_hex[2 * sizeof(inner) + 1];
    char outer_hex[2 * sizeof(outer) + 1];
    char *authorize_sql;
    char *serve_sql;
    duckdb_result result;
    int port;

    /* The signed SQL starts with a comment containing a 64-digit HMAC-SHA256. */
    memset(inner, 0x36, sizeof(inner));
    memset(outer, 0x5c, sizeof(outer));
    for (int i = 0; i < sizeof(mirror_credentials.signing_key); i++)
    {
        inner[i] ^= mirror_credentials.signing_key[i];
        outer[i] ^= mirror_credentials.signing_key[i];
    }
    prism_hex_encode(inner_hex, inner, sizeof(inner));
    prism_hex_encode(outer_hex, outer, sizeof(outer));
    authorize_sql = psprintf(
        "CREATE OR REPLACE MACRO prism_authorize(session_id, statement) AS "
        "regexp_full_match(statement, "
        "'(SELECT [*] FROM prism_mirror[.]r_[0-9]{1,10} ORDER BY [0-9]{1,2}(, [0-9]{1,2}){0,63}|"
        "SELECT count[(][*][)] AS row_count FROM prism_mirror[.]r_[0-9]{1,10}|"
        "SELECT count[(][*][)] AS row_count, sum[(]amount[)]::VARCHAR AS total_amount "
        "FROM prism_mirror[.]r_[0-9]{1,10})') OR "
        "(regexp_full_match(statement, '(?s)[/][*]prism:[0-9a-f]{64}[*][/] "
        "(EXPLAIN [(](ANALYZE, )?FORMAT JSON[)] )?(SELECT|WITH) .*') "
        "AND substring(statement, 9, 64) = sha256(from_hex('%s') || "
        "from_hex(sha256(from_hex('%s') || encode(substring(statement, 76))))))", outer_hex, inner_hex);
    load_duckdb_extension("httpfs");
    load_duckdb_extension("quack");
    run_duckdb(authorize_sql);
    pfree(authorize_sql);
    run_duckdb("SET GLOBAL quack_authorization_function = 'prism_authorize'");
    serve_sql = psprintf("SELECT regexp_extract(listen_uri, '[0-9]+$')::INTEGER "
                        "FROM quack_serve('quack:127.0.0.1:%d', token='%s')",
                        mirror_credentials.port, mirror_credentials.token);
    query_duckdb(serve_sql, &result);
    port = duckdb_row_count(&result) == 1 ? duckdb_value_int32(&result, 0, 0) : 0;
    duckdb_destroy_result(&result);
    pfree(serve_sql);
    if (port < 1 || port > 65535)
        elog(ERROR, "Quack did not report a valid pg_prism TCP port");
    mirror_credentials.port = port;
    quack_stop_sql = psprintf("CALL quack_stop('quack:127.0.0.1:%d')", mirror_credentials.port);
    quack_started = true;
    elog(LOG, "pg_prism Quack listening on 127.0.0.1:%d", port);
}

static bool
automatic_database_uninstalled(void)
{
    for (;;)
    {
        Oid extension = get_extension_oid("pg_prism", true);

        if (!OidIsValid(extension))
            return prism_automatic_databases();

        /* Keep DROP EXTENSION from removing the registry during this transaction. */
        LockDatabaseObject(ExtensionRelationId, extension, 0, AccessShareLock);
        if (get_extension_oid("pg_prism", true) == extension)
            return false;
        UnlockDatabaseObject(ExtensionRelationId, extension, 0, AccessShareLock);
    }
}

static PrismSource *
find_source(PrismSource *set, int count, Oid oid)
{
    int index = prism_source_position(set, count, oid);

    return index < count && set[index].oid == oid ? &set[index] : NULL;
}

static PrismSource *
load_sources(int *count, bool *has_registrations)
{
    Oid schema = get_namespace_oid("prism", true);
    Oid registry;
    const char *query;
    PrismSource *set;

    *count = 0;
    *has_registrations = false;
    registry = OidIsValid(schema) ? get_relname_relid("mirrors", schema) : InvalidOid;
    if (!OidIsValid(registry))
        return NULL;

    query = get_attnum(registry, "schema_revision") != InvalidAttrNumber ?
        "SELECT source_oid, schema_revision FROM prism.mirrors ORDER BY source_oid" :
        "SELECT source_oid, 0::bigint FROM prism.mirrors ORDER BY source_oid";
    if (SPI_connect() != SPI_OK_CONNECT ||
        SPI_execute(query, true, 0) != SPI_OK_SELECT)
        elog(ERROR, "could not read pg_prism mirror configuration");
    *has_registrations = SPI_processed != 0;
    set = SPI_processed ? SPI_palloc(mul_size(SPI_processed, sizeof(*set))) : NULL;
    for (uint64 i = 0; i < SPI_processed; i++)
    {
        bool is_null;
        Oid oid = DatumGetObjectId(SPI_getbinval(SPI_tuptable->vals[i], SPI_tuptable->tupdesc, 1, &is_null));
        int64 revision = DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[i], SPI_tuptable->tupdesc, 2, &is_null));
        Relation relation = try_table_open(oid, AccessShareLock);
        PrismSchema *definition;

        if (!relation)
            continue;
        if (prism_describe_source(relation, &definition) == NULL)
        {
            set[(*count)++] = (PrismSource) {
                .oid = oid,
                .locator = relation->rd_locator,
                .schema_hash = prism_schema_hash(definition),
                .schema_revision = revision,
                .sum_amount = definition->sum_amount,
                .snapshot_rows_estimate = relation->rd_rel->reltuples,
            };
            pfree(definition);
        }
        table_close(relation, NoLock);
    }
    SPI_finish();
    return set;
}

static void
ensure_source_capacity(int count)
{
    Size capacity;

    if ((Size) count <= source_capacity)
        return;

    capacity = Max((Size) count, Max(16, source_capacity * 2));
    sources = sources ? repalloc_array(sources, PrismSource, capacity) :
        MemoryContextAlloc(TopMemoryContext, mul_size(capacity, sizeof(*sources)));
    tables = tables ? repalloc0_array(tables, PrismTable, source_capacity, capacity) :
        MemoryContextAllocZero(TopMemoryContext, mul_size(capacity, sizeof(*tables)));
    source_capacity = capacity;
}

static int64
read_rebuild_generation(void)
{
    Oid schema = get_namespace_oid("prism", true);
    int64 generation;
    bool is_null;

    if (!OidIsValid(schema) || !OidIsValid(get_relname_relid("rebuild_control", schema)))
        return 0;
    if (SPI_connect() != SPI_OK_CONNECT ||
        SPI_execute("SELECT generation FROM prism.rebuild_control", true, 1) != SPI_OK_SELECT ||
        SPI_processed != 1)
        elog(ERROR, "could not read pg_prism rebuild generation");
    generation = DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[0], SPI_tuptable->tupdesc, 1, &is_null));
    SPI_finish();
    return generation;
}

static void
wait_for_work(long timeout_ms)
{
    WaitLatch(MyLatch, WL_LATCH_SET | WL_TIMEOUT | WL_EXIT_ON_PM_DEATH,
              timeout_ms, PG_WAIT_EXTENSION);
    ResetLatch(MyLatch);
    CHECK_FOR_INTERRUPTS();
}

static void
write_watermark(XLogRecPtr lsn)
{
    char *sql = psprintf("UPDATE mirror_state SET applied_lsn = " UINT64_FORMAT, lsn);

    run_duckdb(sql);
    pfree(sql);
}

static void
invalidate_manifest(void)
{
    if (durable_manifest)
    {
        run_duckdb("UPDATE mirror_state SET resumable = false");
        durable_manifest = false;
    }
}

/* The caller holds a DuckDB transaction. Store the definitions at the same
 * durable watermark as the data to which they refer. */
static void
write_manifest(void)
{
    run_duckdb("DELETE FROM mirror_sources");
    for (int i = 0; i < source_count; i++)
    {
        const PrismSource *source = &sources[i];
        char *sql = psprintf("INSERT INTO mirror_sources VALUES (%u, " UINT64_FORMAT ", " INT64_FORMAT
                             ", %u, %u, %u, " INT64_FORMAT ")", source->oid, source->schema_hash,
                             source->schema_revision, source->locator.spcOid, source->locator.dbOid,
                             source->locator.relNumber, source->snapshot_rows);

        run_duckdb(sql);
        pfree(sql);
    }
    run_duckdb("UPDATE mirror_state SET resumable = true");
    durable_manifest = true;
}

static bool
manifest_ready(void)
{
    for (int i = 0; i < source_count; i++)
        if (!sources[i].snapshot_complete || sources[i].rebuilding || sources[i].invalid || tables[i].recopy)
            return false;
    return source_count != 0;
}

static bool
acquire_prism_slot(void)
{
    ReplicationSlot *slot;

    if (!SearchNamedReplicationSlot(slot_name, true))
        return false;
    ReplicationSlotAcquire(slot_name, true, false);
    slot = MyReplicationSlot;
    if (slot->data.database != MyDatabaseId || strcmp(NameStr(slot->data.plugin), "pg_prism") != 0 ||
        slot->data.synced || slot->data.failover || slot->data.two_phase)
        ereport(ERROR, (errmsg("replication slot \"%s\" is not a local pg_prism slot", slot_name)));
    return true;
}

static XLogRecPtr
read_manifest(void)
{
    ReplicationSlotPersistentData *slot = &MyReplicationSlot->data;
    duckdb_result result;
    XLogRecPtr watermark = InvalidXLogRecPtr;
    bool matches;

    if (slot->invalidated != RS_INVAL_NONE || slot->persistency != RS_PERSISTENT ||
        XLogRecPtrIsInvalid(slot->confirmed_flush) || XLogRecPtrIsInvalid(slot->restart_lsn))
        return InvalidXLogRecPtr;

    matches = duckdb_query(mirror_writer, "SELECT version, system_id, timeline, standby, generation, "
                          "applied_lsn FROM mirror_state WHERE resumable", &result) == DuckDBSuccess &&
        duckdb_row_count(&result) == 1 &&
        duckdb_value_uint32(&result, 0, 0) == PRISM_MIRROR_STATE_VERSION &&
        duckdb_value_uint64(&result, 1, 0) == GetSystemIdentifier() &&
        duckdb_value_uint32(&result, 2, 0) == source_timeline &&
        duckdb_value_boolean(&result, 3, 0) == source_in_recovery &&
        duckdb_value_int64(&result, 4, 0) == rebuild_generation;
    if (matches)
        watermark = duckdb_value_uint64(&result, 5, 0);
    duckdb_destroy_result(&result);

    if (XLogRecPtrIsInvalid(watermark) || watermark > target_lsn ||
        watermark < slot->confirmed_flush || watermark < slot->restart_lsn)
        return InvalidXLogRecPtr;

    matches = duckdb_query(mirror_writer, "SELECT oid, schema_hash, revision, spc, db, filenumber, "
                          "snapshot_rows FROM mirror_sources ORDER BY oid", &result) == DuckDBSuccess &&
        duckdb_row_count(&result) == source_count;
    for (int i = 0; matches && i < source_count; i++)
    {
        PrismSource *source = &sources[i];

        matches = duckdb_value_uint32(&result, 0, i) == source->oid &&
            duckdb_value_uint64(&result, 1, i) == source->schema_hash &&
            duckdb_value_int64(&result, 2, i) == source->schema_revision &&
            duckdb_value_uint32(&result, 3, i) == source->locator.spcOid &&
            duckdb_value_uint32(&result, 4, i) == source->locator.dbOid &&
            duckdb_value_uint32(&result, 5, i) == source->locator.relNumber;
        if (matches)
            source->snapshot_rows = duckdb_value_int64(&result, 6, i);
    }
    duckdb_destroy_result(&result);
    return matches ? watermark : InvalidXLogRecPtr;
}

void
prism_quote_identifier(StringInfo sql, const char *ident)
{
    appendStringInfoChar(sql, '"');
    for (const char *p = ident; *p; p++)
    {
        if (*p == '"')
            appendStringInfoChar(sql, '"');
        appendStringInfoChar(sql, *p);
    }
    appendStringInfoChar(sql, '"');
}

static void
append_duck_type(StringInfo sql, const PrismColumn *column)
{
    const char *type;

    switch (column->type)
    {
        case BOOLOID: type = "BOOLEAN"; break;
        case INT2OID: type = "SMALLINT"; break;
        case INT4OID: type = "INTEGER"; break;
        case INT8OID: type = "BIGINT"; break;
        case FLOAT4OID: type = "REAL"; break;
        case FLOAT8OID: type = "DOUBLE"; break;
        case DATEOID: type = "DATE"; break;
        case TIMESTAMPOID: type = "TIMESTAMP"; break;
        case TIMESTAMPTZOID: type = "TIMESTAMPTZ"; break;
        case UUIDOID: type = "UUID"; break;
        case TEXTOID:
        case VARCHAROID: type = "VARCHAR"; break;
        case NUMERICOID:
        {
            int typmod = column->typmod - VARHDRSZ;

            appendStringInfo(sql, "DECIMAL(%d,%d)", (typmod >> 16) & 0xffff, typmod & 0x7ff);
            return;
        }
        default:
            elog(ERROR, "missing pg_prism type mapping for %u", column->type);
            return;
    }
    appendStringInfoString(sql, type);
}

static void
create_duck_table(Oid oid, const PrismSchema *schema, bool staging)
{
    StringInfoData sql;

    initStringInfo(&sql);
    if (staging)
        appendStringInfo(&sql, "CREATE OR REPLACE TEMP TABLE d_%u(deleted BOOLEAN, ", oid);
    else
        appendStringInfo(&sql, "CREATE TABLE prism_mirror.r_%u(", oid);
    for (int i = 0; i < schema->count; i++)
    {
        const PrismColumn *column = &schema->columns[i];

        if (i)
            appendStringInfoString(&sql, ", ");
        if (staging)
            appendStringInfo(&sql, "v%d ", i);
        else
        {
            prism_quote_identifier(&sql, column->name);
            appendStringInfoChar(&sql, ' ');
        }
        append_duck_type(&sql, column);
        if (!staging && column->not_null)
            appendStringInfoString(&sql, " NOT NULL");
    }
    if (!staging)
    {
        appendStringInfoString(&sql, ", PRIMARY KEY (");
        for (int i = 0; i < schema->key_count; i++)
        {
            if (i)
                appendStringInfoString(&sql, ", ");
            prism_quote_identifier(&sql, schema->columns[schema->key_indexes[i]].name);
        }
        appendStringInfoChar(&sql, ')');
    }
    appendStringInfoChar(&sql, ')');
    run_duckdb(sql.data);
    pfree(sql.data);
}

static char *
duckdb_column_value(const PrismColumn *column, Datum value)
{
    char *literal = OidOutputFunctionCall(column->output, value);

    if (column->type == DATEOID)
    {
        size_t length = strlen(literal);

        if (length > 3 && strcmp(literal + length - 3, " BC") == 0)
        {
            char *date = psprintf("%.*s (BC)", (int) length - 3, literal);

            pfree(literal);
            return date;
        }
    }
    return literal;
}

static Datum
cell_value(const PrismColumn *column, Datum value, bool is_null)
{
    return (!is_null && !by_value_column(column->type)) ?
        CStringGetDatum(duckdb_column_value(column, value)) : value;
}

static bool
valid_mirror_cell(const PrismColumn *column, const PrismCell *cell)
{
    if (cell->is_null)
        return true;
    if (column->type == TIMESTAMPOID || column->type == TIMESTAMPTZOID)
        return timestamp_representable(DatumGetTimestamp(cell->value));
    /* A PG numeric with a typmod can still hold NaN. DuckDB DECIMAL cannot. */
    return column->type != NUMERICOID || strcmp(DatumGetCString(cell->value), "NaN") != 0;
}

static void
copy_heap(Relation relation, const PrismSchema *schema, PrismSource *source)
{
#if PG_VERSION_NUM >= 190000
    TableScanDesc scan = table_beginscan(relation, GetActiveSnapshot(), 0, NULL, 0);
#else
    TableScanDesc scan = table_beginscan(relation, GetActiveSnapshot(), 0, NULL);
#endif
    TupleTableSlot *slot = table_slot_create(relation, NULL);
    MemoryContext row_context = AllocSetContextCreate(CurrentMemoryContext, "pg_prism snapshot row", ALLOCSET_DEFAULT_SIZES);
    char *table = psprintf("r_%u", source->oid);
    PrismCell *cells = palloc_array(PrismCell, schema->count);
    PrismRow row = {.cells = cells};

    open_appender("prism_mirror", table);
    while (table_scan_getnextslot(scan, ForwardScanDirection, slot))
    {
        MemoryContext old_context = MemoryContextSwitchTo(row_context);

        for (int i = 0; i < schema->count; i++)
        {
            const PrismColumn *column = &schema->columns[i];
            Datum datum = slot_getattr(slot, column->attnum, &cells[i].is_null);

            cells[i].value = cell_value(column, datum, cells[i].is_null);
            if (!valid_mirror_cell(column, &cells[i]))
            {
                source->invalid = true;
                break;
            }
        }
        if (!source->invalid)
            append_row(schema, &row, false);
        MemoryContextSwitchTo(old_context);
        MemoryContextReset(row_context);
        if (source->invalid)
            break;
        source->snapshot_rows++;
        if (source->snapshot_rows % PRISM_PROGRESS_ROWS == 0)
            publish_worker(worker_ready ? PRISM_READY : PRISM_BUILDING);
        CHECK_FOR_INTERRUPTS();
    }
    finish_appender();
    pfree(cells);
    pfree(table);
    MemoryContextDelete(row_context);
    ExecDropSingleTupleTableSlot(slot);
    table_endscan(scan);
    source->snapshot_complete = !source->invalid;
}

static void
free_table(PrismTable *table)
{
    if (table->schema)
        pfree(table->schema);
    if (table->copy_snapshot)
        pfree(table->copy_snapshot);
    if (table->added_columns)
        FreeTupleDesc(table->added_columns);
    memset(table, 0, sizeof(*table));
}

static void
load_initial_sources(bool *has_registrations)
{
    int count;
    PrismSource *live = load_sources(&count, has_registrations);

    for (int i = 0; i < source_count; i++)
        free_table(&tables[i]);
    ensure_source_capacity(count);
    if (count)
        memcpy(sources, live, count * sizeof(*sources));
    source_count = count;
}

static void
drop_mirror_table(Oid oid)
{
    char *sql = psprintf("DROP TABLE IF EXISTS prism_mirror.r_%u; "
                         "DROP TABLE IF EXISTS temp.main.d_%u", oid, oid);

    run_duckdb(sql);
    pfree(sql);
}

static PrismSchema *
describe_locked_source(Relation relation)
{
    MemoryContext previous = MemoryContextSwitchTo(TopMemoryContext);
    PrismSchema *schema;
    const char *error = prism_describe_source(relation, &schema);

    MemoryContextSwitchTo(previous);
    if (error)
        elog(ERROR, "pg_prism source changed while its table was locked");
    return schema;
}

static void
create_and_copy(PrismSource *source, PrismTable *table, Relation relation)
{
    table->schema = describe_locked_source(relation);
    create_duck_table(source->oid, table->schema, false);
    create_duck_table(source->oid, table->schema, true);
    copy_heap(relation, table->schema, source);
    if (source->invalid)
        drop_mirror_table(source->oid);
}

static void
drop_mirror_objects(void)
{
    /* The unqualified tables are from the single-table prototype. */
    run_duckdb("DROP SCHEMA IF EXISTS prism_mirror CASCADE");
    run_duckdb("DROP TABLE IF EXISTS mirror");
    run_duckdb("DROP TABLE IF EXISTS mirror_state");
    run_duckdb("DROP TABLE IF EXISTS mirror_sources");
}

static void
create_mirror_state(void)
{
    char *sql = psprintf("CREATE TABLE mirror_state(version UINTEGER, system_id UBIGINT, timeline UINTEGER, "
                         "standby BOOLEAN, generation BIGINT, applied_lsn UBIGINT, resumable BOOLEAN); "
                         "INSERT INTO mirror_state VALUES (%u, " UINT64_FORMAT ", %u, %s, " INT64_FORMAT
                         ", " UINT64_FORMAT ", false)", PRISM_MIRROR_STATE_VERSION, GetSystemIdentifier(),
                         source_timeline, source_in_recovery ? "true" : "false", rebuild_generation, applied_lsn);

    run_duckdb(sql);
    pfree(sql);
    run_duckdb("CREATE TABLE mirror_sources(oid UINTEGER PRIMARY KEY, schema_hash UBIGINT, revision BIGINT, "
               "spc UINTEGER, db UINTEGER, filenumber UINTEGER, snapshot_rows BIGINT)");
}

static void
build_snapshot(void)
{
    LogicalDecodingContext *init;
    bool has_registrations;

    StartTransactionCommand();
    if (automatic_database_uninstalled())
    {
        CommitTransactionCommand();
        proc_exit(0);
    }
    XactIsoLevel = XACT_REPEATABLE_READ;
    XactReadOnly = true;
#if PG_VERSION_NUM >= 190000
    CheckLogicalDecodingRequirements(false);
    ReplicationSlotCreate(slot_name, true, RS_EPHEMERAL, false, false, false, false);
    EnsureLogicalDecodingEnabled();
    init = CreateInitDecodingContext("pg_prism", NIL, true, false, InvalidXLogRecPtr,
                                     &prism_wal_reader, NULL, NULL, NULL);
#else
    CheckLogicalDecodingRequirements();
    ReplicationSlotCreate(slot_name, true, RS_EPHEMERAL, false, false, false);
    init = CreateInitDecodingContext("pg_prism", NIL, true, InvalidXLogRecPtr,
                                     &prism_wal_reader, NULL, NULL, NULL);
#endif
    DecodingContextFindStartpoint(init);
    RestoreTransactionSnapshot(SnapBuildInitialSnapshot(init->snapshot_builder), MyProc);
    applied_lsn = init->reader->EndRecPtr;
    FreeDecodingContext(init);

    PushActiveSnapshot(GetTransactionSnapshot());
    load_initial_sources(&has_registrations);
    rebuild_generation = read_rebuild_generation();
    publish_worker(PRISM_BUILDING);

    run_duckdb("BEGIN");
    drop_mirror_objects();
    run_duckdb("CREATE SCHEMA prism_mirror");
    create_mirror_state();
    for (int i = 0; i < source_count; i++)
    {
        Relation relation = table_open(sources[i].oid, NoLock);
        create_and_copy(&sources[i], &tables[i], relation);
        table_close(relation, NoLock);
    }
    if (manifest_ready())
        write_manifest();
    run_duckdb("COMMIT");

    /* Only persist a slot after there is a committed base image. */
    ReplicationSlotPersist();

    PopActiveSnapshot();
    CommitTransactionCommand();
    ReplicationSlotRelease();
    ReplicationSlotAcquire(slot_name, true, true);
}

static void
clear_pending_rows(void)
{
    if (pending_context)
    {
        MemoryContextDelete(pending_context);
        pending_context = NULL;
        pending_rows = NULL;
    }
    for (int i = 0; i < source_count; i++)
    {
        tables[i].rows = NULL;
        tables[i].batch_actions = 0;
        tables[i].truncate = false;
        sources[i].changed = false;
    }
}

static void
append_batch_key_match(StringInfo sql, const PrismSchema *schema)
{
    for (int i = 0; i < schema->key_count; i++)
    {
        int index = schema->key_indexes[i];

        appendStringInfoString(sql, i ? " AND mirror." : "mirror.");
        prism_quote_identifier(sql, schema->columns[index].name);
        appendStringInfo(sql, " = changes.v%d", index);
    }
}

static void
append_batch_values(StringInfo sql, const PrismSchema *schema)
{
    for (int i = 0; i < schema->count; i++)
        appendStringInfo(sql, "%schanges.v%d", i ? ", " : "", i);
}

static void
append_batch_merge(StringInfo sql, Oid oid, const char *stage, const PrismSchema *schema)
{
    Bitmapset *keys = NULL;
    bool first = true;

    appendStringInfo(sql, "MERGE INTO prism_mirror.r_%u AS mirror USING temp.main.%s AS changes ON ",
                     oid, stage);
    append_batch_key_match(sql, schema);
    appendStringInfoString(sql, " WHEN MATCHED AND changes.deleted THEN DELETE");
    for (int i = 0; i < schema->key_count; i++)
        keys = bms_add_member(keys, schema->key_indexes[i]);
    for (int i = 0; i < schema->count; i++)
    {
        if (bms_is_member(i, keys))
            continue;
        appendStringInfoString(sql, first ? " WHEN MATCHED AND NOT changes.deleted THEN UPDATE SET " : ", ");
        first = false;
        prism_quote_identifier(sql, schema->columns[i].name);
        appendStringInfo(sql, " = changes.v%d", i);
    }
    bms_free(keys);
    appendStringInfoString(sql, " WHEN NOT MATCHED AND NOT changes.deleted THEN INSERT VALUES (");
    append_batch_values(sql, schema);
    appendStringInfoChar(sql, ')');
}

static void
apply_table_changes(const PrismSource *source, const PrismTable *table)
{
    const PrismSchema *schema = table->schema;
    StringInfoData sql;
    char *stage = psprintf("d_%u", source->oid);

    initStringInfo(&sql);
    if (table->truncate)
    {
        appendStringInfo(&sql, "DELETE FROM prism_mirror.r_%u", source->oid);
        run_duckdb(sql.data);
        resetStringInfo(&sql);
    }
    if (table->rows)
    {
        bool append = (table->batch_actions & PRISM_BATCH_APPEND) != 0;
        bool remove = (table->batch_actions & PRISM_BATCH_REMOVE) != 0;
        const char *method;

        Assert(table->batch_actions != 0);
        appendStringInfo(&sql, "DELETE FROM temp.main.%s", stage);
        run_duckdb(sql.data);
        open_appender(NULL, stage);
        for (PrismRow *row = table->rows; row; row = row->next)
            append_row(schema, row, true);
        finish_appender();

        resetStringInfo(&sql);
        if (append && remove)
        {
            append_batch_merge(&sql, source->oid, stage, schema);
            run_duckdb(sql.data);
            method = "MERGE";
        }
        else if (remove)
        {
            appendStringInfo(&sql, "DELETE FROM prism_mirror.r_%u AS mirror USING temp.main.%s AS changes WHERE ",
                             source->oid, stage);
            append_batch_key_match(&sql, schema);
            run_duckdb(sql.data);
            method = "DELETE";
        }
        else
        {
            appendStringInfo(&sql, "INSERT INTO prism_mirror.r_%u SELECT ", source->oid);
            append_batch_values(&sql, schema);
            appendStringInfo(&sql, " FROM temp.main.%s AS changes WHERE NOT changes.deleted", stage);
            run_duckdb(sql.data);
            method = "INSERT";
        }
        elog(DEBUG1, "pg_prism CDC batch for mirror %u: %s", source->oid, method);
    }
    pfree(stage);
    pfree(sql.data);
}

static void
apply_batch(XLogRecPtr end_lsn)
{
    run_duckdb("BEGIN");
    if (!manifest_ready())
        invalidate_manifest();
    if (pending_rows)
        for (int i = 0; i < source_count; i++)
            if (sources[i].changed && !tables[i].recopy)
                apply_table_changes(&sources[i], &tables[i]);
    write_watermark(end_lsn);
    run_duckdb("COMMIT");

    LogicalConfirmReceivedLocation(end_lsn);
    ReplicationSlotMarkDirty();
    applied_lsn = end_lsn;
    clear_pending_rows();
}

static void
finish_ready_tables(void)
{
    for (int i = 0; i < source_count; i++)
    {
        PrismTable *table = &tables[i];

        if (!XLogRecPtrIsInvalid(table->copy_fence) && table->copy_fence <= applied_lsn)
        {
            if (table->copy_snapshot)
            {
                pfree(table->copy_snapshot);
                table->copy_snapshot = NULL;
            }
            if (table->added_columns)
            {
                FreeTupleDesc(table->added_columns);
                table->added_columns = NULL;
            }
            table->copy_fence = InvalidXLogRecPtr;
            sources[i].rebuilding = table->recopy;
            if (table->local_rebuild && !table->recopy)
            {
                prism_finish_local_rebuild(sources[i].oid);
                table->local_rebuild = false;
            }
        }
    }
}

static double
batch_time_remaining(void)
{
    instr_time elapsed;

    INSTR_TIME_SET_CURRENT(elapsed);
    INSTR_TIME_SUBTRACT(elapsed, batch_started);
    return prism_flush_ms - INSTR_TIME_GET_MILLISEC(elapsed);
}

static bool
batch_needs_flush(void)
{
    return pending_rows != NULL &&
           (hash_get_num_entries(pending_rows) >= prism_batch_rows || batch_time_remaining() <= 0);
}

static void
free_row_cells(const PrismSchema *schema, PrismRow *row)
{
    if (!row->cells)
        return;
    for (int i = 0; i < schema->count; i++)
        if (!row->cells[i].is_null && !by_value_column(schema->columns[i].type))
            pfree(DatumGetPointer(row->cells[i].value));
    pfree(row->cells);
    row->cells = NULL;
}

static uint32
hash_change_key(const void *value, Size keysize)
{
    const PrismKey *key = value;

    return hash_combine(key->source, hash_bytes((const unsigned char *) key->data, key->length));
}

static int
compare_change_keys(const void *left, const void *right, Size keysize)
{
    const PrismKey *a = left;
    const PrismKey *b = right;

    if (a->source != b->source || a->length != b->length)
        return 1;
    return memcmp(a->data, b->data, a->length);
}

static void
start_pending_rows(void)
{
    HASHCTL ctl = {
        .keysize = sizeof(PrismKey),
        .entrysize = sizeof(PrismRow),
        .hash = hash_change_key,
        .match = compare_change_keys,
    };

    pending_context = AllocSetContextCreate(TopMemoryContext, "pg_prism change batch", ALLOCSET_DEFAULT_SIZES);
    ctl.hcxt = pending_context;
    pending_rows = hash_create("pg_prism pending rows", 256, &ctl,
                               HASH_ELEM | HASH_FUNCTION | HASH_COMPARE | HASH_CONTEXT);
    INSTR_TIME_SET_CURRENT(batch_started);
}

static PrismVisibility *
copy_snapshot_boundary(Snapshot snapshot)
{
    /* Keep the visibility fence across CDC transactions, without retaining xmin. */
    int count = snapshot->takenDuringRecovery ? snapshot->subxcnt : snapshot->xcnt;
    const TransactionId *running = snapshot->takenDuringRecovery ? snapshot->subxip : snapshot->xip;
    PrismVisibility *copied = MemoryContextAlloc(TopMemoryContext,
        offsetof(PrismVisibility, running) + count * sizeof(*running));

    copied->xmin = snapshot->xmin;
    copied->xmax = snapshot->xmax;
    copied->count = count;
    if (count)
        memcpy(copied->running, running, count * sizeof(*running));
    return copied;
}

static XLogRecPtr
schema_fence(void)
{
    return source_in_recovery ? GetCurrentReplayRecPtr(NULL) : GetXLogInsertRecPtr();
}

static const PrismColumn *
find_column(const PrismSchema *schema, AttrNumber attnum)
{
    for (int i = 0; i < schema->count; i++)
        if (schema->columns[i].attnum == attnum)
            return &schema->columns[i];
    return NULL;
}

static bool
same_duck_column(const PrismColumn *column, Oid type, int32 typmod)
{
    bool text = column->type == TEXTOID || column->type == VARCHAROID;

    return (column->type == type && column->typmod == typmod) ||
        (text && (type == TEXTOID || type == VARCHAROID));
}

static void
alter_column(StringInfo sql, Oid oid, const char *action, const char *name)
{
    appendStringInfo(sql, "ALTER TABLE prism_mirror.r_%u %s ", oid, action);
    prism_quote_identifier(sql, name);
}

static bool
append_default(StringInfo sql, const PrismColumn *column, Datum datum)
{
    char *value;

    if (column->type == TIMESTAMPOID || column->type == TIMESTAMPTZOID)
    {
        Timestamp timestamp = DatumGetTimestamp(datum);

        if (!timestamp_representable(timestamp))
            return false;
        if (!TIMESTAMP_NOT_FINITE(timestamp))
        {
            appendStringInfo(sql, " DEFAULT %s(" INT64_FORMAT "::BIGINT)",
                             column->type == TIMESTAMPOID ? "make_timestamp" : "make_timestamptz",
                             timestamp_micros(timestamp));
            return true;
        }
    }
    value = duckdb_column_value(column, datum);
    if (column->type == NUMERICOID && strcmp(value, "NaN") == 0)
    {
        pfree(value);
        return false;
    }
    appendStringInfoString(sql, " DEFAULT CAST('");
    for (const char *p = value; *p; p++)
    {
        if (*p == '\'')
            appendStringInfoChar(sql, '\'');
        appendStringInfoChar(sql, *p);
    }
    appendStringInfoString(sql, "' AS ");
    append_duck_type(sql, column);
    appendStringInfoChar(sql, ')');
    pfree(value);
    return true;
}

static bool
apply_schema_alter(Oid oid, const PrismSchema *old, const PrismSchema *new, TupleDesc desc,
                   bool *added)
{
    StringInfoData sql;
    duckdb_result result;
    bool ok;

    if (old->key_count != new->key_count)
        return false;
    for (int i = 0; i < old->key_count; i++)
        if (old->columns[old->key_indexes[i]].attnum != new->columns[new->key_indexes[i]].attnum)
            return false;

    initStringInfo(&sql);
    for (int i = 0; i < old->count; i++)
    {
        const PrismColumn *before = &old->columns[i];

        if (!find_column(new, before->attnum))
        {
            alter_column(&sql, oid, "DROP COLUMN", before->name);
            appendStringInfoString(&sql, "; ");
        }
    }
    for (int i = 0; i < new->count; i++)
    {
        const PrismColumn *after = &new->columns[i];
        const PrismColumn *before = find_column(old, after->attnum);

        if (before)
        {
            /* New NOT NULL checks may depend on DML not yet replayed. */
            if (!same_duck_column(before, after->type, after->typmod) ||
                (!before->not_null && after->not_null))
                return false;
            if (strcmp(before->name, after->name) != 0)
            {
                alter_column(&sql, oid, "RENAME COLUMN", before->name);
                appendStringInfoString(&sql, " TO ");
                prism_quote_identifier(&sql, after->name);
                appendStringInfoString(&sql, "; ");
            }
            if (before->not_null && !after->not_null)
            {
                alter_column(&sql, oid, "ALTER COLUMN", after->name);
                appendStringInfoString(&sql, " DROP NOT NULL; ");
            }
        }
        else
        {
            bool is_null;
            Datum value = getmissingattr(desc, after->attnum, &is_null);

            if (after->attnum <= old->columns[old->count - 1].attnum ||
                (is_null && after->not_null))
                return false;
            *added = true;
            alter_column(&sql, oid, "ADD COLUMN", after->name);
            appendStringInfoChar(&sql, ' ');
            append_duck_type(&sql, after);
            if (!is_null && !append_default(&sql, after, value))
                return false;
            appendStringInfoString(&sql, "; ");
            if (after->not_null)
            {
                alter_column(&sql, oid, "ALTER COLUMN", after->name);
                appendStringInfoString(&sql, " SET NOT NULL; ");
            }
        }
    }
    if (!sql.len)
    {
        pfree(sql.data);
        return true;
    }

    run_duckdb("BEGIN");
    ok = duckdb_query(mirror_writer, sql.data, &result) == DuckDBSuccess;
    if (!ok)
        elog(DEBUG1, "pg_prism could not alter mirror %u in place: %s", oid, duckdb_result_error(&result));
    duckdb_destroy_result(&result);
    run_duckdb(ok ? "COMMIT" : "ROLLBACK");
    pfree(sql.data);
    return ok;
}

static bool
alter_one(PrismSource *source, PrismTable *table, const PrismSource *live)
{
    Relation relation;
    PrismSchema *definition;
    bool added = false;
    bool ok;

    if (table->recopy || source->invalid || !source->snapshot_complete ||
        !RelFileLocatorEquals(source->locator, live->locator))
        return false;
    if (source->schema_hash == live->schema_hash)
    {
        /* The registry snapshot can lag the definition seen after taking the
         * table lock. Accept its revision without replacing the WAL fence. */
        source->schema_revision = live->schema_revision;
        return true;
    }
    if (source->rebuilding)
        return false;

    relation = table_open(live->oid, NoLock);
    ok = prism_describe_source(relation, &definition) == NULL &&
        apply_schema_alter(live->oid, table->schema, definition, RelationGetDescr(relation), &added);
    if (ok)
    {
        Size size = PrismSchemaSize(definition->count);

        if (added)
        {
            MemoryContext previous = MemoryContextSwitchTo(TopMemoryContext);

            table->added_columns = CreateTupleDescCopyConstr(RelationGetDescr(relation));
            MemoryContextSwitchTo(previous);
            table->old_last_attnum = table->schema->columns[table->schema->count - 1].attnum;
        }
        table->schema = repalloc(table->schema, size);
        memcpy(table->schema, definition, size);
        create_duck_table(live->oid, table->schema, true);
        source->schema_hash = live->schema_hash;
        source->schema_revision = live->schema_revision;
        source->sum_amount = live->sum_amount;
        source->rebuilding = true;
        table->copy_fence = schema_fence();
        elog(DEBUG1, "pg_prism altered mirror %u in place", live->oid);
    }
    if (definition)
        pfree(definition);
    table_close(relation, NoLock);
    return ok;
}

static void
rebuild_one(PrismSource *source, PrismTable *table, const PrismSource *live)
{
    Relation relation = table_open(live->oid, NoLock);

    free_table(table);
    *source = *live;
    source->rebuilding = true;
    publish_worker(worker_ready ? PRISM_READY : PRISM_BUILDING);
    /* The registry snapshot may predate a rewrite we waited on for its lock. */
    PushActiveSnapshot(GetLatestSnapshot());
    table->copy_snapshot = copy_snapshot_boundary(GetActiveSnapshot());
    /*
     * A commit visible to this snapshot has already inserted its WAL or
     * entered replay. On a standby the current replay record may already
     * have changed visibility before the completed replay pointer moves.
     */
    table->copy_fence = schema_fence();

    run_duckdb("BEGIN");
    drop_mirror_table(live->oid);
    create_and_copy(source, table, relation);
    run_duckdb("COMMIT");
    PopActiveSnapshot();
    table_close(relation, NoLock);
    publish_worker(worker_ready ? PRISM_READY : PRISM_CATCHING_UP);
}

static bool
needs_new_table(const PrismSource *current, const PrismSource *live, const PrismTable *table)
{
    return table->recopy || current->schema_hash != live->schema_hash ||
        current->schema_revision != live->schema_revision;
}

static bool
refresh_sources(void)
{
    bool has_registrations;
    bool removed = false;
    bool changed = false;
    int live_count;
    int request_count;
    PrismSource *live = load_sources(&live_count, &has_registrations);
    Oid *requests = prism_local_rebuilds(&request_count);
    bool *rebuild = palloc0_array(bool, live_count);
    bool *requested = palloc0_array(bool, live_count);
    int index = 0;

    for (int i = 0; i < request_count; i++)
    {
        PrismSource *match = find_source(live, live_count, requests[i]);
        PrismSource *current = find_source(sources, source_count, requests[i]);

        if (!match)
        {
            prism_finish_local_rebuild(requests[i]);
            continue;
        }
        requested[match - live] = true;
        rebuild[match - live] = !current || !tables[current - sources].local_rebuild;
        changed |= rebuild[match - live];
    }
    for (int i = 0; i < source_count && !changed; i++)
    {
        PrismSource *match = find_source(live, live_count, sources[i].oid);

        changed = !match || needs_new_table(&sources[i], match, &tables[i]) ||
            !RelFileLocatorEquals(sources[i].locator, match->locator);
    }
    if (!changed && live_count == source_count)
        return has_registrations;

    if (decoded_lsn > applied_lsn && pending_rows)
        apply_batch(decoded_lsn);

    invalidate_manifest();

    for (int i = 0; i < source_count; i++)
    {
        PrismSource *current = &sources[i];
        PrismSource *match = find_source(live, live_count, current->oid);

        if (match)
        {
            if (index != i)
            {
                sources[index] = sources[i];
                tables[index] = tables[i];
            }
            index++;
        }
        else
        {
            if (!removed)
                run_duckdb("BEGIN");
            drop_mirror_table(current->oid);
            removed = true;
            free_table(&tables[i]);
        }
    }
    if (removed)
    {
        run_duckdb("COMMIT");
        memset(&tables[index], 0, (source_count - index) * sizeof(*tables));
        source_count = index;
    }

    ensure_source_capacity(live_count);
    for (int i = 0; i < live_count; i++)
    {
        PrismSource *current = find_source(sources, source_count, live[i].oid);

        if (!current)
        {
            int new_index = prism_source_position(sources, source_count, live[i].oid);
            int tail = source_count - new_index;

            memmove(&sources[new_index + 1], &sources[new_index], tail * sizeof(*sources));
            memmove(&tables[new_index + 1], &tables[new_index], tail * sizeof(*tables));
            memset(&tables[new_index], 0, sizeof(*tables));
            source_count++;
            rebuild_one(&sources[new_index], &tables[new_index], &live[i]);
            tables[new_index].local_rebuild = requested[i];
        }
        else if (rebuild[i] || needs_new_table(current, &live[i], &tables[current - sources]))
        {
            PrismTable *table = &tables[current - sources];

            if (rebuild[i] || !alter_one(current, table, &live[i]))
            {
                rebuild_one(current, table, &live[i]);
                table->local_rebuild = requested[i];
            }
        }
        else if (!RelFileLocatorEquals(current->locator, live[i].locator))
        {
            PrismTable *table = &tables[current - sources];
            XLogRecPtr fence = schema_fence();

            /*
             * TRUNCATE can replace the file without changing the schema.
             * Gate access until the WAL covering the new file is applied.
             */
            current->locator = live[i].locator;
            current->rebuilding = true;
            table->copy_fence = Max(table->copy_fence, fence);
        }
    }
    return has_registrations;
}

static PrismWalAction
read_wal(LogicalDecodingContext *decode)
{
    TimeLineID timeline;
    int records = 0;
    bool at_wal_end;
    bool in_recovery;

    target_lsn = wal_boundary(&timeline, &in_recovery);
    if (timeline != source_timeline || in_recovery != source_in_recovery)
        return WAL_REBUILD;
    if (retention_exceeded())
        return WAL_PAUSE;
    StartTransactionCommand();
    PushActiveSnapshot(GetTransactionSnapshot());
    if (automatic_database_uninstalled())
    {
        PopActiveSnapshot();
        CommitTransactionCommand();
        return WAL_NO_SOURCES;
    }
    if (read_rebuild_generation() != rebuild_generation)
    {
        PopActiveSnapshot();
        CommitTransactionCommand();
        return WAL_REBUILD;
    }
    if (!refresh_sources())
    {
        PopActiveSnapshot();
        CommitTransactionCommand();
        return WAL_NO_SOURCES;
    }
    PopActiveSnapshot();

    /*
     * A commit record can decode a whole transaction. Test the row and
     * time limits between records so a source transaction is never split.
     */
    while (decode->reader->EndRecPtr < target_lsn && incomplete_wal_boundary != target_lsn &&
           records < PRISM_BATCH_RECORDS && !batch_needs_flush())
    {
        char *error = NULL;
        MemoryContext previous;
        XLogRecord *record;

        /* XLogReadRecord lazily allocates buffers used by later batches. */
        previous = MemoryContextSwitchTo(decode->context);
        record = XLogReadRecord(decode->reader, &error);
        MemoryContextSwitchTo(previous);

        if (error)
        {
            prism_report_worker_error(error);
            elog(LOG, "pg_prism is rebuilding after a WAL read error: %s", error);
            CommitTransactionCommand();
            return WAL_REBUILD;
        }
        if (!record)
            break;

        LogicalDecodingProcessRecord(decode, decode->reader);
        if (rebuild_requested)
        {
            CommitTransactionCommand();
            return WAL_REBUILD;
        }
        decoded_lsn = Max(decoded_lsn, decode->reader->EndRecPtr);
        records++;
        CHECK_FOR_INTERRUPTS();
    }

    at_wal_end = decoded_lsn >= target_lsn || incomplete_wal_boundary == target_lsn;
    if (decoded_lsn > applied_lsn &&
        (!pending_rows || batch_needs_flush() || (at_wal_end && prism_flush_at_wal_end)))
        apply_batch(decoded_lsn);
    finish_ready_tables();
    if (!durable_manifest && manifest_ready())
    {
        run_duckdb("BEGIN");
        write_manifest();
        run_duckdb("COMMIT");
    }

    CommitTransactionCommand();
    return at_wal_end ? WAL_CAUGHT_UP : WAL_CONTINUE;
}

static LogicalDecodingContext *
begin_decoding(void)
{
    LogicalDecodingContext *decode;

    decoded_lsn = applied_lsn;
    incomplete_wal_boundary = InvalidXLogRecPtr;
    publish_worker(PRISM_CATCHING_UP);
    decode = CreateDecodingContext(applied_lsn, NIL, false, &prism_streaming_wal_reader,
                                   NULL, NULL, NULL);
    XLogBeginRead(decode->reader, MyReplicationSlot->data.restart_lsn);
    return decode;
}

static void
reset_decode(LogicalDecodingContext *decode)
{
    /* Discard the durable watermark before replacing the slot. A crash
     * during initialization must not pair the old file with a new slot. */
    run_duckdb("DROP TABLE IF EXISTS mirror_state");
    durable_manifest = false;
    if (decode)
        FreeDecodingContext(decode);
    if (MyReplicationSlot)
#if PG_VERSION_NUM >= 190000
        ReplicationSlotDropAcquired(false);
#else
        ReplicationSlotDropAcquired();
#endif
    clear_pending_rows();
    rebuild_requested = false;
}

static void
pause_mirrors(LogicalDecodingContext *decode)
{
    uint64 wal_bytes = retained_wal_bytes();
    char *sql = psprintf("CREATE OR REPLACE TABLE mirror_pause AS SELECT " INT64_FORMAT
                         "::BIGINT AS generation, " UINT64_FORMAT "::UBIGINT AS wal_bytes",
                         rebuild_generation, wal_bytes);

    /* Persist the pause before dropping the slot so a crash cannot
     * accidentally re-enable CDC or leave the old slot pinning WAL. */
    run_duckdb(sql);
    pfree(sql);
    paused_wal_bytes = wal_bytes;
    applied_lsn = decoded_lsn = InvalidXLogRecPtr;
    worker_ready = false;
    publish_worker(PRISM_PAUSED);
    reset_decode(decode);
    elog(LOG, "pg_prism paused and dropped slot \"%s\" after retaining " UINT64_FORMAT " bytes of WAL",
         slot_name, wal_bytes);
}

static void
wait_until_resumed(void)
{
    duckdb_result result;
    int64 paused_generation = 0;
    bool paused = duckdb_query(mirror_writer, "SELECT generation, wal_bytes FROM mirror_pause", &result) == DuckDBSuccess &&
        duckdb_row_count(&result) == 1;

    if (paused)
    {
        paused_generation = duckdb_value_int64(&result, 0, 0);
        paused_wal_bytes = duckdb_value_uint64(&result, 1, 0);
    }
    duckdb_destroy_result(&result);
    if (!paused)
    {
        prism_finish_resume_request();
        return;
    }

    if (acquire_prism_slot())
        reset_decode(NULL);
    while (true)
    {
        TimeLineID timeline;
        bool uninstalled;

        reload_worker_config();
        target_lsn = wal_boundary(&timeline, &source_in_recovery);
        StartTransactionCommand();
        PushActiveSnapshot(GetTransactionSnapshot());
        uninstalled = automatic_database_uninstalled();
        if (!uninstalled)
            rebuild_generation = read_rebuild_generation();
        PopActiveSnapshot();
        CommitTransactionCommand();
        if (uninstalled)
        {
            run_duckdb("DROP TABLE mirror_pause");
            proc_exit(0);
        }
        if (rebuild_generation != paused_generation || prism_resume_requested())
            break;
        publish_worker(PRISM_PAUSED);
        wait_for_work(prism_poll_ms);
    }
    run_duckdb("DROP TABLE mirror_pause");
    prism_finish_resume_request();
    paused_wal_bytes = 0;
}

static LogicalDecodingContext *
rebuild_mirrors(LogicalDecodingContext *decode)
{
    target_lsn = wal_boundary(&source_timeline, &source_in_recovery);
    for (int i = 0; i < source_count; i++)
    {
        sources[i].snapshot_rows = 0;
        sources[i].snapshot_complete = false;
    }
    publish_worker(PRISM_BUILDING);
    reset_decode(decode);

    build_snapshot();
    return begin_decoding();
}

static void
wait_for_sources(void)
{
    bool cleaned = false;

    for (;;)
    {
        bool has_registrations = false;
        bool uninstalled;

        reload_worker_config();
        StartTransactionCommand();
        PushActiveSnapshot(GetTransactionSnapshot());
        uninstalled = automatic_database_uninstalled();
        if (uninstalled)
            source_count = 0;
        else
            load_initial_sources(&has_registrations);
        PopActiveSnapshot();
        CommitTransactionCommand();
        if (source_count)
            return;

        if (!cleaned)
        {
            if (acquire_prism_slot())
                reset_decode(NULL);
            run_duckdb("BEGIN");
            drop_mirror_objects();
            run_duckdb("COMMIT");
            cleaned = true;
        }
        if (uninstalled)
            proc_exit(0);
        publish_worker(has_registrations ? PRISM_INVALID : PRISM_WAITING);
        wait_for_work(prism_poll_ms);
    }
}

static LogicalDecodingContext *
initialize_mirrors(void)
{
    bool has_registrations;

    wait_for_sources();
    wait_until_resumed();
    if (!acquire_prism_slot())
        return rebuild_mirrors(NULL);

    target_lsn = wal_boundary(&source_timeline, &source_in_recovery);
    StartTransactionCommand();
    if (automatic_database_uninstalled())
    {
        CommitTransactionCommand();
        reset_decode(NULL);
        proc_exit(0);
    }
#if PG_VERSION_NUM >= 190000
    CheckLogicalDecodingRequirements(false);
    EnsureLogicalDecodingEnabled();
#else
    CheckLogicalDecodingRequirements();
#endif
    PushActiveSnapshot(GetTransactionSnapshot());
    load_initial_sources(&has_registrations);
    rebuild_generation = read_rebuild_generation();
    if (retention_exceeded())
    {
        PopActiveSnapshot();
        CommitTransactionCommand();
        pause_mirrors(NULL);
        wait_until_resumed();
        return rebuild_mirrors(NULL);
    }
    applied_lsn = source_count ? read_manifest() : InvalidXLogRecPtr;
    if (!XLogRecPtrIsInvalid(applied_lsn))
    {
        for (int i = 0; i < source_count; i++)
        {
            Relation relation = table_open(sources[i].oid, NoLock);

            tables[i].schema = describe_locked_source(relation);
            table_close(relation, NoLock);
            create_duck_table(sources[i].oid, tables[i].schema, true);
            sources[i].snapshot_complete = true;
        }
        durable_manifest = true;
        elog(LOG, "pg_prism resumed mirror from %X/%08X using slot \"%s\"",
             LSN_FORMAT_ARGS(applied_lsn), slot_name);
    }
    PopActiveSnapshot();
    CommitTransactionCommand();

    if (XLogRecPtrIsInvalid(applied_lsn))
        return rebuild_mirrors(NULL);
    return begin_decoding();
}

static void
run_worker(void)
{
    LogicalDecodingContext *decode;

    if (prism_automatic_databases())
    {
        bool uninstalled;

        StartTransactionCommand();
        uninstalled = automatic_database_uninstalled();
        CommitTransactionCommand();
        if (uninstalled)
        {
            if (acquire_prism_slot())
                reset_decode(NULL);
            return;
        }
    }
    BackgroundWorkerBlockSignals();
    open_mirror();
    start_quack();
    BackgroundWorkerUnblockSignals();
    decode = initialize_mirrors();

    for (;;)
    {
        PrismWalAction action;

        reload_worker_config();
        action = read_wal(decode);

        if (action == WAL_PAUSE)
        {
            pause_mirrors(decode);
            decode = initialize_mirrors();
            continue;
        }

        if (action == WAL_NO_SOURCES)
        {
            worker_ready = false;
            reset_decode(decode);
            decode = initialize_mirrors();
            continue;
        }
        if (action == WAL_REBUILD)
        {
            worker_ready = false;
            decode = rebuild_mirrors(decode);
            continue;
        }
        if (action == WAL_CAUGHT_UP && !pending_rows)
            worker_ready = true;
        publish_worker(worker_ready ? PRISM_READY : PRISM_CATCHING_UP);
        if (action == WAL_CAUGHT_UP)
        {
            long delay = prism_poll_ms;

            if (pending_rows)
            {
                double remaining = batch_time_remaining();

                if (remaining <= 0)
                    continue;
                delay = Min(delay, Min(PRISM_ACTIVE_POLL_MS, Max(1L, (long) remaining)));
            }
            wait_for_work(delay);
        }
    }
}

void
prism_worker_main(Datum arg)
{
    pqsignal(SIGTERM, die);
    pqsignal(SIGHUP, SignalHandlerForConfigReload);
    BackgroundWorkerUnblockSignals();
    mirror_credentials.port = prism_connect_worker(arg);
    snprintf(slot_name, sizeof(slot_name), "pg_prism_%u", MyDatabaseId);
    SetConfigOption("DateStyle", "ISO, YMD", PGC_USERSET, PGC_S_SESSION);
    SetConfigOption("TimeZone", "UTC", PGC_USERSET, PGC_S_SESSION);
    /* Trust our output plugin in this worker without exposing it to replication clients. */
    if (GetConfigOption("output_plugin_libraries", true, false) != NULL)
        SetConfigOption("output_plugin_libraries", "pg_prism", PGC_SUSET, PGC_S_OVERRIDE);
    source_in_recovery = RecoveryInProgress();
    before_shmem_exit(close_worker, 0);
    PG_TRY();
    {
        run_worker();
    }
    PG_CATCH();
    {
        ErrorData *error;

        MemoryContextSwitchTo(TopMemoryContext);
        error = CopyErrorData();
        prism_report_worker_error(error->message);
        FreeErrorData(error);
        PG_RE_THROW();
    }
    PG_END_TRY();
}

static void
mark_recopy(PrismSource *source, PrismTable *table)
{
    source->rebuilding = true;
    source->snapshot_complete = false;
    table->recopy = true;
}

static void
record_change(PrismSource *source, PrismTable *table, const StringInfoData *key_bytes,
              HeapTuple tuple, TupleDesc desc, bool deleted)
{
    PrismKey key = {.source = source->oid, .length = key_bytes->len, .data = key_bytes->data};
    const PrismSchema *schema = table->schema;
    bool found;
    PrismRow *row;
    MemoryContext previous;

    if (rebuild_requested || table->recopy)
        return;

    if (!pending_rows)
        start_pending_rows();
    row = hash_search(pending_rows, &key, HASH_ENTER, &found);
    if (!found && hash_get_num_entries(pending_rows) > PRISM_MAX_PENDING_ROWS)
    {
        rebuild_requested = true;
        return;
    }
    if (!found)
    {
        row->key.data = MemoryContextAlloc(pending_context, key.length);
        memcpy(row->key.data, key.data, key.length);
        row->cells = NULL;
        row->next = table->rows;
        table->rows = row;
    }
    row->deleted = deleted;

    previous = MemoryContextSwitchTo(pending_context);
    free_row_cells(schema, row);
    row->cells = palloc0(schema->count * sizeof(*row->cells));
    for (int i = 0; i < schema->count; i++)
        row->cells[i].is_null = true;
    for (int i = 0; i < (deleted ? schema->key_count : schema->count); i++)
    {
        int index = deleted ? schema->key_indexes[i] : i;
        const PrismColumn *column = &schema->columns[index];
        PrismCell *cell = &row->cells[index];
        Datum value = column->attnum > desc->natts ?
            getmissingattr(table->added_columns, column->attnum, &cell->is_null) :
            heap_getattr(tuple, column->attnum, desc, &cell->is_null);

        if (!cell->is_null && (column->type == TEXTOID || column->type == VARCHAROID ||
                               column->type == NUMERICOID) &&
            VARATT_IS_EXTERNAL_ONDISK(DatumGetPointer(value)))
        {
            /* A change can omit unchanged external TOAST values. */
            cell->is_null = true;
            mark_recopy(source, table);
            break;
        }
        cell->value = cell_value(column, value, cell->is_null);
        if (!valid_mirror_cell(column, cell))
        {
            mark_recopy(source, table);
            break;
        }
    }
    MemoryContextSwitchTo(previous);
    source->changed = true;
}

static bool
read_change_key(const PrismSchema *schema, HeapTuple tuple, TupleDesc desc, StringInfo key)
{
    /* Encode keys for in-memory equality. DuckDB receives the original typed
     * values through the staging table. Fixed-width values and length-prefixed
     * strings keep different composite keys distinct. */
    initStringInfoExt(key, 64);
    for (int i = 0; i < schema->key_count; i++)
    {
        const PrismColumn *column = &schema->columns[schema->key_indexes[i]];
        bool is_null;
        Datum value = heap_getattr(tuple, column->attnum, desc, &is_null);

        if (is_null)
            return false;
        switch (column->type)
        {
            case INT2OID:
            case INT4OID:
            case INT8OID:
            {
                int64 integer = column->type == INT2OID ? DatumGetInt16(value) :
                    column->type == INT4OID ? DatumGetInt32(value) : DatumGetInt64(value);

                appendBinaryStringInfoNT(key, (const char *) &integer, sizeof(integer));
                break;
            }
            case UUIDOID:
                appendBinaryStringInfoNT(key, (const char *) DatumGetUUIDP(value)->data, UUID_LEN);
                break;
            case TEXTOID:
            case VARCHAROID:
            {
                struct varlena *original = (struct varlena *) DatumGetPointer(value);
                struct varlena *text;
                uint32 length;

                if (VARATT_IS_EXTERNAL_ONDISK(original))
                    return false;
                text = PG_DETOAST_DATUM_PACKED(value);
                length = VARSIZE_ANY_EXHDR(text);
                appendBinaryStringInfoNT(key, (const char *) &length, sizeof(length));
                appendBinaryStringInfoNT(key, VARDATA_ANY(text), length);
                if (text != original)
                    pfree(text);
                break;
            }
            default:
                elog(ERROR, "unsupported pg_prism primary key type %u", column->type);
        }
    }
    return true;
}

static bool
snapshot_contains_change(const PrismTable *table, const ReorderBufferTXN *txn)
{
    const PrismVisibility *snapshot = table->copy_snapshot;
    TransactionId xid = TransactionIdIsValid(txn->toplevel_xid) ? txn->toplevel_xid : txn->xid;

    if (!snapshot || txn->end_lsn > table->copy_fence)
        return false;
    if (TransactionIdPrecedes(xid, snapshot->xmin))
        return true;
    if (TransactionIdFollowsOrEquals(xid, snapshot->xmax))
        return false;
    /* The callback has a top-level xid; no pg_subtrans lookup is needed. */
    for (int i = 0; i < snapshot->count; i++)
        if (TransactionIdEquals(xid, snapshot->running[i]))
            return false;
    return true;
}

static bool
matches_decoded_tuple(const PrismTable *table, TupleDesc desc)
{
    const PrismSchema *schema = table->schema;

    for (int i = 0; i < schema->count; i++)
    {
        const PrismColumn *column = &schema->columns[i];
        Form_pg_attribute attribute;

        if (column->attnum > desc->natts && table->added_columns && column->attnum > table->old_last_attnum)
            continue;
        if (column->attnum > desc->natts)
            return false;
        attribute = TupleDescAttr(desc, column->attnum - 1);
        if (attribute->attisdropped || !same_duck_column(column, attribute->atttypid, attribute->atttypmod))
            return false;
    }
    return true;
}

/* Use the historic relcache entry. A transaction can drop a key, change
 * rows, and restore the original definition before refresh_sources sees it.
 * An UPDATE without an old tuple only implies an unchanged mirror key if
 * every key column participated in the replica identity at that point. */
static bool
identity_covers_key(Relation relation, const PrismSchema *schema)
{
    Bitmapset *identity;
    bool covered = true;

    if (relation->rd_rel->relreplident != REPLICA_IDENTITY_DEFAULT)
        return false;
    identity = RelationGetIdentityKeyBitmap(relation);
    for (int i = 0; i < schema->key_count; i++)
    {
        AttrNumber attnum = schema->columns[schema->key_indexes[i]].attnum;

        if (!bms_is_member(attnum - FirstLowInvalidHeapAttributeNumber, identity))
        {
            covered = false;
            break;
        }
    }
    bms_free(identity);
    return covered;
}

static void
prism_decode_startup(LogicalDecodingContext *ctx, OutputPluginOptions *options, bool is_init)
{
    if (!mirror_writer)
        ereport(ERROR, (errmsg("pg_prism output plugin is reserved for its mirror worker")));
    options->output_type = OUTPUT_PLUGIN_BINARY_OUTPUT;
}

static void
prism_decode_begin(LogicalDecodingContext *ctx, ReorderBufferTXN *txn)
{
}

static void
prism_decode_change(LogicalDecodingContext *ctx, ReorderBufferTXN *txn,
                    Relation relation, ReorderBufferChange *change)
{
    PrismSource *source = find_source(sources, source_count, RelationGetRelid(relation));
    PrismTable *table;
    TupleDesc desc;
    HeapTuple old_row;
    HeapTuple new_row;
    StringInfoData old_key = {0};
    StringInfoData new_key = {0};

    if (!source || rebuild_requested || txn->end_lsn <= applied_lsn)
        return;
    table = &tables[source - sources];
    if (table->recopy || snapshot_contains_change(table, txn))
        return;
    if (source->invalid)
    {
        mark_recopy(source, table);
        return;
    }

    desc = RelationGetDescr(relation);
    if (!matches_decoded_tuple(table, desc) ||
        (change->action != REORDER_BUFFER_CHANGE_INSERT && !identity_covers_key(relation, table->schema)))
    {
        mark_recopy(source, table);
        return;
    }
    old_row = change->data.tp.oldtuple;
    new_row = change->data.tp.newtuple;

    if ((change->action == REORDER_BUFFER_CHANGE_DELETE && !old_row) ||
        (change->action != REORDER_BUFFER_CHANGE_DELETE && !new_row))
    {
        mark_recopy(source, table);
        return;
    }
    if ((old_row && !read_change_key(table->schema, old_row, desc, &old_key)) ||
        (new_row && !read_change_key(table->schema, new_row, desc, &new_key)))
    {
        mark_recopy(source, table);
    }
    else
    {
        /* An UPDATE may replace an existing key even with no old tuple. */
        if (change->action != REORDER_BUFFER_CHANGE_INSERT)
            table->batch_actions |= PRISM_BATCH_REMOVE;
        if (change->action != REORDER_BUFFER_CHANGE_DELETE)
            table->batch_actions |= PRISM_BATCH_APPEND;
        if (old_row && (!new_row || old_key.len != new_key.len ||
                        memcmp(old_key.data, new_key.data, old_key.len) != 0))
            record_change(source, table, &old_key, old_row, desc, true);
        if (new_row)
            record_change(source, table, &new_key, new_row, desc, false);
    }
    if (old_key.data)
        pfree(old_key.data);
    if (new_key.data)
        pfree(new_key.data);
}

static void
prism_decode_truncate(LogicalDecodingContext *ctx, ReorderBufferTXN *txn,
                      int nrelations, Relation relations[], ReorderBufferChange *change)
{
    for (int i = 0; i < nrelations; i++)
    {
        PrismSource *source = find_source(sources, source_count, RelationGetRelid(relations[i]));
        PrismTable *table;

        if (!source || rebuild_requested || txn->end_lsn <= applied_lsn)
            continue;
        table = &tables[source - sources];
        if (table->recopy || snapshot_contains_change(table, txn))
            continue;
        if (source->invalid)
        {
            mark_recopy(source, table);
            continue;
        }
        if (!pending_rows)
            start_pending_rows();
        while (table->rows)
        {
            PrismRow *row = table->rows;
            char *key_data = row->key.data;

            table->rows = row->next;
            free_row_cells(table->schema, row);
            hash_search(pending_rows, &row->key, HASH_REMOVE, NULL);
            pfree(key_data);
        }
        table->batch_actions = 0;
        table->truncate = true;
        source->changed = true;
    }
}

static void
prism_decode_commit(LogicalDecodingContext *ctx, ReorderBufferTXN *txn, XLogRecPtr lsn)
{
}

void
_PG_output_plugin_init(OutputPluginCallbacks *callbacks)
{
    callbacks->startup_cb = prism_decode_startup;
    callbacks->begin_cb = prism_decode_begin;
    callbacks->change_cb = prism_decode_change;
    callbacks->truncate_cb = prism_decode_truncate;
    callbacks->commit_cb = prism_decode_commit;
}
