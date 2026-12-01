#include "postgres.h"

#include "access/genam.h"
#include "access/table.h"
#include "access/xact.h"
#include "access/xlog.h"
#include "access/xlogrecovery.h"
#include "catalog/objectaccess.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_database.h"
#include "catalog/pg_extension.h"
#include "catalog/pg_index.h"
#include "catalog/pg_shseclabel.h"
#include "catalog/pg_type_d.h"
#include "commands/dbcommands.h"
#include "commands/extension.h"
#include "commands/seclabel.h"
#include "commands/trigger.h"
#include "common/hashfn.h"
#include "executor/spi.h"
#include "fmgr.h"
#include "funcapi.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "portability/instr_time.h"
#include "postmaster/bgworker.h"
#include "replication/slot.h"
#include "storage/dsm_registry.h"
#include "storage/ipc.h"
#include "storage/latch.h"
#include "storage/lmgr.h"
#include "storage/lock.h"
#include "storage/lwlock.h"
#include "storage/shmem.h"
#include "storage/waiteventset.h"
#include "tcop/tcopprot.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/pg_lsn.h"
#include "utils/rel.h"
#include "utils/syscache.h"
#include "utils/timestamp.h"
#include "utils/tuplestore.h"
#include "utils/varlena.h"
#include "utils/wait_classes.h"

#include "pg_prism.h"

#if PG_VERSION_NUM < 180000 || PG_VERSION_NUM >= 200000
#error pg_prism requires PostgreSQL 18 or 19
#endif

PG_MODULE_MAGIC_EXT(.name = "pg_prism", .version = PRISM_RELEASE);
PG_FUNCTION_INFO_V1(prism_create_mirror);
PG_FUNCTION_INFO_V1(prism_worker_status);
PG_FUNCTION_INFO_V1(prism_table_status);
PG_FUNCTION_INFO_V1(prism_mirror_progress);
PG_FUNCTION_INFO_V1(prism_reader_sql);
PG_FUNCTION_INFO_V1(prism_table_reader_sql);
PG_FUNCTION_INFO_V1(prism_node_progress);
PG_FUNCTION_INFO_V1(prism_request_resume);
PG_FUNCTION_INFO_V1(prism_request_rebuild);
PG_FUNCTION_INFO_V1(prism_wait_until_applied);
PG_FUNCTION_INFO_V1(prism_register_database);

#define PRISM_DATABASE_LABEL "mirror-enabled"

static char *prism_database;
static char *prism_databases;
static int prism_quack_port;
static object_access_hook_type previous_object_access;
char *prism_directory;
bool prism_directory_is_default;
char *prism_extension_directory;
int prism_poll_ms;
int prism_duckdb_threads;
int prism_percentile_memory_mb;
int prism_batch_rows;
int prism_flush_ms;
bool prism_flush_at_wal_end;
int prism_max_slot_wal_keep_size_mb;

typedef struct PrismStatus
{
    Oid database;
    PrismPhase phase;
    PrismProgress progress;
    int pid;
    int count;
    Oid single_source;
    PrismReadCredentials credentials;
} PrismStatus;

static const char *const phases[] = {
    "stopped", "waiting", "building", "catching_up", "ready", "invalid", "paused"
};

typedef struct PrismDatabaseState
{
    LWLock mutex;
    PrismStatus status;
    dsa_pointer sources;
    Size source_capacity;
    bool resume_requested;
    int rebuild_count;
    dsa_pointer rebuild_sources;
    Size rebuild_capacity;
    char last_worker_error[256];
} PrismDatabaseState;

static PrismDatabaseState *prism_database_states;
static char **prism_database_names;
static int prism_database_count;
static int prism_state_count;
static bool prism_multi_database;
static PrismDatabaseState *prism_shared;
static bool prism_state_initialized;
static dsa_area *prism_shared_area;

static void
initialize_database_states(int tranche)
{
    memset(prism_database_states, 0, prism_state_count * sizeof(PrismDatabaseState));
    for (int i = 0; i < prism_state_count; i++)
        LWLockInitialize(&prism_database_states[i].mutex, tranche);
}

#if PG_VERSION_NUM >= 190000
static void
prism_shmem_request(void *arg)
{
    if (prism_state_count)
        ShmemRequestStruct(.name = "pg_prism status",
                           .size = mul_size(prism_state_count, sizeof(PrismDatabaseState)),
                           .ptr = (void **) &prism_database_states);
}

static void
prism_shmem_init(void *arg)
{
    if (prism_state_count)
        initialize_database_states(LWLockNewTrancheId("pg_prism state"));
}

static const ShmemCallbacks prism_shmem_callbacks = {
    .request_fn = prism_shmem_request,
    .init_fn = prism_shmem_init,
};
#else
static shmem_request_hook_type previous_shmem_request;
static shmem_startup_hook_type previous_shmem_startup;

static void
prism_shmem_request(void)
{
    if (previous_shmem_request)
        previous_shmem_request();
    if (prism_state_count)
    {
        RequestAddinShmemSpace(mul_size(prism_state_count, sizeof(PrismDatabaseState)));
        RequestNamedLWLockTranche("pg_prism state", 1);
    }
}

static void
prism_shmem_init(void)
{
    bool found;

    if (previous_shmem_startup)
        previous_shmem_startup();
    if (!prism_state_count)
        return;

    LWLockAcquire(AddinShmemInitLock, LW_EXCLUSIVE);
    prism_database_states = ShmemInitStruct("pg_prism status",
                                            mul_size(prism_state_count, sizeof(PrismDatabaseState)), &found);
    if (!found)
        initialize_database_states(GetNamedLWLockTranche("pg_prism state")->lock.tranche);
    LWLockRelease(AddinShmemInitLock);
}

static void
initialize_area_handle(void *memory)
{
    dsa_area *area = dsa_create(GetNamedLWLockTranche("pg_prism state")->lock.tranche);

    dsa_pin(area);
    *(dsa_handle *) memory = dsa_get_handle(area);
    dsa_detach(area);
}
#endif

static void
read_database_config(void)
{
    MemoryContext previous = MemoryContextSwitchTo(TopMemoryContext);
    char *list = pstrdup(prism_databases);
    List *names = NIL;
    ListCell *cell;
    int index = 0;

    if (!SplitGUCList(list, ',', &names))
        ereport(FATAL, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("prism.databases must be a comma-separated list of database names")));
    prism_multi_database = names != NIL;
    if (prism_multi_database && *prism_database)
        ereport(FATAL, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("configure only one of prism.database and prism.databases")));
    if (!prism_multi_database && *prism_database)
        names = list_make1(prism_database);

    prism_database_count = list_length(names);
    if (prism_quack_port && prism_database_count > 65536 - prism_quack_port)
        ereport(FATAL, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("prism.quack_port leaves too few consecutive ports for prism.databases")));
    if (prism_multi_database && prism_database_count >= max_worker_processes)
        ereport(FATAL, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("pg_prism requires a worker slot for each configured database and one for the launcher"),
                        errhint("Increase max_worker_processes.")));

    prism_database_names = palloc_array(char *, prism_database_count);
    foreach(cell, names)
    {
        char *name = lfirst(cell);

        if (!*name || strlen(name) >= NAMEDATALEN)
            ereport(FATAL, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                            errmsg("invalid pg_prism database name \"%s\"", name)));
        for (int i = 0; i < index; i++)
            if (strcmp(name, prism_database_names[i]) == 0)
                ereport(FATAL, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                                errmsg("database \"%s\" occurs more than once in prism.databases", name)));
        prism_database_names[index++] = pstrdup(name);
    }
    list_free(names);
    pfree(list);
    MemoryContextSwitchTo(previous);
}

bool
prism_automatic_databases(void)
{
    return prism_database_count == 0;
}

static bool
prism_has_database_state(void)
{
    if (!prism_database_states || !OidIsValid(MyDatabaseId))
        return false;
    if (prism_automatic_databases())
    {
        if (prism_shared)
        {
            bool matches;

            LWLockAcquire(&prism_shared->mutex, LW_SHARED);
            matches = prism_shared->status.database == MyDatabaseId;
            LWLockRelease(&prism_shared->mutex);
            if (matches)
                return true;
        }
        prism_shared = NULL;
        for (int i = 0; i < prism_state_count; i++)
        {
            PrismDatabaseState *state = &prism_database_states[i];
            bool matches;

            LWLockAcquire(&state->mutex, LW_SHARED);
            matches = state->status.database == MyDatabaseId;
            LWLockRelease(&state->mutex);
            if (matches)
            {
                prism_shared = state;
                break;
            }
        }
        return prism_shared != NULL;
    }
    if (!prism_state_initialized)
    {
        char *name = get_database_name(MyDatabaseId);

        for (int i = 0; name && i < prism_database_count; i++)
        {
            if (strcmp(name, prism_database_names[i]) == 0)
            {
                prism_shared = &prism_database_states[i];
                break;
            }
        }
        if (name)
            pfree(name);
        prism_state_initialized = true;
    }
    return prism_shared != NULL;
}

bool
prism_database_is_configured(void)
{
    if (prism_automatic_databases())
        return prism_database_states && OidIsValid(MyDatabaseId) &&
            OidIsValid(get_extension_oid("pg_prism", true));
    return prism_has_database_state();
}

static void
configure_worker(BackgroundWorker *worker, int index, Oid database)
{
    if (prism_automatic_databases())
        snprintf(worker->bgw_name, sizeof(worker->bgw_name), "pg_prism mirror: %u", database);
    else
        snprintf(worker->bgw_name, sizeof(worker->bgw_name), "pg_prism mirror: %s", prism_database_names[index]);
    strlcpy(worker->bgw_type, "pg_prism mirror", sizeof(worker->bgw_type));
    strlcpy(worker->bgw_library_name, "pg_prism", sizeof(worker->bgw_library_name));
    strlcpy(worker->bgw_function_name, "prism_worker_main", sizeof(worker->bgw_function_name));
    worker->bgw_flags = BGWORKER_SHMEM_ACCESS | BGWORKER_BACKEND_DATABASE_CONNECTION;
    worker->bgw_start_time = BgWorkerStart_ConsistentState;
    worker->bgw_restart_time = 5;
    worker->bgw_main_arg = ObjectIdGetDatum(database);
    memcpy(worker->bgw_extra, &index, sizeof(index));
    if (OidIsValid(database))
    {
#if PG_VERSION_NUM >= 190000
        worker->bgw_flags |= BGWORKER_INTERRUPTIBLE;
#endif
        worker->bgw_restart_time = BGW_NEVER_RESTART;
    }
}

int
prism_connect_worker(Datum arg)
{
    Oid database = DatumGetObjectId(arg);
    LOCKTAG locktag;
    int index;

    memcpy(&index, MyBgworkerEntry->bgw_extra, sizeof(index));
    if (!OidIsValid(database))
        BackgroundWorkerInitializeConnection(prism_database_names[index], NULL, 0);
    else if (prism_automatic_databases())
        BackgroundWorkerInitializeConnectionByOid(database, InvalidOid, 0);
    else
    {
        char *name;
        bool matches;

        BackgroundWorkerInitializeConnectionByOid(database, InvalidOid, 0);
        StartTransactionCommand();
        name = get_database_name(MyDatabaseId);
        matches = name && strcmp(name, prism_database_names[index]) == 0;
        CommitTransactionCommand();
        if (!matches)
            proc_exit(0);
    }

    /* PostgreSQL's SQL advisory locks use tag kinds 1 and 2. */
    SET_LOCKTAG_ADVISORY(locktag, MyDatabaseId, 0, 0, 3);
    if (LockAcquire(&locktag, ExclusiveLock, true, true) == LOCKACQUIRE_NOT_AVAIL)
        proc_exit(0);

    prism_shared = &prism_database_states[index];
    prism_state_initialized = true;
    LWLockAcquire(&prism_shared->mutex, LW_EXCLUSIVE);
    if (prism_shared->status.database != MyDatabaseId)
    {
        prism_shared->status = (PrismStatus) {.database = MyDatabaseId};
        prism_shared->resume_requested = false;
        prism_shared->rebuild_count = 0;
        prism_shared->last_worker_error[0] = '\0';
    }
    LWLockRelease(&prism_shared->mutex);
    return prism_automatic_databases() || !prism_quack_port ? 0 : prism_quack_port + index;
}

typedef struct PrismChildWorker
{
    BackgroundWorkerHandle *handle;
    Oid database;
    TimestampTz retry_at;
    bool reported_no_slot;
} PrismChildWorker;

static void
check_database_label(const ObjectAddress *object, const char *label)
{
    if (!superuser() || object->classId != DatabaseRelationId ||
        (label && strcmp(label, PRISM_DATABASE_LABEL) != 0))
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("invalid pg_prism database label")));
}

static void
set_database_registration(bool enable)
{
    ObjectAddress database = {.classId = DatabaseRelationId, .objectId = MyDatabaseId};
    char *label = GetSecurityLabel(&database, "pg_prism");
    bool registered = label != NULL;

    if (label)
        pfree(label);
    if (registered == enable)
        return;

    /* Serialize simultaneous first registrations. PostgreSQL keeps labels in WAL. */
    LockRelationOid(SharedSecLabelRelationId, ShareRowExclusiveLock);
    label = GetSecurityLabel(&database, "pg_prism");
    if ((label != NULL) != enable)
        SetSecurityLabel(&database, "pg_prism", enable ? PRISM_DATABASE_LABEL : NULL);
    if (label)
        pfree(label);
}

Datum
prism_register_database(PG_FUNCTION_ARGS)
{
    TriggerData *trigger = CALLED_AS_TRIGGER(fcinfo) ? (TriggerData *) fcinfo->context : NULL;

    if (!superuser())
        ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                        errmsg("pg_prism mirror administration requires a superuser")));
    if (trigger && !trigger->tg_newtable)
        elog(ERROR, "pg_prism registration trigger requires an INSERT transition table");
    if (!trigger || tuplestore_tuple_count(trigger->tg_newtable) > 0)
        set_database_registration(true);
    if (trigger)
        PG_RETURN_POINTER(NULL);
    PG_RETURN_VOID();
}

static void
prism_object_access(ObjectAccessType access, Oid class_id, Oid object_id, int sub_id, void *arg)
{
    if (previous_object_access)
        previous_object_access(access, class_id, object_id, sub_id, arg);
    if (access == OAT_DROP && class_id == ExtensionRelationId &&
        object_id == get_extension_oid("pg_prism", true))
        set_database_registration(false);
}

static List *
registered_databases(void)
{
    Relation labels = table_open(SharedSecLabelRelationId, AccessShareLock);
    SysScanDesc scan = systable_beginscan(labels, InvalidOid, false, NULL, 0, NULL);
    HeapTuple tuple;
    List *databases = NIL;

    while (HeapTupleIsValid(tuple = systable_getnext(scan)))
    {
        Form_pg_shseclabel label = (Form_pg_shseclabel) GETSTRUCT(tuple);
        bool is_null;
        Datum provider;
        char *name;

        if (label->classoid != DatabaseRelationId)
            continue;
        provider = heap_getattr(tuple, Anum_pg_shseclabel_provider, RelationGetDescr(labels), &is_null);
        if (is_null)
            continue;
        name = TextDatumGetCString(provider);
        if (strcmp(name, "pg_prism") == 0)
            databases = lappend_oid(databases, label->objoid);
        pfree(name);
    }
    systable_endscan(scan);
    table_close(labels, AccessShareLock);

    /* A crash can interrupt cleanup after DROP EXTENSION commits. */
    if (ReplicationSlotCtl)
    {
        LWLockAcquire(ReplicationSlotControlLock, LW_SHARED);
        for (int i = 0; i < max_replication_slots; i++)
        {
            ReplicationSlot *slot = &ReplicationSlotCtl->replication_slots[i];
            Oid database = InvalidOid;
            char name[NAMEDATALEN];

            if (!slot->in_use)
                continue;
            SpinLockAcquire(&slot->mutex);
            snprintf(name, sizeof(name), "pg_prism_%u", slot->data.database);
            if (strcmp(NameStr(slot->data.plugin), "pg_prism") == 0 &&
                strcmp(NameStr(slot->data.name), name) == 0)
                database = slot->data.database;
            SpinLockRelease(&slot->mutex);
            if (OidIsValid(database))
                databases = list_append_unique_oid(databases, database);
        }
        LWLockRelease(ReplicationSlotControlLock);
    }
    return databases;
}

typedef struct PrismLaunchableDatabase
{
    Oid oid;
    NameData name;
} PrismLaunchableDatabase;

static List *
launchable_databases(void)
{
    Relation catalog = table_open(DatabaseRelationId, AccessShareLock);
    SysScanDesc scan = systable_beginscan(catalog, InvalidOid, false, NULL, 0, NULL);
    HeapTuple tuple;
    List *databases = NIL;

    while (HeapTupleIsValid(tuple = systable_getnext(scan)))
    {
        Form_pg_database entry = (Form_pg_database) GETSTRUCT(tuple);
        PrismLaunchableDatabase *database;

        if (!entry->datallowconn)
            continue;
        database = palloc_object(PrismLaunchableDatabase);
        database->oid = entry->oid;
        database->name = entry->datname;
        databases = lappend(databases, database);
    }
    systable_endscan(scan);
    table_close(catalog, AccessShareLock);
    return databases;
}

static Oid
launchable_database_oid(const List *databases, const char *name)
{
    ListCell *cell;

    foreach(cell, databases)
    {
        const PrismLaunchableDatabase *database = lfirst(cell);

        if (strcmp(NameStr(database->name), name) == 0)
            return database->oid;
    }
    return InvalidOid;
}

static bool
launchable_database(const List *databases, Oid oid)
{
    ListCell *cell;

    foreach(cell, databases)
    {
        const PrismLaunchableDatabase *database = lfirst(cell);

        if (database->oid == oid)
            return true;
    }
    return false;
}

static void
start_child(PrismChildWorker *child, int index, Oid database, TimestampTz now)
{
    BackgroundWorker worker = {0};
    MemoryContext previous;

    configure_worker(&worker, index, database);
    worker.bgw_notify_pid = MyProcPid;
    child->database = database;
    previous = MemoryContextSwitchTo(TopMemoryContext);
    if (RegisterDynamicBackgroundWorker(&worker, &child->handle))
        child->reported_no_slot = false;
    else
    {
        if (!child->reported_no_slot)
            elog(LOG, "no background worker slot available for pg_prism database %u", database);
        child->reported_no_slot = true;
        child->retry_at = TimestampTzPlusMilliseconds(now, 5000);
    }
    MemoryContextSwitchTo(previous);
}

static void
clear_database_state(int index)
{
    PrismDatabaseState *state = &prism_database_states[index];

    LWLockAcquire(&state->mutex, LW_EXCLUSIVE);
    state->status = (PrismStatus) {0};
    state->resume_requested = false;
    state->rebuild_count = 0;
    state->last_worker_error[0] = '\0';
    LWLockRelease(&state->mutex);
}

static void
launch_registered_databases(PrismChildWorker *children, const List *launchable, TimestampTz now)
{
    List *databases = registered_databases();
    ListCell *cell;
    List *vacant = NIL;

    for (int i = 0; i < prism_state_count; i++)
    {
        PrismChildWorker *child = &children[i];
        bool allowed = OidIsValid(child->database) && launchable_database(launchable, child->database);
        bool wants_worker = allowed && list_member_oid(databases, child->database);
        pid_t pid;

        if (child->handle)
        {
            if (GetBackgroundWorkerPid(child->handle, &pid) != BGWH_STOPPED)
            {
                if (!allowed)
                    TerminateBackgroundWorker(child->handle);
                databases = list_delete_oid(databases, child->database);
                continue;
            }
            pfree(child->handle);
            child->handle = NULL;
            child->retry_at = TimestampTzPlusMilliseconds(now, 5000);
        }
        if (wants_worker)
        {
            databases = list_delete_oid(databases, child->database);
            if (now >= child->retry_at)
                start_child(child, i, child->database, now);
        }
        else
        {
            if (OidIsValid(child->database))
            {
                clear_database_state(i);
                *child = (PrismChildWorker) {0};
            }
            vacant = lappend_int(vacant, i);
        }
    }

    foreach(cell, databases)
    {
        Oid database = lfirst_oid(cell);
        int index;

        if (!vacant)
            break;
        if (!launchable_database(launchable, database))
            continue;
        index = linitial_int(vacant);
        vacant = list_delete_first(vacant);
        start_child(&children[index], index, database, now);
    }
}

static void
stop_child_workers(int code, Datum arg)
{
    PrismChildWorker *children = (PrismChildWorker *) DatumGetPointer(arg);

    for (int i = 0; i < prism_state_count; i++)
        if (children[i].handle)
            TerminateBackgroundWorker(children[i].handle);
    if (prism_automatic_databases())
        for (int i = 0; i < prism_state_count; i++)
            if (children[i].handle)
                WaitForBackgroundWorkerShutdown(children[i].handle);
}

void
prism_launcher_main(Datum arg)
{
    PrismChildWorker *children;

    pqsignal(SIGTERM, die);
    BackgroundWorkerUnblockSignals();
    BackgroundWorkerInitializeConnection(NULL, NULL, 0);
    if (prism_automatic_databases())
        for (int i = 0; i < prism_state_count; i++)
            clear_database_state(i);
    children = MemoryContextAllocZero(TopMemoryContext, prism_state_count * sizeof(*children));
    before_shmem_exit(stop_child_workers, PointerGetDatum(children));

    for (;;)
    {
        TimestampTz now = GetCurrentTimestamp();
        List *launchable;

        ResetLatch(MyLatch);
        CHECK_FOR_INTERRUPTS();
        StartTransactionCommand();
        /* The launcher has no database connection. Read only shared catalog heaps. */
        launchable = launchable_databases();
        if (prism_automatic_databases())
            launch_registered_databases(children, launchable, now);
        for (int i = 0; i < prism_database_count; i++)
        {
            PrismChildWorker *child = &children[i];
            Oid database = launchable_database_oid(launchable, prism_database_names[i]);
            pid_t pid;

            if (child->handle)
            {
                if (GetBackgroundWorkerPid(child->handle, &pid) != BGWH_STOPPED)
                {
                    if (child->database != database)
                        TerminateBackgroundWorker(child->handle);
                    continue;
                }
                pfree(child->handle);
                child->handle = NULL;
                child->retry_at = TimestampTzPlusMilliseconds(now, 5000);
            }
            if (OidIsValid(database) && (database != child->database || now >= child->retry_at))
                start_child(child, i, database, now);
        }
        CommitTransactionCommand();
        WaitLatch(MyLatch, WL_LATCH_SET | WL_TIMEOUT | WL_EXIT_ON_PM_DEATH, 1000, PG_WAIT_EXTENSION);
    }
}

void
_PG_init(void)
{
    static char bundled_extensions[MAXPGPATH + sizeof("/extension/pg_prism")];
    static char default_directory[MAXPGPATH + sizeof(".pg_prism")];
    BackgroundWorker worker = {0};
    char sharedir[MAXPGPATH];

    if (!process_shared_preload_libraries_in_progress)
        return;

    get_share_path(my_exec_path, sharedir);
    snprintf(bundled_extensions, sizeof(bundled_extensions), "%s/extension/pg_prism", sharedir);
    snprintf(default_directory, sizeof(default_directory), "%s.pg_prism", DataDir);
    DefineCustomStringVariable("prism.database", "Database served by the Prism worker.",
                               NULL, &prism_database, "", PGC_POSTMASTER, 0, NULL, NULL, NULL);
    DefineCustomStringVariable("prism.databases", "Comma-separated databases served by Prism.",
                               NULL, &prism_databases, "", PGC_POSTMASTER, 0, NULL, NULL, NULL);
    DefineCustomStringVariable("prism.directory", "Directory for node-local mirror files.",
                               NULL, &prism_directory, default_directory, PGC_POSTMASTER, 0, NULL, NULL, NULL);
    prism_directory_is_default = strcmp(prism_directory, default_directory) == 0;
    DefineCustomStringVariable("prism.extension_directory", "Directory containing DuckDB extensions.",
                               NULL, &prism_extension_directory, bundled_extensions,
                               PGC_POSTMASTER, 0, NULL, NULL, NULL);
    DefineCustomIntVariable("prism.quack_port", "Base loopback TCP port for a fixed database list, or 0 for automatic allocation.",
                            NULL, &prism_quack_port, 0, 0, 65535, PGC_POSTMASTER, 0, NULL, NULL, NULL);
    DefineCustomIntVariable("prism.duckdb_threads", "DuckDB thread count per mirror worker, or 0 for DuckDB's default.",
                            NULL, &prism_duckdb_threads, 0, 0, PG_INT32_MAX, PGC_SIGHUP, 0, NULL, NULL, NULL);
    DefineCustomIntVariable("prism.percentile_memory", "Maximum additional memory for exact percentile states per mirror worker.",
                            NULL, &prism_percentile_memory_mb, 256, 1, PG_INT32_MAX, PGC_SIGHUP,
                            GUC_UNIT_MB, NULL, NULL, NULL);
    DefineCustomIntVariable("prism.poll_ms", "Delay while waiting for configuration or WAL.",
                            NULL, &prism_poll_ms, 100, 10, 10000, PGC_POSTMASTER, GUC_UNIT_MS, NULL, NULL, NULL);
    DefineCustomIntVariable("prism.batch_rows", "Distinct pending keys that trigger a CDC flush.",
                            NULL, &prism_batch_rows, 10000, 1, 1000000, PGC_POSTMASTER, 0, NULL, NULL, NULL);
    DefineCustomIntVariable("prism.flush_ms", "Maximum accumulation time after buffering the first committed change.",
                            NULL, &prism_flush_ms, 20, 0, 10000, PGC_POSTMASTER, GUC_UNIT_MS, NULL, NULL, NULL);
    DefineCustomBoolVariable("prism.flush_at_wal_end", "Flush pending changes when decoding reaches the current end of WAL.",
                             NULL, &prism_flush_at_wal_end, true, PGC_POSTMASTER, 0, NULL, NULL, NULL);
    DefineCustomIntVariable("prism.max_slot_wal_keep_size", "Pause Prism and drop its slot if retained WAL exceeds this size.",
                            NULL, &prism_max_slot_wal_keep_size_mb, 10240, -1, PG_INT32_MAX, PGC_SIGHUP,
                            GUC_UNIT_MB, NULL, NULL, NULL);
    prism_route_init();
    register_label_provider("pg_prism", check_database_label);
    previous_object_access = object_access_hook;
    object_access_hook = prism_object_access;
    MarkGUCPrefixReserved("prism");
    read_database_config();
    prism_state_count = prism_automatic_databases() ? Max(0, max_worker_processes - 1) : prism_database_count;
    *find_rendezvous_variable("pg_prism_database_is_configured") = (void *) prism_database_is_configured;
#if PG_VERSION_NUM >= 190000
    RegisterShmemCallbacks(&prism_shmem_callbacks);
#else
    previous_shmem_request = shmem_request_hook;
    shmem_request_hook = prism_shmem_request;
    previous_shmem_startup = shmem_startup_hook;
    shmem_startup_hook = prism_shmem_init;
#endif

    if (!prism_state_count)
        return;

    if (prism_multi_database || prism_automatic_databases())
    {
        strlcpy(worker.bgw_name, "pg_prism launcher", sizeof(worker.bgw_name));
        strlcpy(worker.bgw_type, "pg_prism launcher", sizeof(worker.bgw_type));
        strlcpy(worker.bgw_library_name, "pg_prism", sizeof(worker.bgw_library_name));
        strlcpy(worker.bgw_function_name, "prism_launcher_main", sizeof(worker.bgw_function_name));
        worker.bgw_flags = BGWORKER_SHMEM_ACCESS | BGWORKER_BACKEND_DATABASE_CONNECTION;
        worker.bgw_start_time = BgWorkerStart_ConsistentState;
        worker.bgw_restart_time = 5;
    }
    else
        configure_worker(&worker, 0, InvalidOid);
    RegisterBackgroundWorker(&worker);
}

int
prism_source_position(const PrismSource *sources, int count, Oid oid)
{
    int first = 0;

    while (first < count)
    {
        int middle = first + (count - first) / 2;

        if (sources[middle].oid < oid)
            first = middle + 1;
        else
            count = middle;
    }
    return first;
}

static dsa_area *
prism_state_area(void)
{
    if (!prism_shared_area)
    {
        bool found;

#if PG_VERSION_NUM >= 190000
        prism_shared_area = GetNamedDSA("pg_prism mirror state", &found);
#else
        MemoryContext previous = MemoryContextSwitchTo(TopMemoryContext);
        dsa_handle *handle = GetNamedDSMSegment("pg_prism mirror state", sizeof(dsa_handle),
                                               initialize_area_handle, &found);

        prism_shared_area = dsa_attach(*handle);
        dsa_pin_mapping(prism_shared_area);
        MemoryContextSwitchTo(previous);
#endif
    }
    return prism_shared_area;
}

/* The owner of the state lock may replace either shared array. Readers
 * copy what they need before releasing the lock. */
static void *
reserve_shared_array(dsa_pointer *address, Size *capacity, Size size, Size live, Size needed)
{
    dsa_area *area = prism_state_area();

    if (needed > *capacity)
    {
        Size new_capacity = Max(needed, Max(16, *capacity * 2));
        dsa_pointer allocated = dsa_allocate(area, mul_size(new_capacity, size));

        if (live)
            memcpy(dsa_get_address(area, allocated), dsa_get_address(area, *address), live * size);
        if (DsaPointerIsValid(*address))
            dsa_free(area, *address);
        *address = allocated;
        *capacity = new_capacity;
    }
    return dsa_get_address(area, *address);
}

void
prism_publish(PrismPhase phase, const PrismSource *sources, int count,
              const PrismProgress *progress, const PrismReadCredentials *credentials)
{
    PrismStatus status = {
        .database = MyDatabaseId,
        .phase = phase,
        .progress = *progress,
        .pid = MyProcPid,
        .count = count,
        .single_source = count == 1 ? sources[0].oid : InvalidOid,
    };

    if (credentials)
        status.credentials = *credentials;
    LWLockAcquire(&prism_shared->mutex, LW_EXCLUSIVE);
    if (count)
    {
        PrismSource *destination = reserve_shared_array(&prism_shared->sources, &prism_shared->source_capacity,
                                                       sizeof(*sources), 0, count);

        memcpy(destination, sources, count * sizeof(*sources));
    }
    prism_shared->status = status;
    LWLockRelease(&prism_shared->mutex);
}

void
prism_report_worker_error(const char *message)
{
    char detail[sizeof(prism_shared->last_worker_error)] = {0};

    memcpy(detail, message, pg_mbcliplen(message, strlen(message), sizeof(detail) - 1));
    LWLockAcquire(&prism_shared->mutex, LW_EXCLUSIVE);
    memcpy(prism_shared->last_worker_error, detail, sizeof(detail));
    LWLockRelease(&prism_shared->mutex);
}

bool
prism_resume_requested(void)
{
    bool requested;

    LWLockAcquire(&prism_shared->mutex, LW_SHARED);
    requested = prism_shared->resume_requested;
    LWLockRelease(&prism_shared->mutex);
    return requested;
}

void
prism_finish_resume_request(void)
{
    LWLockAcquire(&prism_shared->mutex, LW_EXCLUSIVE);
    prism_shared->resume_requested = false;
    if (prism_shared->status.phase == PRISM_PAUSED)
        prism_shared->status.phase = PRISM_BUILDING;
    LWLockRelease(&prism_shared->mutex);
}

static Oid *
rebuild_sources_locked(void)
{
    return prism_shared->rebuild_count ?
        dsa_get_address(prism_state_area(), prism_shared->rebuild_sources) : NULL;
}

static int
rebuild_index_locked(Oid oid)
{
    const Oid *sources = rebuild_sources_locked();
    int index = 0;

    while (index < prism_shared->rebuild_count && sources[index] != oid)
        index++;
    return index;
}

Oid *
prism_local_rebuilds(int *count)
{
    Oid *sources = NULL;

    LWLockAcquire(&prism_shared->mutex, LW_SHARED);
    *count = prism_shared->rebuild_count;
    if (*count)
    {
        sources = palloc_array(Oid, *count);
        memcpy(sources, rebuild_sources_locked(), *count * sizeof(*sources));
    }
    LWLockRelease(&prism_shared->mutex);
    return sources;
}

void
prism_finish_local_rebuild(Oid source)
{
    int index;

    LWLockAcquire(&prism_shared->mutex, LW_EXCLUSIVE);
    index = rebuild_index_locked(source);
    if (index < prism_shared->rebuild_count)
    {
        Oid *sources = rebuild_sources_locked();

        sources[index] = sources[--prism_shared->rebuild_count];
    }
    LWLockRelease(&prism_shared->mutex);
}

static PrismStatus
prism_local_status(void)
{
    PrismStatus status = {0};

    if (prism_has_database_state())
    {
        LWLockAcquire(&prism_shared->mutex, LW_SHARED);
        if (prism_shared->status.database == MyDatabaseId)
            status = prism_shared->status;
        LWLockRelease(&prism_shared->mutex);
    }
    return status;
}

static const PrismSource *
find_status_source_locked(Oid oid)
{
    const PrismStatus *status = &prism_shared->status;
    const PrismSource *sources;
    int index;

    if (!OidIsValid(oid) || status->count == 0)
        return NULL;
    sources = dsa_get_address(prism_state_area(), prism_shared->sources);
    index = prism_source_position(sources, status->count, oid);
    return index < status->count && sources[index].oid == oid ? &sources[index] : NULL;
}

static PrismStatus
snapshot_source(Oid *oid, PrismSource *source, bool choose_single, bool *pending)
{
    PrismStatus status = {0};

    *source = (PrismSource) {0};
    if (pending)
        *pending = false;
    if (prism_has_database_state())
    {
        LWLockAcquire(&prism_shared->mutex, LW_SHARED);
        if (prism_shared->status.database == MyDatabaseId)
        {
            const PrismSource *shared_source;

            status = prism_shared->status;
            if (choose_single)
                *oid = status.single_source;
            shared_source = find_status_source_locked(*oid);
            if (shared_source)
                *source = *shared_source;
            if (pending && OidIsValid(*oid))
                *pending = rebuild_index_locked(*oid) < prism_shared->rebuild_count;
        }
        LWLockRelease(&prism_shared->mutex);
    }
    return status;
}

static bool
snapshot_sources(const List *plans, PrismStatus *status, PrismSource *records)
{
    bool found = false;
    ListCell *lc;

    *status = (PrismStatus) {0};
    if (!prism_has_database_state())
        return false;

    LWLockAcquire(&prism_shared->mutex, LW_SHARED);
    if (prism_shared->status.database == MyDatabaseId)
    {
        *status = prism_shared->status;
        found = true;
        foreach(lc, plans)
        {
            const List *plan = lfirst(lc);
            const PrismSource *source = find_status_source_locked((Oid) intVal(linitial(plan)));

            if (!source)
            {
                found = false;
                break;
            }
            if (records)
                *records++ = *source;
        }
    }
    LWLockRelease(&prism_shared->mutex);
    return found;
}

bool
prism_sources_known(const List *sources)
{
    PrismStatus status;

    return snapshot_sources(sources, &status, NULL);
}

Oid *
prism_storage_sources(PrismReadCredentials *credentials, int *count)
{
    Oid *oids = NULL;
    bool in_recovery = RecoveryInProgress();
    const PrismStatus *status;

    *count = 0;
    if (!prism_has_database_state())
        return NULL;

    LWLockAcquire(&prism_shared->mutex, LW_SHARED);
    status = &prism_shared->status;
    if (status->database == MyDatabaseId && status->phase == PRISM_READY &&
        status->progress.in_recovery == in_recovery && status->count > 0)
    {
        const PrismSource *sources = dsa_get_address(prism_state_area(), prism_shared->sources);

        *credentials = status->credentials;
        oids = palloc_array(Oid, status->count);
        for (int i = 0; i < status->count; i++)
            if (sources[i].snapshot_complete && !sources[i].rebuilding && !sources[i].invalid)
                oids[(*count)++] = sources[i].oid;
    }
    LWLockRelease(&prism_shared->mutex);
    return oids;
}

static const char *
check_read_sources(const List *plans, const PrismSource *records)
{
    ListCell *lc;

    foreach(lc, plans)
    {
        const List *source_plan = lfirst(lc);
        const PrismSource *source = records++;
        Oid oid = source->oid;
        uint64 expected = strtoull(strVal(lsecond(source_plan)), NULL, 10);
        Relation relation;
        PrismSchema *schema;
        bool matches;

        if (source->schema_hash != expected || source->rebuilding ||
            source->invalid || !source->snapshot_complete)
            return "a source mirror is unavailable or still catching up";
        relation = try_table_open(oid, AccessShareLock);
        if (!relation)
            return "a source relation no longer exists";
        matches = false;
        if (RelFileLocatorEquals(source->locator, relation->rd_locator) &&
            prism_describe_source(relation, &schema) == NULL)
        {
            matches = prism_schema_hash(schema) == expected;
            pfree(schema);
        }
        table_close(relation, NoLock);
        if (!matches)
            return "a source relation definition has changed";
    }
    return NULL;
}

const char *
prism_read_credentials(const List *sources, int max_lag_bytes, XLogRecPtr min_lsn,
                       PrismReadCredentials *credentials)
{
    PrismStatus status;
    PrismSource *records = palloc_array(PrismSource, list_length(sources));
    bool found = snapshot_sources(sources, &status, records);
    bool in_recovery = RecoveryInProgress();
    const char *reason = NULL;

    if (status.phase != PRISM_READY || in_recovery != status.progress.in_recovery ||
        XLogRecPtrIsInvalid(status.progress.applied_lsn))
        reason = "the mirror worker is not ready";
    else if (status.progress.applied_lsn < min_lsn)
        reason = "the mirror has not reached prism.min_lsn";
    else if (max_lag_bytes >= 0)
    {
        XLogRecPtr current_lsn = in_recovery ? GetXLogReplayRecPtr(NULL) : GetFlushRecPtr(NULL);

        if (current_lsn > status.progress.applied_lsn &&
            current_lsn - status.progress.applied_lsn > (uint64) max_lag_bytes)
            reason = "the mirror exceeds prism.max_lag_bytes";
    }
    if (!reason)
        reason = found ? check_read_sources(sources, records) : "a source mirror is unavailable or still catching up";
    pfree(records);
    if (!reason)
        *credentials = status.credentials;
    return reason;
}

Datum
prism_wait_until_applied(PG_FUNCTION_ARGS)
{
    XLogRecPtr target = PG_GETARG_LSN(0);
    int32 timeout_ms = PG_GETARG_INT32(1);
    instr_time started;

    if (XLogRecPtrIsInvalid(target) || timeout_ms < 0)
        ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                        errmsg("pg_prism requires a valid WAL position and a nonnegative timeout")));

    INSTR_TIME_SET_CURRENT(started);
    for (;;)
    {
        PrismStatus status = prism_local_status();
        instr_time elapsed;
        double remaining;

        CHECK_FOR_INTERRUPTS();
        if (status.phase == PRISM_READY && status.progress.in_recovery == RecoveryInProgress() &&
            status.progress.applied_lsn >= target)
            PG_RETURN_BOOL(true);
        if (status.phase == PRISM_STOPPED || status.phase == PRISM_PAUSED || status.phase == PRISM_INVALID)
            PG_RETURN_BOOL(false);
        INSTR_TIME_SET_CURRENT(elapsed);
        INSTR_TIME_SUBTRACT(elapsed, started);
        remaining = timeout_ms - INSTR_TIME_GET_MILLISEC(elapsed);
        if (remaining <= 0)
            PG_RETURN_BOOL(false);
        WaitLatch(MyLatch, WL_LATCH_SET | WL_TIMEOUT | WL_EXIT_ON_PM_DEATH,
                  Min(10L, Max(1L, (long) remaining)), PG_WAIT_EXTENSION);
        ResetLatch(MyLatch);
    }
}

static bool
supported_column(Form_pg_attribute column)
{
    switch (column->atttypid)
    {
        case BOOLOID:
        case INT2OID:
        case INT4OID:
        case INT8OID:
        case FLOAT4OID:
        case FLOAT8OID:
        case TEXTOID:
        case VARCHAROID:
        case DATEOID:
        case TIMESTAMPOID:
        case TIMESTAMPTZOID:
        case UUIDOID:
            return true;
        case NUMERICOID:
            if (column->atttypmod >= VARHDRSZ)
            {
                int typmod = column->atttypmod - VARHDRSZ;
                int precision = (typmod >> 16) & 0xffff;
                int scale = ((typmod & 0x7ff) ^ 1024) - 1024;

                return precision <= 38 && scale >= 0 && scale <= precision;
            }
            return false;
        default:
            return false;
    }
}

static int
compare_column_names(const void *left, const void *right)
{
    return pg_strcasecmp(*(const char *const *) left, *(const char *const *) right);
}

static bool
column_names_distinct(const PrismSchema *schema)
{
    const char **names = palloc_array(const char *, schema->count);
    bool distinct = true;

    for (int i = 0; i < schema->count; i++)
        names[i] = schema->columns[i].name;
    qsort(names, schema->count, sizeof(*names), compare_column_names);
    for (int i = 1; i < schema->count; i++)
        if (pg_strcasecmp(names[i - 1], names[i]) == 0)
        {
            distinct = false;
            break;
        }
    pfree(names);
    return distinct;
}

static const char *
describe_columns(TupleDesc desc, const AttrNumber *keys, PrismSchema *schema)
{
    for (int i = 0; i < schema->key_count; i++)
        schema->key_indexes[i] = -1;

    for (int i = 0; i < desc->natts; i++)
    {
        Form_pg_attribute attribute = TupleDescAttr(desc, i);
        PrismColumn *column;
        bool is_varlena;

        if (attribute->attisdropped)
            continue;
        if (attribute->attgenerated || !supported_column(attribute))
            return "pg_prism source has an unsupported column type or generated column";

        for (int j = 0; j < schema->key_count; j++)
        {
            if (attribute->attnum != keys[j])
                continue;
            if (attribute->atttypid != INT2OID && attribute->atttypid != INT4OID &&
                attribute->atttypid != INT8OID && attribute->atttypid != UUIDOID &&
                attribute->atttypid != TEXTOID && attribute->atttypid != VARCHAROID)
                return "pg_prism primary key columns must be integers, UUIDs, text or varchar";
            if (OidIsValid(attribute->attcollation) &&
                !get_collation_isdeterministic(attribute->attcollation))
                return "pg_prism requires deterministic collations for primary key columns";
            schema->key_indexes[j] = schema->count;
        }

        column = &schema->columns[schema->count++];
        strlcpy(column->name, NameStr(attribute->attname), sizeof(column->name));
        column->attnum = attribute->attnum;
        column->type = attribute->atttypid;
        getTypeOutputInfo(column->type, &column->output, &is_varlena);
        column->typmod = attribute->atttypmod;
        column->not_null = attribute->attnotnull;

        if (strcmp(column->name, "amount") == 0)
            schema->sum_amount = column->type == INT2OID || column->type == INT4OID ||
                column->type == INT8OID || column->type == NUMERICOID;
    }
    for (int i = 0; i < schema->key_count; i++)
        if (schema->key_indexes[i] < 0)
            return "pg_prism primary key contains an unsupported attribute";
    /* DuckDB identifiers are case-insensitive, even when quoted. */
    if (!column_names_distinct(schema))
        return "pg_prism source has column names that collide in DuckDB";
    return NULL;
}

const char *
prism_describe_source(Relation relation, PrismSchema **result)
{
    TupleDesc desc = RelationGetDescr(relation);
    Oid index_oid;
    HeapTuple index_tuple;
    Form_pg_index index;
    AttrNumber keys[INDEX_MAX_KEYS];
    int key_count = 0;
    PrismSchema *schema;
    const char *error;

    *result = NULL;
    if (relation->rd_rel->relkind != RELKIND_RELATION ||
        relation->rd_rel->relam != HEAP_TABLE_AM_OID ||
        relation->rd_rel->relpersistence != RELPERSISTENCE_PERMANENT ||
        relation->rd_rel->relispartition || relation->rd_rel->relhassubclass ||
        relation->rd_rel->relrowsecurity ||
        relation->rd_rel->relreplident != REPLICA_IDENTITY_DEFAULT ||
        IsCatalogRelation(relation))
        return "pg_prism requires a standalone permanent heap table with default replica identity and no RLS";

    index_oid = RelationGetPrimaryKeyIndex(relation, false);
    if (!OidIsValid(index_oid))
        return "pg_prism requires a primary key";

    index_tuple = SearchSysCache1(INDEXRELID, ObjectIdGetDatum(index_oid));
    if (!HeapTupleIsValid(index_tuple))
        elog(ERROR, "cache lookup failed for index %u", index_oid);
    index = (Form_pg_index) GETSTRUCT(index_tuple);
    if (index->indisvalid && index->indimmediate &&
        index->indnkeyatts > 0 && index->indnkeyatts <= INDEX_MAX_KEYS)
    {
        key_count = index->indnkeyatts;
        memcpy(keys, index->indkey.values, key_count * sizeof(*keys));
    }
    ReleaseSysCache(index_tuple);
    if (!key_count)
        return "pg_prism requires a valid non-deferrable primary key";
    schema = palloc0(PrismSchemaSize(desc->natts));
    schema->key_count = key_count;
    error = describe_columns(desc, keys, schema);
    if (error)
        pfree(schema);
    else
        *result = schema;
    return error;
}

const char *
prism_source_error(Relation relation)
{
    PrismSchema *schema;
    const char *error = prism_describe_source(relation, &schema);

    if (schema)
        pfree(schema);
    return error;
}

uint64
prism_schema_hash(const PrismSchema *schema)
{
    /* Preserve fingerprints stored in the existing durable mirror manifests. */
    enum { LEGACY_COLUMNS = 64 };
    struct
    {
        int count;
        int key_count;
        int key_indexes[LEGACY_COLUMNS];
        bool sum_amount;
        PrismColumn columns[LEGACY_COLUMNS];
    } legacy;

    if (schema->count > LEGACY_COLUMNS || schema->key_count > LEGACY_COLUMNS)
        return hash_bytes_extended((const unsigned char *) schema, PrismSchemaSize(schema->count), 0);

    memset(&legacy, 0, sizeof(legacy));
    legacy.count = schema->count;
    legacy.key_count = schema->key_count;
    memcpy(legacy.key_indexes, schema->key_indexes, schema->key_count * sizeof(*schema->key_indexes));
    legacy.sum_amount = schema->sum_amount;
    memcpy(legacy.columns, schema->columns, schema->count * sizeof(*schema->columns));
    return hash_bytes_extended((const unsigned char *) &legacy, sizeof(legacy), 0);
}

void
prism_validate_source(Relation relation)
{
    const char *error = prism_source_error(relation);

    if (error)
        ereport(ERROR, (errmsg_internal("%s", error)));
}

Datum
prism_create_mirror(PG_FUNCTION_ARGS)
{
    Oid source = PG_GETARG_OID(0);
    Relation relation;
    Oid argtypes[] = {OIDOID};
    Datum values[] = {ObjectIdGetDatum(source)};

    if (!superuser())
        ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                        errmsg("pg_prism mirror administration requires a superuser")));
    if (!prism_database_states)
        ereport(ERROR, (errmsg("pg_prism has no shared worker state"),
                        errhint("Preload pg_prism and allow at least two background worker processes for automatic activation.")));
    if (!prism_database_is_configured())
        ereport(ERROR, (errmsg("this database is not configured for pg_prism")));
#if PG_VERSION_NUM >= 190000
    CheckSlotRequirements(false);
#else
    CheckSlotRequirements();
    if (wal_level < WAL_LEVEL_LOGICAL)
        ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                        errmsg("pg_prism requires wal_level = logical on PostgreSQL 18"),
                        errhint("Set wal_level = logical in postgresql.conf and restart PostgreSQL.")));
#endif

    relation = table_open(source, AccessShareLock);
    prism_validate_source(relation);
    table_close(relation, NoLock);

    if (SPI_connect() != SPI_OK_CONNECT ||
        SPI_execute_with_args("INSERT INTO prism.mirrors(source_oid) VALUES ($1::regclass)",
                              1, argtypes, values, NULL, false, 0) != SPI_OK_INSERT)
        elog(ERROR, "could not register pg_prism mirror");
    SPI_finish();
    PG_RETURN_OID(source);
}

Datum
prism_request_resume(PG_FUNCTION_ARGS)
{
    bool accepted = false;

    if (!superuser())
        ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                        errmsg("pg_prism mirror administration requires a superuser")));

    if (prism_has_database_state())
    {
        LWLockAcquire(&prism_shared->mutex, LW_EXCLUSIVE);
        accepted = prism_shared->status.database == MyDatabaseId &&
            prism_shared->status.phase == PRISM_PAUSED;
        if (accepted)
            prism_shared->resume_requested = true;
        LWLockRelease(&prism_shared->mutex);
    }
    if (!accepted)
        ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                        errmsg("pg_prism is not paused in this database")));
    PG_RETURN_VOID();
}

Datum
prism_request_rebuild(PG_FUNCTION_ARGS)
{
    Oid oid = PG_GETARG_OID(0);
    Oid types[] = {OIDOID};
    Datum values[] = {ObjectIdGetDatum(oid)};
    bool registered;
    bool running = false;
    Relation relation;

    if (!superuser())
        ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                        errmsg("pg_prism mirror administration requires a superuser")));
    relation = table_open(oid, AccessShareLock);
    prism_validate_source(relation);
    table_close(relation, NoLock);

    if (SPI_connect() != SPI_OK_CONNECT ||
        SPI_execute_with_args("SELECT 1 FROM prism.mirrors WHERE source_oid = $1::regclass",
                              1, types, values, NULL, true, 1) != SPI_OK_SELECT)
        elog(ERROR, "could not read pg_prism mirror registration");
    registered = SPI_processed == 1;
    SPI_finish();
    if (!registered)
        ereport(ERROR, (errcode(ERRCODE_UNDEFINED_OBJECT),
                        errmsg("relation %u is not registered with pg_prism", oid)));

    if (prism_has_database_state())
    {
        LWLockAcquire(&prism_shared->mutex, LW_EXCLUSIVE);
        running = prism_shared->status.database == MyDatabaseId &&
            (prism_shared->status.phase == PRISM_READY || prism_shared->status.phase == PRISM_CATCHING_UP);
        if (running && rebuild_index_locked(oid) == prism_shared->rebuild_count)
        {
            int count = prism_shared->rebuild_count;
            Oid *sources = reserve_shared_array(&prism_shared->rebuild_sources, &prism_shared->rebuild_capacity,
                                               sizeof(Oid), count, (Size) count + 1);

            sources[prism_shared->rebuild_count++] = oid;
        }
        LWLockRelease(&prism_shared->mutex);
    }
    if (!running)
        ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                        errmsg("pg_prism needs an active mirror worker to rebuild one table")));
    PG_RETURN_VOID();
}

static const char *
status_reason(PrismPhase phase)
{
    switch (phase)
    {
        case PRISM_STOPPED: return "worker_not_running";
        case PRISM_WAITING: return "awaiting_registration";
        case PRISM_BUILDING: return "snapshot_in_progress";
        case PRISM_CATCHING_UP: return "waiting_for_wal";
        case PRISM_READY: return NULL;
        case PRISM_INVALID: return "mirror_unavailable";
        case PRISM_PAUSED: return "wal_limit_exceeded";
    }
    return NULL;
}

static Datum
make_status(FunctionCallInfo fcinfo, Oid oid, bool choose_single)
{
    PrismSource record;
    bool pending;
    PrismStatus status = snapshot_source(&oid, &record, choose_single, &pending);
    const PrismProgress *progress = &status.progress;
    const PrismSource *source = OidIsValid(record.oid) ? &record : NULL;
    PrismPhase phase = status.phase;
    TupleDesc desc;
    Datum values[15] = {0};
    bool nulls[15] = {0};

    if (get_call_result_type(fcinfo, NULL, &desc) != TYPEFUNC_COMPOSITE)
        elog(ERROR, "pg_prism status requires a record result");
    if (phase == PRISM_READY && OidIsValid(oid) && (!source || source->invalid))
        phase = PRISM_INVALID;
    if (phase == PRISM_READY && source && source->rebuilding)
        phase = source->snapshot_complete ? PRISM_CATCHING_UP : PRISM_BUILDING;
    values[0] = ObjectIdGetDatum(oid);
    values[1] = CStringGetTextDatum(phases[phase]);
    values[2] = LSNGetDatum(progress->applied_lsn);
    values[3] = Int32GetDatum(status.pid);
    nulls[0] = !OidIsValid(oid);
    nulls[1] = false;
    nulls[2] = XLogRecPtrIsInvalid(progress->applied_lsn) || phase == PRISM_INVALID;
    nulls[3] = status.pid == 0 || phase == PRISM_STOPPED || phase == PRISM_INVALID;

    if (desc->natts >= 13)
    {
        uint64 lag = progress->target_lsn > progress->applied_lsn ?
            progress->target_lsn - progress->applied_lsn : 0;

        if (source)
        {
            values[4] = Int64GetDatum(source->snapshot_rows);
            values[5] = Float8GetDatum(source->snapshot_rows_estimate);
            values[6] = BoolGetDatum(source->snapshot_complete);
        }
        nulls[4] = nulls[6] = !source;
        nulls[5] = !source || source->snapshot_rows_estimate < 0;
        values[7] = CStringGetTextDatum(phase == PRISM_READY ?
                                       (lag == 0 ? "caught_up" : "applying") : phases[phase]);
        values[8] = LSNGetDatum(progress->decoded_lsn);
        values[9] = LSNGetDatum(progress->target_lsn);
        values[10] = Int64GetDatum(Min(lag, (uint64) PG_INT64_MAX));
        values[11] = Int64GetDatum(progress->rebuild_generation);
        values[12] = CStringGetTextDatum(progress->in_recovery ? "standby" : "primary");
        nulls[8] = XLogRecPtrIsInvalid(progress->decoded_lsn) || phase == PRISM_INVALID;
        nulls[9] = XLogRecPtrIsInvalid(progress->target_lsn);
        nulls[10] = nulls[2] || nulls[9];
        nulls[11] = nulls[12] = status.pid == 0;
    }
    if (desc->natts == lengthof(values))
    {
        const char *reason = status_reason(phase);

        if (phase == PRISM_INVALID && OidIsValid(oid))
        {
            if (!SearchSysCacheExists1(RELOID, ObjectIdGetDatum(oid)))
                reason = "source_dropped";
            else if (source && source->invalid)
                reason = "source_data_not_representable";
        }
        if (reason)
            values[13] = CStringGetTextDatum(reason);
        nulls[13] = reason == NULL;
        values[14] = BoolGetDatum(pending);
    }
    PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(desc, values, nulls)));
}

Datum
prism_worker_status(PG_FUNCTION_ARGS)
{
    return make_status(fcinfo, InvalidOid, true);
}

Datum
prism_table_status(PG_FUNCTION_ARGS)
{
    return make_status(fcinfo, PG_GETARG_OID(0), false);
}

Datum
prism_mirror_progress(PG_FUNCTION_ARGS)
{
    Oid oid = PG_ARGISNULL(0) ? InvalidOid : PG_GETARG_OID(0);

    return make_status(fcinfo, oid, false);
}

Datum
prism_node_progress(PG_FUNCTION_ARGS)
{
    PrismStatus status = prism_local_status();
    PrismProgress *progress = &status.progress;
    char last_error[sizeof(prism_shared->last_worker_error)] = {0};
    bool resume_pending = false;
    const char *reason = status_reason(status.phase);
    TupleDesc desc;
    Datum values[10] = {0};
    bool nulls[10] = {0};

    if (get_call_result_type(fcinfo, NULL, &desc) != TYPEFUNC_COMPOSITE)
        elog(ERROR, "pg_prism node status requires a record result");
    if (OidIsValid(status.database))
    {
        LWLockAcquire(&prism_shared->mutex, LW_SHARED);
        if (prism_shared->status.database == MyDatabaseId)
        {
            resume_pending = prism_shared->resume_requested;
            memcpy(last_error, prism_shared->last_worker_error, sizeof(last_error));
        }
        LWLockRelease(&prism_shared->mutex);
    }
    values[0] = CStringGetTextDatum(phases[status.phase]);
    if (reason)
        values[1] = CStringGetTextDatum(reason);
    nulls[1] = reason == NULL;
    values[2] = Int32GetDatum(status.pid);
    nulls[2] = status.pid == 0 || status.phase == PRISM_STOPPED || status.phase == PRISM_INVALID;
    values[3] = CStringGetTextDatum(progress->in_recovery ? "standby" : "primary");
    nulls[3] = status.pid == 0;
    values[4] = BoolGetDatum(progress->slot_acquired);
    values[5] = Int64GetDatum(Min(progress->retained_wal_bytes, (uint64) PG_INT64_MAX));
    nulls[5] = !progress->slot_acquired;
    if (prism_max_slot_wal_keep_size_mb >= 0)
        values[6] = Int64GetDatum((int64) prism_max_slot_wal_keep_size_mb * 1024 * 1024);
    else
        nulls[6] = true;
    values[7] = Int64GetDatum(Min(progress->paused_wal_bytes, (uint64) PG_INT64_MAX));
    nulls[7] = progress->paused_wal_bytes == 0;
    values[8] = BoolGetDatum(resume_pending);
    if (*last_error)
        values[9] = CStringGetTextDatum(last_error);
    nulls[9] = *last_error == '\0';
    PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(desc, values, nulls)));
}

static text *
make_reader_sql(Oid oid, bool aggregate, bool choose_single)
{
    PrismSource source;
    PrismStatus status;
    Relation relation;
    PrismSchema *schema;
    bool valid;
    char *query;
    char *sql;

    if (!superuser())
        ereport(ERROR, (errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
                        errmsg("the pg_prism test reader requires a superuser")));
    status = snapshot_source(&oid, &source, choose_single, NULL);
    if (choose_single && status.count > 1)
        ereport(ERROR, (errmsg("specify the pg_prism mirror source relation")));
    if (status.phase != PRISM_READY || !OidIsValid(source.oid) || source.rebuilding || source.invalid)
        ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                        errmsg("the pg_prism mirror is not ready")));

    relation = try_table_open(oid, AccessShareLock);
    valid = relation && RelFileLocatorEquals(source.locator, relation->rd_locator) &&
        prism_describe_source(relation, &schema) == NULL &&
        source.schema_hash == prism_schema_hash(schema);
    if (relation)
        table_close(relation, NoLock);
    if (!valid)
        ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                        errmsg("the pg_prism mirror is not ready"),
                        errdetail("The PostgreSQL source changed since the mirror was built.")));

    if (aggregate)
        query = psprintf(source.sum_amount ? PRISM_AGGREGATE_SQL : PRISM_COUNT_SQL, oid);
    else
    {
        StringInfoData scan;

        initStringInfo(&scan);
        appendStringInfo(&scan, "SELECT * FROM prism_mirror.r_%u ORDER BY ", oid);
        for (int i = 0; i < schema->key_count; i++)
            appendStringInfo(&scan, "%s%d", i ? ", " : "", schema->key_indexes[i] + 1);
        query = scan.data;
    }
    pfree(schema);
    sql = psprintf("SELECT * FROM quack_query('quack:127.0.0.1:%d', '%s', token='%s')",
                   status.credentials.port, query, status.credentials.token);
    return cstring_to_text(sql);
}

Datum
prism_reader_sql(PG_FUNCTION_ARGS)
{
    PG_RETURN_TEXT_P(make_reader_sql(InvalidOid, PG_GETARG_BOOL(0), true));
}

Datum
prism_table_reader_sql(PG_FUNCTION_ARGS)
{
    PG_RETURN_TEXT_P(make_reader_sql(PG_GETARG_OID(0), PG_GETARG_BOOL(1), false));
}
