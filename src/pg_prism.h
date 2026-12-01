#ifndef PG_PRISM_H
#define PG_PRISM_H

#include "access/xlogdefs.h"
#include "lib/stringinfo.h"
#include "nodes/parsenodes.h"
#include "nodes/pg_list.h"
#include "storage/relfilelocator.h"
#include "utils/relcache.h"

#define PRISM_TOKEN_SIZE 65
#define PRISM_SIGNING_KEY_SIZE 32
#define PRISM_AGGREGATE_SQL "SELECT count(*) AS row_count, sum(amount)::VARCHAR AS total_amount FROM prism_mirror.r_%u"
#define PRISM_COUNT_SQL "SELECT count(*) AS row_count FROM prism_mirror.r_%u"

typedef struct PrismColumn
{
    char name[NAMEDATALEN];
    AttrNumber attnum;
    Oid type;
    Oid output;
    int32 typmod;
    bool not_null;
} PrismColumn;

typedef struct PrismSchema
{
    int count;
    int key_count;
    int key_indexes[INDEX_MAX_KEYS];
    bool sum_amount;
    PrismColumn columns[FLEXIBLE_ARRAY_MEMBER];
} PrismSchema;

#define PrismSchemaSize(ncolumns) (offsetof(PrismSchema, columns) + (ncolumns) * sizeof(PrismColumn))

typedef struct PrismSource
{
    Oid oid;
    RelFileLocator locator;
    uint64 schema_hash;
    int64 schema_revision;
    int64 snapshot_rows;
    double snapshot_rows_estimate;
    bool snapshot_complete;
    bool rebuilding;
    bool invalid;
    bool sum_amount;
    bool changed;
} PrismSource;

typedef struct PrismProgress
{
    XLogRecPtr applied_lsn;
    XLogRecPtr decoded_lsn;
    XLogRecPtr target_lsn;
    int64 rebuild_generation;
    uint64 retained_wal_bytes;
    uint64 paused_wal_bytes;
    bool slot_acquired;
    bool in_recovery;
} PrismProgress;

typedef enum PrismPhase
{
    PRISM_STOPPED,
    PRISM_WAITING,
    PRISM_BUILDING,
    PRISM_CATCHING_UP,
    PRISM_READY,
    PRISM_INVALID,
    PRISM_PAUSED
} PrismPhase;

typedef struct PrismReadCredentials
{
    int port;
    char token[PRISM_TOKEN_SIZE];
    uint8 signing_key[PRISM_SIGNING_KEY_SIZE];
} PrismReadCredentials;

extern char *prism_directory;
extern bool prism_directory_is_default;
extern char *prism_extension_directory;
extern int prism_poll_ms;
extern int prism_duckdb_threads;
extern int prism_percentile_memory_mb;
extern int prism_batch_rows;
extern int prism_flush_ms;
extern bool prism_flush_at_wal_end;
extern int prism_max_slot_wal_keep_size_mb;

extern void prism_validate_source(Relation relation);
extern const char *prism_source_error(Relation relation);
extern const char *prism_describe_source(Relation relation, PrismSchema **result);
extern uint64 prism_schema_hash(const PrismSchema *schema);
extern int prism_source_position(const PrismSource *sources, int count, Oid oid);
extern void prism_publish(PrismPhase phase, const PrismSource *sources, int count,
                          const PrismProgress *progress, const PrismReadCredentials *credentials);
extern void prism_report_worker_error(const char *message);
extern bool prism_resume_requested(void);
extern void prism_finish_resume_request(void);
extern Oid *prism_local_rebuilds(int *count);
extern void prism_finish_local_rebuild(Oid source);
extern const char *prism_read_credentials(const List *sources, int max_lag_bytes, XLogRecPtr min_lsn,
                                          PrismReadCredentials *credentials);
extern bool prism_sources_known(const List *sources);
extern Query *prism_group_before_join(Query *query, Index fact_rti, Index dictionary_rti);
extern Query *prism_group_before_scalar_lookup(Query *query, Index fact_rti);
extern bool prism_database_is_configured(void);
extern bool prism_automatic_databases(void);
extern int prism_connect_worker(Datum arg);
extern Oid *prism_storage_sources(PrismReadCredentials *credentials, int *count);
extern char *prism_local_mirror_path(void);
extern void prism_route_init(void);
extern void prism_quote_identifier(StringInfo sql, const char *identifier);
extern void prism_hex_encode(char *out, const uint8 *data, size_t size);
extern PGDLLEXPORT void prism_worker_main(Datum arg);
extern PGDLLEXPORT void prism_launcher_main(Datum arg);

#endif
