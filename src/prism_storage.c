#include "postgres.h"

#include "commands/dbcommands.h"

#include <sys/stat.h>

#include "fmgr.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "storage/fd.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"
#include "utils/tuplestore.h"

#include "pg_prism.h"

PG_FUNCTION_INFO_V1(prism_file_storage);

typedef struct PrismFileUsage
{
    int64 bytes;
    int64 allocated;
} PrismFileUsage;

char *
prism_local_mirror_path(void)
{
    return psprintf("%s/prism_%u.duckdb", prism_directory, MyDatabaseId);
}

static void
add_file_usage(PrismFileUsage *usage, const char *path)
{
    struct stat info;

    if (stat(path, &info) < 0)
    {
        if (errno != ENOENT)
            ereport(ERROR, (errcode_for_file_access(),
                            errmsg("could not stat pg_prism file \"%s\": %m", path)));
        return;
    }
    if (S_ISREG(info.st_mode))
    {
        usage->bytes += info.st_size;
#ifndef WIN32
        usage->allocated += (int64) info.st_blocks * 512;
#endif
    }
}

static PrismFileUsage
temp_usage(const char *path)
{
    PrismFileUsage usage = {0};
    struct dirent *entry;
    DIR *dir = AllocateDir(path);

    if (!dir)
    {
        if (errno != ENOENT)
            ereport(ERROR, (errcode_for_file_access(),
                            errmsg("could not open pg_prism temporary directory \"%s\": %m", path)));
        return usage;
    }

    /* DuckDB keeps its spill files directly under the database's .tmp directory. */
    while ((entry = ReadDir(dir, path)) != NULL)
    {
        char *file;

        CHECK_FOR_INTERRUPTS();
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        file = psprintf("%s/%s", path, entry->d_name);
        add_file_usage(&usage, file);
        pfree(file);
    }
    FreeDir(dir);
    return usage;
}

Datum
prism_file_storage(PG_FUNCTION_ARGS)
{
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    PrismFileUsage main = {0};
    PrismFileUsage wal = {0};
    PrismFileUsage temp;
    char *database;
    char *path;
    Datum values[6] = {0};
    bool nulls[6] = {0};

    InitMaterializedSRF(fcinfo, 0);
    if (!prism_database_is_configured() || !is_absolute_path(prism_directory))
        PG_RETURN_NULL();
    database = get_database_name(MyDatabaseId);
    if (!database)
        PG_RETURN_NULL();

    path = prism_local_mirror_path();
    add_file_usage(&main, path);
    add_file_usage(&wal, psprintf("%s.wal", path));
    add_file_usage(&wal, psprintf("%s.wal.checkpoint", path));
    add_file_usage(&wal, psprintf("%s.wal.recovery", path));
    temp = temp_usage(psprintf("%s.tmp", path));

    values[0] = CStringGetTextDatum(database);
    values[1] = Int64GetDatum(main.bytes);
    values[2] = Int64GetDatum(wal.bytes);
    values[3] = Int64GetDatum(temp.bytes);
    values[4] = Int64GetDatum(main.bytes + wal.bytes + temp.bytes);
#ifdef WIN32
    nulls[5] = true;
#else
    values[5] = Int64GetDatum(main.allocated + wal.allocated + temp.allocated);
#endif
    tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
    PG_RETURN_NULL();
}
