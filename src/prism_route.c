#include "postgres.h"

#include <math.h>

#include "access/table.h"
#include "access/transam.h"
#include "access/xact.h"
#include "catalog/catalog.h"
#include "catalog/pg_collation.h"
#include "catalog/pg_database.h"
#include "catalog/pg_namespace_d.h"
#include "catalog/pg_proc_d.h"
#include "catalog/pg_type_d.h"
#include "common/int.h"
#include "commands/explain.h"
#include "commands/explain_format.h"
#include "commands/explain_state.h"
#include "common/hmac.h"
#include "executor/executor.h"
#include "fmgr.h"
#include "funcapi.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "nodes/extensible.h"
#include "nodes/makefuncs.h"
#include "nodes/miscnodes.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "optimizer/paths.h"
#include "optimizer/planner.h"
#include "parser/parse_agg.h"
#include "parser/parse_oper.h"
#include "parser/parsetree.h"
#include "parser/scansup.h"
#include "rewrite/rewriteManip.h"
#include "tcop/dest.h"
#include "tcop/pquery.h"
#include "utils/builtins.h"
#include "utils/array.h"
#include "utils/date.h"
#include "utils/datetime.h"
#include "utils/fmgroids.h"
#include "utils/datum.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/numeric.h"
#include "utils/memutils.h"
#include "utils/pg_locale.h"
#include "utils/pg_lsn.h"
#include "utils/plancache.h"
#include "utils/rel.h"
#include "utils/syscache.h"
#include "utils/timestamp.h"
#include "utils/tuplestore.h"

#include "pg_prism.h"
#include "prism_cost.h"
#include "prism_explain.h"

#define PRISM_SCAN_NAME "PrismMirrorScan"
#define PRISM_STORAGE_BATCH_SIZE 128

PG_FUNCTION_INFO_V1(prism_table_storage);

typedef struct PrismQuery
{
    List *sources;
    List *mirror_oids;
    List *names;
    List *numeric_outputs;
    List *numeric_averages;
    List *percentile_outputs;
    int relation_occurrences;
    bool deparse_at_execution;
} PrismQuery;

typedef struct PrismBindings
{
    ParamListInfo params;
    bool complete;
} PrismBindings;

/* Private ABI published by patches/pg_duckdb-prism-executor.patch. */
typedef struct PgDuckdbPrismExecutor
{
    bool (*allowed)(void);
    bool (*statement_allowed)(Query *);
    char *(*deparse)(Query *, List *, List *);
    void *(*start)(CustomScanState *, const char *);
    bool (*fetch)(void *, TupleTableSlot **);
    void (*finish)(void *);
} PgDuckdbPrismExecutor;

typedef struct PrismPlanningCandidate
{
    Query *parse;
    Query *remote_query;
    const PrismQuery *route;
    List *numeric_targets;
    const PgDuckdbPrismExecutor *api;
    bool path_costed;
} PrismPlanningCandidate;

typedef struct PrismRouteScan
{
    CustomScanState css;
    PlanState *heap;
    JunkFilter *heap_filter;
    MemoryContextCallback cleanup;
    const PgDuckdbPrismExecutor *api;
    const char *fallback_reason;
    const char *sql;
    TupleTableSlot *mirror_input;
    void *remote;
    Jsonb *duckdb_plan;
    bool profile_remote;
    bool duckdb_profiled;
    bool tried;
    bool mirror;
    bool returned_row;
} PrismRouteScan;

static bool prism_enabled;
static bool prism_icu_enabled;
static bool prism_require_mirror;
static bool prism_cost_based_routing;
static bool prism_cost_backend_warm;
static double prism_cost_pg_units_per_ms;
static double prism_cost_pg_index_heap_tuple_us;
static double prism_cost_warm_startup_ms;
static double prism_cost_cold_startup_ms;
static int prism_max_lag_bytes;
static char *prism_min_lsn_setting;
static XLogRecPtr prism_min_lsn;
static planner_hook_type previous_planner;
static create_upper_paths_hook_type previous_upper_paths;
static set_rel_pathlist_hook_type previous_rel_paths;
static PrismPlanningCandidate *planning_candidate;
static bool allow_hybrid_paths;
static ExecutorStart_hook_type previous_start;
static ExecutorRun_hook_type previous_run;
static unsigned int executor_depth;
static bool can_start_route;
static bool profile_route;
static void **executor_rendezvous;

static Node *create_route_state(CustomScan *scan);

static const CustomScanMethods route_methods = {
    .CustomName = PRISM_SCAN_NAME,
    .CreateCustomScanState = create_route_state,
};

void
prism_hex_encode(char *out, const uint8 *data, size_t size)
{
    static const char hex[] = "0123456789abcdef";

    for (size_t i = 0; i < size; i++)
    {
        *out++ = hex[data[i] >> 4];
        *out++ = hex[data[i] & 15];
    }
    *out = '\0';
}

static bool
integer_type(Oid type)
{
    return type == INT2OID || type == INT4OID || type == INT8OID;
}

static bool
text_type(Oid type)
{
    return type == TEXTOID || type == VARCHAROID;
}

static bool
value_type(Oid type)
{
    return integer_type(type) || text_type(type) || type == BOOLOID ||
        type == NUMERICOID || type == UUIDOID || type == DATEOID ||
        type == TIMESTAMPOID || type == TIMESTAMPTZOID;
}

static bool
compatible_collation(Oid coll, bool order)
{
    return OidIsValid(coll) &&
        (order ? pg_newlocale_from_collation(coll)->collate_is_c :
         get_collation_isdeterministic(coll));
}

static bool
sort_group_supported(SortGroupClause *clause, List *targetlist, bool order)
{
    Node *expr = get_sortgroupclause_expr(clause, targetlist);
    Oid type = exprType(expr);
    Oid less;
    Oid equal;
    Oid greater;

    if (!value_type(type) ||
        (text_type(type) && !compatible_collation(exprCollation(expr), order)))
        return false;
    get_sort_group_operators(type, order, true, order, &less, &equal, &greater, NULL);
    return clause->eqop == equal &&
        (!order || clause->sortop == less || clause->sortop == greater);
}

static bool
sort_groups_supported(List *clauses, List *targetlist, bool order)
{
    ListCell *lc;

    foreach(lc, clauses)
        if (!sort_group_supported(lfirst_node(SortGroupClause, lc), targetlist, order))
            return false;
    return true;
}

static bool
comparison_supported(Oid operator, Oid left, Oid right, Oid collation)
{
    const char *name;
    bool order;

    if (operator >= FirstNormalObjectId)
        return false;
    name = get_opname(operator);
    if (!name)
        return false;
    order = strcmp(name, "=") != 0 && strcmp(name, "<>") != 0;
    if (order && strcmp(name, "<") != 0 && strcmp(name, "<=") != 0 &&
        strcmp(name, ">") != 0 && strcmp(name, ">=") != 0)
        return false;
    if (text_type(left) && text_type(right))
        return compatible_collation(collation, order);
    return (integer_type(left) && integer_type(right)) ||
        (left == right && value_type(left) && !text_type(left));
}

static bool
comparison_expression_supported(OpExpr *expression)
{
    return list_length(expression->args) == 2 &&
        comparison_supported(expression->opno, exprType(linitial(expression->args)),
                             exprType(lsecond(expression->args)), expression->inputcollid);
}

static char *text_constant(Node *node);

static Node *
ilike_value(Node *value)
{
    /* ILIKE consumes the resolved collation itself. Strip only collation
     * wrappers and binary coercions on its immediate text input. */
    while (IsA(value, CollateExpr) || IsA(value, RelabelType))
        value = IsA(value, CollateExpr) ? (Node *) castNode(CollateExpr, value)->arg :
            (Node *) castNode(RelabelType, value)->arg;
    return value;
}

static bool
ilike_supported(OpExpr *op)
{
    Node *pattern = lsecond(op->args);

    if (!compatible_collation(op->inputcollid, false))
        return false;
    if (!pg_newlocale_from_collation(op->inputcollid)->ctype_is_c)
    {
#ifdef USE_ICU
        bool database = op->inputcollid == DEFAULT_COLLATION_OID;
        int cache = database ? DATABASEOID : COLLOID;
        HeapTuple tuple = SearchSysCache1(cache, ObjectIdGetDatum(database ? MyDatabaseId : op->inputcollid));
        char provider;

        if (!HeapTupleIsValid(tuple))
            return false;
        provider = DatumGetChar(SysCacheGetAttrNotNull(cache, tuple,
            database ? Anum_pg_database_datlocprovider : Anum_pg_collation_collprovider));
        ReleaseSysCache(tuple);
        if (provider != COLLPROVIDER_ICU)
            return false;
#else
        return false;
#endif
    }
    if (IsA(pattern, FuncExpr) && castNode(FuncExpr, pattern)->funcid == F_LIKE_ESCAPE_TEXT_TEXT)
    {
        const char *escape = text_constant(lsecond(castNode(FuncExpr, pattern)->args));

        if (!escape || pg_mbstrlen(escape) > 1)
            return false;
        pattern = linitial(castNode(FuncExpr, pattern)->args);
    }
    return (IsA(pattern, Const) && castNode(Const, pattern)->consttype == TEXTOID) ||
        (IsA(pattern, Param) && castNode(Param, pattern)->paramkind == PARAM_EXTERN &&
         castNode(Param, pattern)->paramtype == TEXTOID);
}

static bool
operator_supported(OpExpr *op)
{
    Oid function = get_opcode(op->opno);

    /* A user-defined operator can reuse the name of a built-in operator. */
    if (op->opno >= FirstNormalObjectId || !value_type(op->opresulttype))
        return false;
    /* The adapter translates bound integer division to DuckDB's // operator. */
    if (strcmp(get_opname(op->opno), "/") == 0)
        return integer_type(op->opresulttype) && list_length(op->args) == 2 &&
            integer_type(exprType(linitial(op->args))) &&
            integer_type(exprType(lsecond(op->args)));
    if (function == F_NUMERIC_POWER)
        return false;
    /* Oversized or negative shift counts can give different results. */
    if (function == F_INT2SHL || function == F_INT4SHL || function == F_INT8SHL ||
        function == F_INT2SHR || function == F_INT4SHR || function == F_INT8SHR)
        return false;
    if (op->opresulttype == BOOLOID)
    {
        if (function == F_TEXTLIKE || function == F_TEXTNLIKE)
            return compatible_collation(op->inputcollid, false);
        if (function == F_TEXTICLIKE || function == F_TEXTICNLIKE)
            return ilike_supported(op);
        return comparison_expression_supported(op);
    }
    return !OidIsValid(op->inputcollid) || compatible_collation(op->inputcollid, false);
}

/* Let pg_duckdb and DuckDB resolve ordinary calls. A shared worker cannot
 * resolve PostgreSQL UDFs or reproduce backend-local function state. */
static bool
worker_function(Oid function, Oid result)
{
    return function < FirstNormalObjectId &&
        get_func_namespace(function) == PG_CATALOG_NAMESPACE &&
        func_volatile(function) == PROVOLATILE_IMMUTABLE && value_type(result);
}

static bool
regular_aggregate(Oid function, Oid result, Oid collation)
{
    const char *name;

    if (!worker_function(function, result))
        return false;
    name = get_func_name(function);
    /* AVG needs exact division. DuckDB's variance/stddev use doubles. */
    if (strcmp(name, "avg") == 0 ||
        (result == NUMERICOID && (strncmp(name, "var", 3) == 0 || strncmp(name, "stddev", 6) == 0)))
        return false;
    if (strcmp(name, "min") == 0 || strcmp(name, "max") == 0)
        return !text_type(result) || compatible_collation(collation, true);
    return true;
}

static char *
text_constant(Node *node)
{
    return IsA(node, Const) && !castNode(Const, node)->constisnull ?
        TextDatumGetCString(castNode(Const, node)->constvalue) : NULL;
}

static bool
regex_replace_supported(FuncExpr *function)
{
    const char *pattern = text_constant(lsecond(function->args));
    const char *replacement = text_constant(lthird(function->args));
    bool character_class = false;
    int captures = 0;

    if (!pattern || !replacement || !compatible_collation(function->inputcollid, true))
        return false;
    /* RE2 and PostgreSQL ARE disagree on alternative selection, lazy
     * matching, character classes and escapes. Use common literal patterns. */
    for (const char *p = pattern; *p; ++p)
    {
        if (*p == '\\')
        {
            if (!*++p || !strchr(".^$*+?()[]{}|\\", *p))
                return false;
        }
        else if (*p == '[')
        {
            if (character_class || p[1] == ']' || (p[1] == '^' && p[2] == ']'))
                return false;
            character_class = true;
        }
        else if (*p == ']')
            character_class = false;
        else if (!character_class && *p == '(')
        {
            if (p[1] == '?' && p[2] != ':')
                return false;
            captures += p[1] != '?';
        }
        else if (!character_class &&
                 (*p == '|' || (*p == '?' && p > pattern && strchr("*+?}", p[-1]))))
            return false;
    }
    for (const char *p = replacement; *p; ++p)
        if (*p == '\\')
        {
            ++p;
            if (*p != '\\' && (*p < '1' || *p > '9' || *p - '0' > captures))
                return false;
        }
    return true;
}

static bool
named_time_zone(Node *node)
{
    const char *name = text_constant(node);

    /* Time-zone abbreviations can have different meanings in the two engines. */
    return name && (strchr(name, '/') || pg_strcasecmp(name, "UTC") == 0);
}

static bool
trunc_supported(FuncExpr *function)
{
    const char *field = text_constant(linitial(function->args));

    if (!field || (function->funcid == F_DATE_TRUNC_TEXT_TIMESTAMPTZ_TEXT &&
                   !named_time_zone(lthird(function->args))))
        return false;
    return pg_strcasecmp(field, "year") == 0 || pg_strcasecmp(field, "quarter") == 0 ||
        pg_strcasecmp(field, "month") == 0 || pg_strcasecmp(field, "week") == 0 ||
        pg_strcasecmp(field, "day") == 0 || pg_strcasecmp(field, "hour") == 0 ||
        pg_strcasecmp(field, "minute") == 0 || pg_strcasecmp(field, "second") == 0;
}

static bool
scalar_function_supported(FuncExpr *function)
{
    bool zoned_extract = function->funcid == F_EXTRACT_TEXT_TIMESTAMPTZ;

    switch (function->funcid)
    {
        case F_TO_CHAR_TIMESTAMP_TEXT:
        case F_TO_CHAR_TIMESTAMPTZ_TEXT:
            return text_constant(lsecond(function->args)) != NULL;
        case F_DATE_TRUNC_TEXT_TIMESTAMP:
        case F_DATE_TRUNC_TEXT_TIMESTAMPTZ:
        case F_DATE_TRUNC_TEXT_TIMESTAMPTZ_TEXT:
            return trunc_supported(function);
        case F_TIMEZONE_TEXT_TIMESTAMP:
        case F_TIMEZONE_TEXT_TIMESTAMPTZ:
            return named_time_zone(linitial(function->args));
        case F_DATE_TIMESTAMPTZ:
        case F_TIMESTAMP_TIMESTAMPTZ:
        case F_TIMESTAMPTZ_TIMESTAMP:
        case F_TIMESTAMPTZ_DATE:
        case F_TIMESTAMP_DATE:
            return true;
        default:
            break;
    }
    if ((!zoned_extract && !worker_function(function->funcid, function->funcresulttype)) || function->funcretset)
        return false;
    if (OidIsValid(function->inputcollid) && !compatible_collation(function->inputcollid, false))
        return false;

    if (function->funcformat == COERCE_IMPLICIT_CAST || function->funcformat == COERCE_EXPLICIT_CAST)
    {
        Oid input = exprType(linitial(function->args));

        /* Timestamp without time zone and DATE use the same calendar day. */
        if (function->funcid == F_DATE_TIMESTAMP)
            return true;
        /* Keep length and formatting casts in the originating backend. */
        return (integer_type(input) || input == NUMERICOID) &&
            (integer_type(function->funcresulttype) || function->funcresulttype == NUMERICOID);
    }

    switch (function->funcid)
    {
        case F_EXTRACT_TEXT_DATE:
        case F_EXTRACT_TEXT_TIMESTAMP:
        case F_EXTRACT_TEXT_TIMESTAMPTZ:
        {
            const char *field = text_constant(linitial(function->args));
            char *lower;
            int unit;
            int kind;

            if (!field)
                return false;
            lower = downcase_identifier(field, strlen(field), false, false);
            kind = DecodeUnits(0, lower, &unit);
            if (kind == UNKNOWN_FIELD)
                kind = DecodeSpecial(0, lower, &unit);
            if (kind != UNITS)
                return false;
            /* Date parts with fractional values or different BC numbering
             * need separate conversions. DATE has no time of day. */
            return unit == DTK_YEAR || unit == DTK_DOW || unit == DTK_ISODOW ||
                (unit >= DTK_DAY && unit <= DTK_QUARTER) ||
                (function->funcid != F_EXTRACT_TEXT_DATE && (unit == DTK_HOUR || unit == DTK_MINUTE));
        }
        case F_SPLIT_PART:
        {
            Node *position = lthird(function->args);

            /* PG raises 22023 for field zero. DuckDB returns empty text. */
            return IsA(position, Const) && !castNode(Const, position)->constisnull &&
                DatumGetInt32(castNode(Const, position)->constvalue) != 0;
        }
        case F_SUBSTRING_TEXT_INT4:
        case F_SUBSTRING_TEXT_INT4_INT4:
        case F_SUBSTR_TEXT_INT4:
        case F_SUBSTR_TEXT_INT4_INT4:
        {
            Node *start = lsecond(function->args);
            Node *length = list_length(function->args) == 3 ? lthird(function->args) : NULL;

            /* DuckDB interprets a negative position relative to the end. */
            return IsA(start, Const) && !castNode(Const, start)->constisnull &&
                DatumGetInt32(castNode(Const, start)->constvalue) >= 1 &&
                (!length || (IsA(length, Const) && !castNode(Const, length)->constisnull &&
                              DatumGetInt32(castNode(Const, length)->constvalue) >= 0));
        }
        case F_REGEXP_REPLACE_TEXT_TEXT_TEXT:
            return regex_replace_supported(function);
        case F_LOWER_TEXT:
        case F_UPPER_TEXT:
        case F_INITCAP:
        case F_CASEFOLD:
        case F_DIV:
        case F_POWER_NUMERIC_NUMERIC:
        case F_SQRT_NUMERIC:
        case F_EXP_NUMERIC:
        case F_LN_NUMERIC:
        case F_LOG_NUMERIC:
        case F_LOG_NUMERIC_NUMERIC:
            /* Locale-sensitive case mapping and exact numeric math can
             * differ even if DuckDB binds the enclosing expression. */
            return false;
        default:
            /* Other PG regular expression functions use ARE semantics. */
            return strncmp(get_func_name(function->funcid), "regexp_", 7) != 0;
    }
}

static bool
constant_supported(Const *constant)
{
    Numeric value;
    char *literal;
    size_t digits;

    if (!value_type(constant->consttype))
        return false;
    if (constant->consttype != NUMERICOID || constant->constisnull)
        return true;
    value = DatumGetNumeric(constant->constvalue);
    if (numeric_is_nan(value) || numeric_is_inf(value))
        return false;
    literal = DatumGetCString(DirectFunctionCall1(numeric_out, NumericGetDatum(value)));
    digits = strspn(literal + (*literal == '-'), "0123456789.");
    if (strchr(literal, '.'))
        digits -= 1 + (literal[*literal == '-'] == '0');
    pfree(literal);
    return digits <= 38;
}

static bool
array_coercion_supported(ArrayCoerceExpr *cast)
{
    return exprType((Node *) cast->arg) == VARCHARARRAYOID && cast->resulttype == TEXTARRAYOID &&
        IsA(cast->elemexpr, RelabelType) &&
        IsA(castNode(RelabelType, cast->elemexpr)->arg, CaseTestExpr);
}

static bool
array_comparison_supported(ScalarArrayOpExpr *expression)
{
    Node *value = linitial(expression->args);
    Node *array = lsecond(expression->args);
    Oid element = get_element_type(exprType(array));

    if (IsA(array, ArrayCoerceExpr) && array_coercion_supported(castNode(ArrayCoerceExpr, array)))
        array = (Node *) castNode(ArrayCoerceExpr, array)->arg;

    return IsA(array, ArrayExpr) && !castNode(ArrayExpr, array)->multidims &&
        comparison_supported(expression->opno, exprType(value), element, expression->inputcollid);
}

static bool
numeric_average(Oid function)
{
    return function == F_AVG_NUMERIC || function == F_AVG_INT2 ||
        function == F_AVG_INT4 || function == F_AVG_INT8;
}

static bool
remote_average(Aggref *agg)
{
    Expr *arg;

    if (!numeric_average(agg->aggfnoid) || list_length(agg->args) != 1)
        return false;
    if (agg->aggfnoid != F_AVG_NUMERIC)
        return true;
    arg = linitial_node(TargetEntry, agg->args)->expr;
    /* A fixed input scale makes DuckDB SUM's scale match PG's. */
    return IsA(arg, Var) && castNode(Var, arg)->vartypmod >= VARHDRSZ;
}

static bool
finish_numeric_stddev(Aggref *agg)
{
    Expr *value;
    int32 typmod;

    if (agg->aggfnoid != F_STDDEV_SAMP_NUMERIC || list_length(agg->args) != 1 || agg->aggdistinct)
        return false;
    value = linitial_node(TargetEntry, agg->args)->expr;
    if (!IsA(value, Var))
        return false;
    typmod = castNode(Var, value)->vartypmod;
    /* DuckDB must be able to represent the square before summing it. */
    return typmod >= VARHDRSZ && ((typmod - VARHDRSZ) >> 16) <= 19;
}

static bool
sort_reference(List *clauses, Index ref)
{
    foreach_node(SortGroupClause, clause, clauses)
        if (clause->tleSortGroupRef == ref)
            return true;
    return false;
}

static bool
finish_numeric_output(Query *query, TargetEntry *entry)
{
    Index ref = entry->ressortgroupref;

    if (entry->resjunk)
        return false;
    if (!ref && IsA(entry->expr, Aggref) && finish_numeric_stddev(castNode(Aggref, entry->expr)))
        return true;
    if (!ref && IsA(entry->expr, OpExpr))
        return get_opcode(castNode(OpExpr, entry->expr)->opno) == F_NUMERIC_DIV;
    if (!ref && IsA(entry->expr, FuncExpr))
    {
        FuncExpr *function = castNode(FuncExpr, entry->expr);
        Node *avg;

        if (function->funcid != F_ROUND_NUMERIC_INT4)
            return false;
        avg = linitial(function->args);
        return IsA(avg, Aggref) &&
            numeric_average(castNode(Aggref, avg)->aggfnoid) &&
            IsA(lsecond(function->args), Const);
    }
    if (!IsA(entry->expr, Aggref) || !numeric_average(castNode(Aggref, entry->expr)->aggfnoid))
        return false;
    if (!ref)
        return true;
    /* ORDER BY uses the remote numeric key. Other clauses can observe the
     * column itself, which is a pair of operands until PG finalizes it. */
    if (!remote_average(castNode(Aggref, entry->expr)) ||
        !sort_reference(query->sortClause, ref) ||
        sort_reference(query->distinctClause, ref) || sort_reference(query->groupClause, ref))
        return false;
    foreach_node(WindowClause, window, query->windowClause)
        if (sort_reference(window->partitionClause, ref) || sort_reference(window->orderClause, ref))
            return false;
    return true;
}

static void
allow_numeric_averages(Node *node, PrismQuery *route)
{
    check_stack_depth();
    if (IsA(node, Aggref))
    {
        Aggref *agg = castNode(Aggref, node);

        if (remote_average(agg))
            route->numeric_averages = lappend(route->numeric_averages, agg);
    }
    else if (IsA(node, OpExpr))
    {
        OpExpr *op = castNode(OpExpr, node);
        Oid function = get_opcode(op->opno);

        if (function == F_NUMERIC_ADD || function == F_NUMERIC_SUB || function == F_NUMERIC_MUL)
            foreach_ptr(Node, arg, op->args)
                allow_numeric_averages(arg, route);
    }
    else if (IsA(node, FuncExpr))
    {
        FuncExpr *function = castNode(FuncExpr, node);

        if (function->funcid == F_ROUND_NUMERIC_INT4 && IsA(lsecond(function->args), Const))
        {
            Const *scale = lsecond_node(Const, function->args);

            if (scale->constisnull ||
                (DatumGetInt32(scale->constvalue) >= -38 && DatumGetInt32(scale->constvalue) <= 24))
                allow_numeric_averages(linitial(function->args), route);
        }
    }
    else if (IsA(node, SubLink))
    {
        SubLink *link = castNode(SubLink, node);

        if (link->subLinkType == EXPR_SUBLINK && IsA(link->subselect, Query))
            foreach_node(TargetEntry, entry, castNode(Query, link->subselect)->targetList)
                if (!entry->resjunk && !entry->ressortgroupref)
                    allow_numeric_averages((Node *) entry->expr, route);
    }
}

static void
allow_comparison_averages(OpExpr *op, PrismQuery *route)
{
    switch (get_opcode(op->opno))
    {
        case F_NUMERIC_EQ:
        case F_NUMERIC_NE:
        case F_NUMERIC_LT:
        case F_NUMERIC_LE:
        case F_NUMERIC_GT:
        case F_NUMERIC_GE:
            /* A DuckDB DECIMAL can carry the exact value but uses a fixed
             * display scale. Keep it inside the numeric comparison. */
            foreach_ptr(Node, arg, op->args)
                allow_numeric_averages(arg, route);
            break;
        default:
            break;
    }
}

/* DuckDB folds identifiers even when quoted. Guard scopes which could
 * otherwise change the binding of a CTE, relation alias, or column. */
static bool
name_compatible(PrismQuery *route, const char *name)
{
    ListCell *lc;

    if (!name || !*name)
        return true;
    foreach(lc, route->names)
    {
        const char *other = lfirst(lc);

        if (pg_strcasecmp(name, other) == 0)
            return strcmp(name, other) == 0;
    }
    route->names = lappend(route->names, (void *) name);
    return true;
}

static bool
columns_compatible(List *names)
{
    ListCell *lc;

    foreach(lc, names)
    {
        const char *name = strVal(lfirst(lc));
        ListCell *other;

        if (!*name)
            continue;
        for_each_cell(other, names, lnext(names, lc))
            if (pg_strcasecmp(name, strVal(lfirst(other))) == 0)
                return false;
    }
    return true;
}

static bool
source_supported(PrismQuery *route, RangeTblEntry *rte)
{
    Relation relation;
    PrismSchema *schema;
    bool supported;

    if (rte->tablesample)
        return false;
    if (!list_member_oid(route->mirror_oids, rte->relid))
    {
        relation = try_table_open(rte->relid, NoLock);
        if (!relation)
            return false;
        supported = prism_describe_source(relation, &schema) == NULL;
        table_close(relation, NoLock);
        if (!supported)
            return false;
        route->mirror_oids = lappend_oid(route->mirror_oids, rte->relid);
        route->sources = lappend(route->sources, list_make2(makeInteger((int) rte->relid),
            makeString(psprintf(UINT64_FORMAT, prism_schema_hash(schema)))));
        pfree(schema);
    }

    /* Keep qualifiers in the converted SQL after changing the relation name.
     * ONLY is redundant for the standalone tables admitted above. */
    route->relation_occurrences++;
    if (!rte->alias)
        rte->alias = makeAlias(rte->eref->aliasname, NIL);
    rte->inh = true;
    return true;
}

static bool
row_count_constant(Node *offset, int64 *value)
{
    Const *constant;

    if (!offset)
        return false;
    if (IsA(offset, FuncExpr))
    {
        FuncExpr *cast = castNode(FuncExpr, offset);

        if (cast->funcid != F_INT8_INT2 && cast->funcid != F_INT8_INT4)
            return false;
        offset = linitial(cast->args);
    }
    if (!IsA(offset, Const))
        return false;
    constant = castNode(Const, offset);
    if (constant->constisnull)
        return false;
    switch (constant->consttype)
    {
        case INT2OID: *value = DatumGetInt16(constant->constvalue); break;
        case INT4OID: *value = DatumGetInt32(constant->constvalue); break;
        case INT8OID: *value = DatumGetInt64(constant->constvalue); break;
        default: return false;
    }
    return true;
}

static bool
rows_offset_supported(Node *offset)
{
    int64 value;

    return !offset || (row_count_constant(offset, &value) && value >= 0);
}

static bool
tied_limit_supported(Query *query)
{
    int64 count;
    SortGroupClause *first;

    if (!query->hasAggs || !query->groupClause || !query->sortClause ||
        query->limitOffset || query->distinctClause || query->setOperations ||
        query->hasWindowFuncs || !row_count_constant(query->limitCount, &count) || count <= 0)
        return false;
    /* Ordering by a grouping key can stop early on an ordered PG index.
     * Ranking an aggregate over the groups needs the full aggregate first. */
    first = linitial_node(SortGroupClause, query->sortClause);
    return contain_aggs_of_level(get_sortgroupclause_expr(first, query->targetList), 0);
}

static void
expand_distinct_grouping_sets(Query *query)
{
    List *sets = NIL;

    /* DuckDB accepts GROUPING SETS. PG can expand and deduplicate the same
     * already-validated grouping expressions before deparsing. */
    foreach_ptr(List, refs, expand_grouping_sets(query->groupingSets, true, 4096))
        sets = lappend(sets, makeGroupingSet(refs ? GROUPING_SET_SIMPLE : GROUPING_SET_EMPTY,
                                             refs, -1));
    if (sets)
        query->groupingSets = list_make1(makeGroupingSet(GROUPING_SET_SETS, sets, -1));
    query->groupDistinct = false;
}

static RowExpr *
count_distinct_row(Aggref *agg)
{
    Node *arg;
    Oid equal;

    if (agg->aggfnoid != F_COUNT_ANY || list_length(agg->args) != 1 ||
        list_length(agg->aggdistinct) != 1 || agg->aggorder || agg->aggdirectargs)
        return NULL;
    arg = get_sortgroupclause_expr(linitial_node(SortGroupClause, agg->aggdistinct), agg->args);
    if (!IsA(arg, RowExpr) || exprType(arg) != RECORDOID)
        return NULL;
    get_sort_group_operators(RECORDOID, false, true, false, NULL, &equal, NULL, NULL);
    if (linitial_node(SortGroupClause, agg->aggdistinct)->eqop != equal)
        return NULL;
    foreach_ptr(Node, field, castNode(RowExpr, arg)->args)
        if (!value_type(exprType(field)) ||
            (text_type(exprType(field)) && !compatible_collation(exprCollation(field), false)))
            return NULL;
    return castNode(RowExpr, arg);
}

static const Const *
nonnull_const(Node *node, Oid type)
{
    if (!IsA(node, Const) || castNode(Const, node)->constisnull ||
        castNode(Const, node)->consttype != type)
        return NULL;
    return castNode(Const, node);
}

static bool
date_bin_supported(FuncExpr *call)
{
    const Const *stride = nonnull_const(linitial(call->args), INTERVALOID);
    const Const *origin = nonnull_const(lthird(call->args), call->funcresulttype);
    const Interval *interval;
    int64 width;

    if (!stride || !origin || TIMESTAMP_NOT_FINITE(DatumGetTimestamp(origin->constvalue)))
        return false;
    interval = DatumGetIntervalP(stride->constvalue);
    return !INTERVAL_NOT_FINITE(interval) && interval->month == 0 &&
        !pg_mul_s64_overflow(interval->day, USECS_PER_DAY, &width) &&
        !pg_add_s64_overflow(width, interval->time, &width) && width > 0;
}

static bool
zoned_series(Oid function)
{
    return function == F_GENERATE_SERIES_TIMESTAMPTZ_TIMESTAMPTZ_INTERVAL ||
        function == F_GENERATE_SERIES_TIMESTAMPTZ_TIMESTAMPTZ_INTERVAL_TEXT;
}

static bool
zoned_series_bound(Node *node)
{
    const Const *constant;
    Oid type = TIMESTAMPTZOID;

    if (IsA(node, FuncExpr))
    {
        FuncExpr *cast = castNode(FuncExpr, node);

        if (cast->funcid == F_TIMESTAMPTZ_DATE)
            type = DATEOID;
        else if (cast->funcid == F_TIMESTAMPTZ_TIMESTAMP)
            type = TIMESTAMPOID;
        else
            return false;
        node = linitial(cast->args);
    }
    constant = nonnull_const(node, type);
    if (!constant)
        return false;
    if (type == DATEOID)
    {
        int64 value;
        DateADT date = DatumGetDateADT(constant->constvalue);

        return !DATE_NOT_FINITE(date) && !pg_mul_s64_overflow(date, USECS_PER_DAY, &value) &&
            IS_VALID_TIMESTAMP(value);
    }
    return !TIMESTAMP_NOT_FINITE(DatumGetTimestamp(constant->constvalue));
}

static bool
series_supported(Node *node)
{
    FuncExpr *function;
    const Const *start;
    const Const *stop;
    const Const *step;
    const Interval *interval;
    Timestamp low;
    Timestamp high;
    int64 days;
    int64 bound;

    if (!IsA(node, FuncExpr))
        return false;
    function = castNode(FuncExpr, node);
    if (function->funcid != F_GENERATE_SERIES_TIMESTAMP_TIMESTAMP_INTERVAL && !zoned_series(function->funcid))
        return false;
    step = nonnull_const(lthird(function->args), INTERVALOID);
    if (!step)
        return false;
    interval = DatumGetIntervalP(step->constvalue);
    if (zoned_series(function->funcid))
        return !INTERVAL_NOT_FINITE(interval) &&
            ((interval->month >= 0 && interval->day >= 0 && interval->time >= 0) ||
             (interval->month <= 0 && interval->day <= 0 && interval->time <= 0)) &&
            (interval->month || interval->day || interval->time) &&
            zoned_series_bound(linitial(function->args)) && zoned_series_bound(lsecond(function->args)) &&
            (list_length(function->args) == 3 || text_constant(lfourth(function->args)));
    start = nonnull_const(linitial(function->args), TIMESTAMPOID);
    stop = nonnull_const(lsecond(function->args), TIMESTAMPOID);
    if (!start || !stop)
        return false;
    if (INTERVAL_NOT_FINITE(interval) ||
        interval->month < 0 || interval->day < 0 || interval->time < 0 ||
        !(interval->month || interval->day || interval->time))
        return false;
    low = Min(DatumGetTimestamp(start->constvalue), DatumGetTimestamp(stop->constvalue));
    high = Max(DatumGetTimestamp(start->constvalue), DatumGetTimestamp(stop->constvalue));
    /* A positive calendar step visits at most 31 days per month component.
     * Leave room for the increment after the last row in both engines. */
    days = (int64) interval->month * 31 + interval->day;
    return IS_VALID_TIMESTAMP(low) && IS_VALID_TIMESTAMP(high) &&
        !pg_mul_s64_overflow(days, USECS_PER_DAY, &bound) &&
        !pg_add_s64_overflow(bound, interval->time, &bound) &&
        high <= END_TIMESTAMP - bound - USECS_PER_DAY * (POSTGRES_EPOCH_JDATE - UNIX_EPOCH_JDATE);
}

static bool
percentile_number_type(Oid type)
{
    return type == FLOAT8OID || type == FLOAT4OID || type == NUMERICOID || integer_type(type);
}

static bool
percentile_number_literal(Node *node, bool array_element_cast)
{
    check_stack_depth();
    if (IsA(node, Const) || (array_element_cast && IsA(node, CaseTestExpr)))
        return percentile_number_type(exprType(node));
    if (IsA(node, FuncExpr))
    {
        FuncExpr *function = castNode(FuncExpr, node);

        return list_length(function->args) == 1 && function->funcid < FirstNormalObjectId &&
            get_func_namespace(function->funcid) == PG_CATALOG_NAMESPACE &&
            func_volatile(function->funcid) == PROVOLATILE_IMMUTABLE &&
            (function->funcformat == COERCE_IMPLICIT_CAST || function->funcformat == COERCE_EXPLICIT_CAST) &&
            percentile_number_type(function->funcresulttype) &&
            percentile_number_literal(linitial(function->args), array_element_cast);
    }
    return false;
}

static bool
percentile_array_literal(Node *node)
{
    check_stack_depth();
    if (IsA(node, Const))
        return percentile_number_type(get_element_type(exprType(node)));
    if (IsA(node, ArrayCoerceExpr))
    {
        ArrayCoerceExpr *cast = castNode(ArrayCoerceExpr, node);

        return percentile_number_literal((Node *) cast->elemexpr, true) &&
            percentile_array_literal((Node *) cast->arg);
    }
    if (IsA(node, ArrayExpr))
    {
        ArrayExpr *array = castNode(ArrayExpr, node);

        if (array->multidims || !percentile_number_type(array->element_typeid))
            return false;
        foreach_ptr(Node, element, array->elements)
            if (!percentile_number_literal(element, false))
                return false;
        return true;
    }
    return false;
}

static bool
valid_percentile_fraction(Datum value)
{
    double fraction = DatumGetFloat8(value);

    return isfinite(fraction) && fraction >= 0 && fraction <= 1;
}

/* Fold only literal fractions and built-in casts of literals. In particular,
 * a user function in a direct argument must not run during mirror planning. */
static Const *
percentile_argument(Node *node, bool array)
{
    Const *constant;

    if (exprType(node) != (array ? FLOAT8ARRAYOID : FLOAT8OID) ||
        !(array ? percentile_array_literal(node) : percentile_number_literal(node, false)))
        return NULL;

    node = eval_const_expressions(NULL, node);
    if (!IsA(node, Const))
        return NULL;
    constant = castNode(Const, node);
    if (constant->constisnull)
        return constant;
    if (array)
    {
        ArrayType *values = DatumGetArrayTypeP(constant->constvalue);
        Datum *items;
        bool *nulls;
        int count;

        if (ARR_NDIM(values) > 1 || (ARR_NDIM(values) == 1 && ARR_LBOUND(values)[0] != 1))
            return NULL;
        deconstruct_array_builtin(values, FLOAT8OID, &items, &nulls, &count);
        for (int i = 0; i < count; ++i)
            if (!nulls[i] && !valid_percentile_fraction(items[i]))
                return NULL;
    }
    else if (!valid_percentile_fraction(constant->constvalue))
        return NULL;
    return constant;
}

static Node *
continuous_percentile_input(Aggref *agg)
{
    Node *value = (Node *) linitial_node(TargetEntry, agg->args)->expr;
    FuncExpr *cast;

    if (!IsA(value, FuncExpr))
        return NULL;
    cast = castNode(FuncExpr, value);
    switch (cast->funcid)
    {
        case F_FLOAT8_NUMERIC:
        case F_FLOAT8_INT2:
        case F_FLOAT8_INT4:
        case F_FLOAT8_INT8:
            return linitial(cast->args);
        default:
            return NULL;
    }
}

static bool
prepare_percentile_output(TargetEntry *entry)
{
    Expr *expr = entry->expr;
    Aggref *agg;
    Node *value;
    Oid type;
    bool array;
    bool continuous;
    Const *fraction;

    if (!IsA(expr, Aggref))
        return false;
    agg = castNode(Aggref, expr);
    array = agg->aggfnoid == F_PERCENTILE_DISC__FLOAT8_ANYELEMENT;
    continuous = agg->aggfnoid == F_PERCENTILE_CONT_FLOAT8_FLOAT8;
    if ((!array && !continuous && agg->aggfnoid != F_PERCENTILE_DISC_FLOAT8_ANYELEMENT) || agg->agglevelsup ||
        list_length(agg->aggdirectargs) != 1 || list_length(agg->aggorder) != 1 ||
        list_length(agg->args) != 1)
        return false;
    if (continuous)
    {
        SortGroupClause *sort = linitial_node(SortGroupClause, agg->aggorder);
        Oid less;
        Oid equal;
        Oid greater;

        get_sort_group_operators(FLOAT8OID, true, true, true, &less, &equal, &greater, NULL);
        if (entry->resjunk || entry->ressortgroupref || sort->eqop != equal ||
            (sort->sortop != less && sort->sortop != greater))
            return false;
        value = continuous_percentile_input(agg);
        if (!value)
            return false;
    }
    else
    {
        if (!sort_groups_supported(agg->aggorder, agg->args, true))
            return false;
        value = (Node *) linitial_node(TargetEntry, agg->args)->expr;
    }
    type = exprType(value);
    if (type == NUMERICOID)
    {
        int typmod = exprTypmod(value) - VARHDRSZ;
        int width = typmod >> 16;
        int scale = ((typmod & 0x7ff) ^ 1024) - 1024;

        if (width < 1 || width > 38 || scale < 0 || scale > width)
            return false;
    }
    else if (!integer_type(type))
        return false;
    fraction = percentile_argument(linitial(agg->aggdirectargs), array);
    if (!fraction)
        return false;
    agg->aggdirectargs = list_make1(fraction);
    return true;
}

static bool
route_unsupported(Node *node, PrismQuery *route)
{
    if (!node)
        return false;
    switch (nodeTag(node))
    {
        case T_Query:
        {
            Query *query = castNode(Query, node);
            ListCell *lc;

            if (query->commandType != CMD_SELECT || query->querySource != QSRC_ORIGINAL ||
                query->hasModifyingCTE || query->hasRecursive ||
                query->hasTargetSRFs || query->hasRowSecurity || query->rowMarks ||
                (query->limitOption == LIMIT_OPTION_WITH_TIES && !tied_limit_supported(query)) ||
                !sort_groups_supported(query->groupClause, query->targetList, false) ||
                !sort_groups_supported(query->sortClause, query->targetList, true) ||
                !sort_groups_supported(query->distinctClause, query->targetList, false))
                return true;
            foreach(lc, query->windowClause)
            {
                WindowClause *window = lfirst_node(WindowClause, lc);

                if (!name_compatible(route, window->name) ||
                    !sort_groups_supported(window->partitionClause, query->targetList, false) ||
                    !sort_groups_supported(window->orderClause, query->targetList, true) ||
                    ((window->startOffset || window->endOffset) &&
                     (!(window->frameOptions & FRAMEOPTION_ROWS) ||
                      !rows_offset_supported(window->startOffset) ||
                      !rows_offset_supported(window->endOffset))) ||
                    window->frameOptions & (FRAMEOPTION_EXCLUDE_CURRENT_ROW |
                                            FRAMEOPTION_EXCLUDE_GROUP | FRAMEOPTION_EXCLUDE_TIES))
                    return true;
            }
            foreach_node(SortGroupClause, sort, query->sortClause)
            {
                TargetEntry *entry = get_sortgroupclause_tle(sort, query->targetList);

                if (entry->resjunk && IsA(entry->expr, Aggref) &&
                    remote_average(castNode(Aggref, entry->expr)))
                    route->numeric_averages = lappend(route->numeric_averages, entry->expr);
            }
            if (query->groupDistinct)
                expand_distinct_grouping_sets(query);
            return query_tree_walker(query, route_unsupported, route, QTW_EXAMINE_RTES_BEFORE);
        }
        case T_RangeTblEntry:
        {
            RangeTblEntry *rte = castNode(RangeTblEntry, node);

            if (rte->securityQuals ||
                (rte->eref && !name_compatible(route, rte->eref->aliasname)))
                return true;
            switch (rte->rtekind)
            {
                case RTE_RELATION:
                    return !columns_compatible(rte->eref->colnames) || !source_supported(route, rte);
                case RTE_SUBQUERY:
                    return rte->security_barrier || OidIsValid(rte->relid) ||
                        !columns_compatible(rte->eref->colnames);
                case RTE_FUNCTION:
                    return list_length(rte->functions) != 1 || !columns_compatible(rte->eref->colnames) ||
                        !series_supported(linitial_node(RangeTblFunction, rte->functions)->funcexpr);
                case RTE_CTE:
                    return !name_compatible(route, rte->ctename) ||
                        !columns_compatible(rte->eref->colnames);
                case RTE_GROUP:
                case RTE_JOIN:
                case RTE_RESULT:
                case RTE_VALUES:
                    return false;
                default:
                    return true;
            }
        }
        case T_CommonTableExpr:
        {
            CommonTableExpr *cte = castNode(CommonTableExpr, node);

            if (cte->search_clause || cte->cycle_clause || !name_compatible(route, cte->ctename))
                return true;
            break;
        }
        case T_SetOperationStmt:
        {
            SetOperationStmt *operation = castNode(SetOperationStmt, node);
            ListCell *type;
            ListCell *collation;

            forboth(type, operation->colTypes, collation, operation->colCollations)
                if (!value_type(lfirst_oid(type)) ||
                    (text_type(lfirst_oid(type)) && !compatible_collation(lfirst_oid(collation), false)))
                    return true;
            break;
        }
        case T_TargetEntry:
            if (!value_type(exprType((Node *) castNode(TargetEntry, node)->expr)) &&
                !list_member_ptr(route->percentile_outputs, castNode(TargetEntry, node)->expr))
                return true;
            break;
        case T_Var:
            return castNode(Var, node)->varattno <= 0 || !value_type(exprType(node));
        case T_Const:
            return !constant_supported(castNode(Const, node));
        case T_Param:
        {
            Param *parameter = castNode(Param, node);

            if (parameter->paramkind == PARAM_SUBLINK)
                return !value_type(parameter->paramtype);
            route->deparse_at_execution = true;
            return parameter->paramkind != PARAM_EXTERN || !value_type(parameter->paramtype);
        }
        case T_SortGroupClause:
            return false; /* Checked against its owning target list. */
        case T_OpExpr:
        {
            OpExpr *op = castNode(OpExpr, node);
            Oid function = get_opcode(op->opno);

            if (!operator_supported(op) && !list_member_ptr(route->numeric_outputs, node))
                return true;
            if (function == F_TEXTICLIKE || function == F_TEXTICNLIKE)
            {
                Node *pattern = lsecond(op->args);

                if (IsA(pattern, FuncExpr) && castNode(FuncExpr, pattern)->funcid == F_LIKE_ESCAPE_TEXT_TEXT)
                    pattern = (Node *) castNode(FuncExpr, pattern)->args;
                return route_unsupported(ilike_value(linitial(op->args)), route) ||
                    route_unsupported(pattern, route);
            }
            allow_comparison_averages(op, route);
            break;
        }
        case T_DistinctExpr:
        case T_NullIfExpr:
            if (!comparison_expression_supported((OpExpr *) node))
                return true;
            break;
        case T_ScalarArrayOpExpr:
            if (!array_comparison_supported(castNode(ScalarArrayOpExpr, node)))
                return true;
            break;
        case T_ArrayCoerceExpr:
            if (!array_coercion_supported(castNode(ArrayCoerceExpr, node)))
                return true;
            break;
        case T_SubLink:
        {
            SubLinkType type = castNode(SubLink, node)->subLinkType;

            if (type != EXISTS_SUBLINK && type != EXPR_SUBLINK && type != ANY_SUBLINK && type != ALL_SUBLINK)
                return true;
            break;
        }
        case T_FuncExpr:
        {
            FuncExpr *function = castNode(FuncExpr, node);

            if (function->funcid == F_DATE_BIN_INTERVAL_TIMESTAMP_TIMESTAMP ||
                function->funcid == F_DATE_BIN_INTERVAL_TIMESTAMPTZ_TIMESTAMPTZ)
                return !date_bin_supported(function) || route_unsupported(lsecond(function->args), route);
            if (!scalar_function_supported(function))
                return true;
            switch (function->funcid)
            {
                case F_TO_CHAR_TIMESTAMPTZ_TEXT:
                case F_EXTRACT_TEXT_TIMESTAMPTZ:
                case F_DATE_TRUNC_TEXT_TIMESTAMPTZ:
                case F_DATE_TIMESTAMPTZ:
                case F_TIMESTAMP_TIMESTAMPTZ:
                case F_TIMESTAMPTZ_TIMESTAMP:
                case F_TIMESTAMPTZ_DATE:
                    route->deparse_at_execution = true;
                    break;
                default:
                    break;
            }
            break;
        }
        case T_RangeTblFunction:
        {
            Node *function = castNode(RangeTblFunction, node)->funcexpr;

            if (!series_supported(function))
                return true;
            if (zoned_series(castNode(FuncExpr, function)->funcid))
                route->deparse_at_execution = true;
            return false;
        }
        case T_Aggref:
        {
            Aggref *agg = castNode(Aggref, node);
            RowExpr *row = count_distinct_row(agg);

            if (row)
                return route_unsupported((Node *) row->args, route) ||
                    route_unsupported((Node *) agg->aggfilter, route);
            if (list_member_ptr(route->percentile_outputs, agg))
                return route_unsupported(agg->aggfnoid == F_PERCENTILE_CONT_FLOAT8_FLOAT8 ?
                                         continuous_percentile_input(agg) : (Node *) agg->args, route) ||
                    route_unsupported((Node *) agg->aggfilter, route);

            if ((!regular_aggregate(agg->aggfnoid, agg->aggtype, agg->inputcollid) &&
                 !list_member_ptr(route->numeric_outputs, node) &&
                 !list_member_ptr(route->numeric_averages, node)) || agg->aggdirectargs ||
                !sort_groups_supported(agg->aggorder, agg->args, true) ||
                !sort_groups_supported(agg->aggdistinct, agg->args, false))
                return true;
            break;
        }
        case T_WindowFunc:
        {
            WindowFunc *window = castNode(WindowFunc, node);

            if (window->winfnoid == F_NTILE)
            {
                Node *buckets = linitial(window->args);

                /* PG takes the bucket count from the first partition row. */
                if (!IsA(buckets, Const) || castNode(Const, buckets)->constisnull ||
                    DatumGetInt32(castNode(Const, buckets)->constvalue) <= 0)
                    return true;
            }
            if (window->winagg ? !regular_aggregate(window->winfnoid, window->wintype, window->inputcollid) :
                !worker_function(window->winfnoid, window->wintype))
                return true;
            break;
        }
        case T_RelabelType:
        {
            RelabelType *cast = castNode(RelabelType, node);

            if (cast->resulttype != TEXTOID || !text_type(exprType((Node *) cast->arg)))
                return true;
            break;
        }
        case T_CollateExpr:
        {
            CollateExpr *collate = castNode(CollateExpr, node);

            if (!text_type(exprType((Node *) collate->arg)) ||
                !compatible_collation(collate->collOid, true))
                return true;
            break;
        }
        case T_NullTest:
            if (castNode(NullTest, node)->argisrow)
                return true;
            break;
        case T_MinMaxExpr:
        {
            MinMaxExpr *expr = castNode(MinMaxExpr, node);

            if (!value_type(expr->minmaxtype) ||
                (text_type(expr->minmaxtype) && !compatible_collation(expr->inputcollid, true)))
                return true;
            break;
        }
        case T_List:
        case T_FromExpr:
        case T_RangeTblRef:
        case T_JoinExpr:
        case T_BoolExpr:
        case T_BooleanTest:
        case T_ArrayExpr:
        case T_CaseExpr:
        case T_CaseWhen:
        case T_CaseTestExpr:
        case T_CoalesceExpr:
        case T_GroupingFunc:
            break;
        default:
            return true;
    }
    return expression_tree_walker(node, route_unsupported, route);
}

static PlannedStmt *
prism_standard_plan(Query *parse, const char *query_string, int cursor_options,
                    ParamListInfo params, ExplainState *explain)
{
#if PG_VERSION_NUM >= 190000
    return standard_planner(parse, query_string, cursor_options, params, explain);
#else
    return standard_planner(parse, query_string, cursor_options, params);
#endif
}

static PlannedStmt *
original_plan(Query *parse, const char *query_string, int cursor_options,
              ParamListInfo params, ExplainState *explain)
{
    if (previous_planner)
#if PG_VERSION_NUM >= 190000
        return previous_planner(parse, query_string, cursor_options, params, explain);
#else
        return previous_planner(parse, query_string, cursor_options, params);
#endif
    return prism_standard_plan(parse, query_string, cursor_options, params, explain);
}

static bool
session_allows_route(void)
{
    return (prism_enabled || prism_require_mirror) && AmRegularBackendProcess() && !executor_depth &&
        !IsTransactionBlock() && !IsSubTransaction() &&
        !IsolationUsesXactSnapshot() && !TransactionIdIsValid(GetTopTransactionIdIfAny());
}

static bool
reads_user_relation(Node *node, void *context)
{
    if (!node)
        return false;
    if (IsA(node, Query))
        return query_tree_walker(castNode(Query, node), reads_user_relation, context, QTW_EXAMINE_RTES_BEFORE);
    if (IsA(node, RangeTblEntry))
    {
        RangeTblEntry *rte = castNode(RangeTblEntry, node);
        Oid namespace;
        const char *name;

        if (rte->rtekind != RTE_RELATION)
            return false;
        namespace = get_rel_namespace(rte->relid);
        if (!OidIsValid(namespace) || IsCatalogNamespace(namespace) || IsToastNamespace(namespace))
            return false;
        name = get_namespace_name(namespace);
        return name && strcmp(name, "information_schema") != 0 && strcmp(name, "prism") != 0;
    }
    return expression_tree_walker(node, reads_user_relation, context);
}

static void
require_mirror_error(const char *reason)
{
    ereport(ERROR, (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                    errmsg("pg_prism cannot execute the query on a mirror"),
                    errdetail_internal("%s", reason)));
}

static void
check_required_mirror(Query *query, const char *reason)
{
    if (prism_require_mirror && AmRegularBackendProcess() && !executor_depth &&
        query->commandType == CMD_SELECT && reads_user_relation((Node *) query, NULL))
        require_mirror_error(reason);
}

static Node *
bind_parameter(Node *node, PrismBindings *bindings)
{
    if (!node)
        return NULL;
    if (IsA(node, Query))
        return (Node *) query_tree_mutator(castNode(Query, node), bind_parameter, bindings, 0);
    if (IsA(node, Param))
    {
        Param *parameter = castNode(Param, node);
        ParamExternData workspace;
        ParamExternData *bound = NULL;
        ParamListInfo params = bindings->params;
        int16 length;
        bool by_value;
        Datum value = (Datum) 0;
        Const *constant;

        if (parameter->paramkind == PARAM_SUBLINK)
            return copyObject(node);
        if (params && parameter->paramid > 0 && parameter->paramid <= params->numParams)
            bound = params->paramFetch ? params->paramFetch(params, parameter->paramid, false, &workspace) :
                &params->params[parameter->paramid - 1];
        if (!bound || bound->ptype != parameter->paramtype)
        {
            bindings->complete = false;
            return copyObject(node);
        }
        get_typlenbyval(bound->ptype, &length, &by_value);
        if (!bound->isnull)
            value = datumCopy(bound->value, by_value, length);
        constant = makeConst(bound->ptype, parameter->paramtypmod, parameter->paramcollid,
                             length, value, bound->isnull, by_value);
        if (!constant_supported(constant))
            bindings->complete = false;
        return (Node *) constant;
    }
    return expression_tree_mutator(node, bind_parameter, bindings);
}

static int
largest_node_id(const Plan *plan)
{
    int id;
    int child_id;
    const List *children = NIL;
    ListCell *lc;

    if (!plan)
        return -1;
    child_id = largest_node_id(plan->lefttree);
    id = Max(plan->plan_node_id, child_id);
    child_id = largest_node_id(plan->righttree);
    id = Max(id, child_id);
    if (IsA(plan, SubqueryScan))
    {
        child_id = largest_node_id(((const SubqueryScan *) plan)->subplan);
        id = Max(id, child_id);
    }
    else if (IsA(plan, BitmapAnd))
        children = ((const BitmapAnd *) plan)->bitmapplans;
    else if (IsA(plan, BitmapOr))
        children = ((const BitmapOr *) plan)->bitmapplans;
    else if (IsA(plan, Append))
        children = ((const Append *) plan)->appendplans;
    else if (IsA(plan, MergeAppend))
        children = ((const MergeAppend *) plan)->mergeplans;
    foreach(lc, children)
    {
        child_id = largest_node_id(lfirst(lc));
        id = Max(id, child_id);
    }
    return id;
}

static bool
route_output(List *requested, List *native, List **output, List **scan_tlist)
{
    ListCell *rc;
    ListCell *nc = list_head(native);
    AttrNumber position = 0;

    foreach(rc, requested)
    {
        TargetEntry *entry = lfirst_node(TargetEntry, rc);
        TargetEntry *original;
        Node *expr = (Node *) entry->expr;
        Node *native_expr;
        Var *var;

        if (entry->resjunk)
            continue;
        while (nc && lfirst_node(TargetEntry, nc)->resjunk)
            nc = lnext(native, nc);
        if (!nc)
            return false;
        original = lfirst_node(TargetEntry, nc);
        native_expr = (Node *) original->expr;
        if (exprType(expr) != exprType(native_expr) || exprTypmod(expr) != exprTypmod(native_expr) ||
            exprCollation(expr) != exprCollation(native_expr))
            return false;
        position++;
        var = makeVar(INDEX_VAR, position, exprType(expr), exprTypmod(expr), exprCollation(expr), 0);
        *output = lappend(*output, makeTargetEntry((Expr *) var, position, original->resname, false));
        var = makeVar(OUTER_VAR, original->resno, exprType(expr), exprTypmod(expr), exprCollation(expr), 0);
        *scan_tlist = lappend(*scan_tlist, makeTargetEntry((Expr *) var, position, original->resname, false));
        nc = lnext(native, nc);
    }
    while (nc && lfirst_node(TargetEntry, nc)->resjunk)
        nc = lnext(native, nc);
    return position > 0 && !nc;
}

static Plan *
plan_costed_path(PlannerInfo *root, RelOptInfo *rel, CustomPath *path, List *tlist,
                 List *clauses, List *plans)
{
    CustomScan *scan = makeNode(CustomScan);

    scan->methods = &route_methods;
    scan->custom_private = path->custom_private;
    scan->custom_plans = plans;
    scan->custom_scan_tlist = copyObject(tlist);
    scan->scan.plan.targetlist = tlist;
    return &scan->scan.plan;
}

static const CustomPathMethods cost_path_methods = {
    .CustomName = PRISM_SCAN_NAME,
    .PlanCustomPath = plan_costed_path,
};

static double
route_setup_ms(void)
{
    return prism_cost_backend_warm ? prism_cost_warm_startup_ms : prism_cost_cold_startup_ms;
}

static double
route_cost_units(double ms)
{
    /* Prefer the native plan when the estimates are close. */
    return ms * prism_cost_pg_units_per_ms * 1.15;
}

static List *
route_private(const PrismPlanningCandidate *candidate, const char *sql)
{
    const PrismQuery *route = candidate->route;
    Node *statement = route->deparse_at_execution ? (Node *) candidate->remote_query :
        (Node *) makeString((char *) sql + strspn(sql, " \t\r\n\f"));

    return copyObject(list_make4(statement, route->sources, route->mirror_oids,
                                 candidate->numeric_targets));
}

static List *
cost_details(const PrismCost *cost, double native_cost, const char *method)
{
    return list_make4(makeFloat(psprintf("%.17g", cost->projected_bytes)),
                      makeFloat(psprintf("%.17g", cost->total_ms)),
                      makeFloat(psprintf("%.17g", native_cost)), makeString(pstrdup(method)));
}

static const char *
prepare_candidate(PrismPlanningCandidate *candidate, Query *remote, PrismQuery *route,
                  const PgDuckdbPrismExecutor *api)
{
    *candidate = (PrismPlanningCandidate) {.remote_query = remote, .route = route, .api = api};
    foreach_node(TargetEntry, entry, remote->targetList)
    {
        if (prepare_percentile_output(entry))
            route->percentile_outputs = lappend(route->percentile_outputs, entry->expr);
        else if (finish_numeric_output(remote, entry))
        {
            route->numeric_outputs = lappend(route->numeric_outputs, entry->expr);
            if (IsA(entry->expr, FuncExpr))
                route->numeric_outputs = lappend(route->numeric_outputs,
                                                 linitial(castNode(FuncExpr, entry->expr)->args));
            candidate->numeric_targets = lappend_int(candidate->numeric_targets, entry->resno);
        }
    }
    if (route_unsupported((Node *) remote, route) || !route->sources)
        return "the statement is not eligible for mirror execution";
    if (!prism_sources_known(route->sources))
        return "a source has no available mirror registration";
    if (!api->allowed())
        return "this role cannot execute through pg_duckdb";
    if (!api->statement_allowed(remote))
        return "pg_duckdb cannot execute this statement";
    return NULL;
}

static bool
aggregate_subquery(Query *query)
{
    RangeTblRef *source;

    if (query->commandType != CMD_SELECT || !query->hasAggs || !query->groupClause ||
        query->groupingSets || query->hasSubLinks || query->cteList || query->hasWindowFuncs ||
        query->distinctClause || query->setOperations || query->sortClause ||
        query->limitCount || query->limitOffset || list_length(query->jointree->fromlist) != 1 ||
        !IsA(linitial(query->jointree->fromlist), RangeTblRef))
        return false;
    source = linitial_node(RangeTblRef, query->jointree->fromlist);
    return rt_fetch(source->rtindex, query->rtable)->rtekind == RTE_RELATION;
}

static void
add_hybrid_path(PlannerInfo *root, RelOptInfo *rel, Index rti, RangeTblEntry *rte)
{
    const PgDuckdbPrismExecutor *api = *executor_rendezvous;
    SubqueryScanPath *native = NULL;
    PlannerInfo *subroot;
    Path *subpath;
    Query *remote;
    PrismQuery route = {0};
    PrismPlanningCandidate candidate;
    PrismCost cost;
    CustomPath *mirror;
    MaterialPath *material;
    MemoryContext scratch;
    MemoryContext previous;
    const char *sql = NULL;
    Cost startup;
    Cost total;
    List *private = NIL;
    ListCell *target;
    ListCell *output;

    if (previous_rel_paths)
        previous_rel_paths(root, rel, rti, rte);
    if (!allow_hybrid_paths || root->parent_root || !api || rte->rtekind != RTE_SUBQUERY ||
        rte->lateral || rte->security_barrier || OidIsValid(rte->relid) ||
        !rel->subroot || rel->subplan_params || !aggregate_subquery(rte->subquery))
        return;

    subroot = rel->subroot;
    if (!aggregate_subquery(subroot->parse) || subroot->init_plans || subroot->plan_params)
        return;
    foreach_ptr(Path, path, rel->pathlist)
        if (IsA(path, SubqueryScanPath) && !path->param_info &&
            (!native || compare_path_costs(path, &native->path, TOTAL_COST) < 0))
            native = castNode(SubqueryScanPath, path);
    if (!native)
        return;
    subpath = native->subpath;

    /* The parent SubqueryScan expects the native subplan's output positions. */
    if (list_length(subroot->parse->targetList) != list_length(subpath->pathtarget->exprs))
        return;
    forboth(target, subroot->parse->targetList, output, subpath->pathtarget->exprs)
    {
        TargetEntry *entry = lfirst_node(TargetEntry, target);

        if (entry->resjunk || !equal(entry->expr, lfirst(output)))
            return;
    }
    if (!prism_estimate_cost(subroot, subpath, -1, route_setup_ms(), &cost))
        return;
    startup = route_cost_units(cost.startup_ms);
    total = route_cost_units(cost.total_ms);
    if (!subpath->disabled_nodes && subpath->startup_cost <= startup && subpath->total_cost <= total)
        return;

    scratch = AllocSetContextCreate(CurrentMemoryContext, "pg_prism subquery candidate", ALLOCSET_SMALL_SIZES);
    previous = MemoryContextSwitchTo(scratch);
    /*
     * Use the planned subquery so filters pushed into it by PostgreSQL
     * are included. At this stage PostgreSQL stores its quals as AND lists.
     */
    remote = copyObject(subroot->parse);
    if (remote->jointree->quals && IsA(remote->jointree->quals, List))
        remote->jointree->quals = (Node *) make_ands_explicit(castNode(List, remote->jointree->quals));
    if (remote->havingQual && IsA(remote->havingQual, List))
        remote->havingQual = (Node *) make_ands_explicit(castNode(List, remote->havingQual));
    if (!prepare_candidate(&candidate, remote, &route, api))
    {
        if (!route.deparse_at_execution)
            sql = api->deparse(remote, route.mirror_oids, candidate.numeric_targets);
        if (sql || route.deparse_at_execution)
        {
            MemoryContextSwitchTo(previous);
            private = lappend(route_private(&candidate, sql),
                              cost_details(&cost, subpath->total_cost, "Aggregate subquery"));
        }
    }
    MemoryContextSwitchTo(previous);
    MemoryContextDelete(scratch);
    if (!private)
        return;

    mirror = makeNode(CustomPath);
    mirror->path.pathtype = T_CustomScan;
    mirror->path.parent = subpath->parent;
    mirror->path.pathtarget = subpath->pathtarget;
    mirror->path.rows = subpath->rows;
    mirror->path.startup_cost = startup;
    mirror->path.total_cost = total;
    mirror->custom_paths = list_make1(subpath);
    mirror->custom_private = private;
    mirror->methods = &cost_path_methods;

    /* Rewinds of this unparameterized input must reuse the same mirror rows. */
#if PG_VERSION_NUM >= 190000
    material = create_material_path(subpath->parent, &mirror->path, true);
#else
    material = create_material_path(subpath->parent, &mirror->path);
#endif
    /* Keep SubqueryScan's PostgreSQL projection, quals and range table. */
    add_path(rel, (Path *) create_subqueryscan_path(root, rel, &material->path,
                                                    false, NIL, NULL));
}

static PlannedStmt *
plan_with_hybrid_paths(Query *parse, const char *query_string, int cursor_options,
                       ParamListInfo params, ExplainState *explain)
{
    bool saved = allow_hybrid_paths;
    PlannedStmt *plan;

    allow_hybrid_paths = true;
    PG_TRY();
    {
        plan = original_plan(parse, query_string, cursor_options, params, explain);
    }
    PG_FINALLY();
    {
        allow_hybrid_paths = saved;
    }
    PG_END_TRY();
    return plan;
}

static bool
registered_relation(RangeTblEntry *rte)
{
    PrismQuery route = {0};

    return source_supported(&route, rte) && prism_sources_known(route.sources);
}

static Query *
hybrid_alternative(Query *query)
{
    JoinExpr *join;
    Index left;
    Index right;
    RangeTblEntry *left_rte;
    RangeTblEntry *right_rte;
    bool left_mirror;
    bool right_mirror;

    if (!query->hasAggs || !query->groupClause || list_length(query->jointree->fromlist) != 1)
        return NULL;
    if (query->hasSubLinks && IsA(linitial(query->jointree->fromlist), RangeTblRef))
    {
        Index fact_rti = linitial_node(RangeTblRef, query->jointree->fromlist)->rtindex;
        RangeTblEntry *fact = rt_fetch(fact_rti, query->rtable);

        if (fact->rtekind == RTE_RELATION && registered_relation(fact))
            return prism_group_before_scalar_lookup(query, fact_rti);
        return NULL;
    }
    if (!IsA(linitial(query->jointree->fromlist), JoinExpr))
        return NULL;
    join = linitial_node(JoinExpr, query->jointree->fromlist);
    if ((join->jointype != JOIN_INNER && join->jointype != JOIN_LEFT) || join->alias || join->usingClause ||
        !IsA(join->larg, RangeTblRef) || !IsA(join->rarg, RangeTblRef))
        return NULL;
    left = castNode(RangeTblRef, join->larg)->rtindex;
    right = castNode(RangeTblRef, join->rarg)->rtindex;
    if (left + right != 3 || left < 1 || right < 1)
        return NULL;
    left_rte = rt_fetch(left, query->rtable);
    right_rte = rt_fetch(right, query->rtable);
    if (left_rte->rtekind != RTE_RELATION || right_rte->rtekind != RTE_RELATION)
        return NULL;
    left_mirror = registered_relation(left_rte);
    right_mirror = registered_relation(right_rte);
    if (left_mirror == right_mirror ||
        (join->jointype == JOIN_LEFT && (!left_mirror || join->rtindex != 3)))
        return NULL;
    return prism_group_before_join(query, left_mirror ? left : right, left_mirror ? right : left);
}

static bool
plan_uses_mirror(Plan *plan)
{
    if (!plan)
        return false;
    check_stack_depth();
    if (IsA(plan, CustomScan) && castNode(CustomScan, plan)->methods == &route_methods)
        return true;
    if (IsA(plan, SubqueryScan))
        return plan_uses_mirror(castNode(SubqueryScan, plan)->subplan);
    return plan_uses_mirror(outerPlan(plan)) || plan_uses_mirror(innerPlan(plan));
}

static PlannedStmt *
plan_hybrid(Query *parse, const char *query_string, int cursor_options,
            ParamListInfo params, ExplainState *explain)
{
    Query *rewritten = hybrid_alternative(parse);
    PlannedStmt *plan = plan_with_hybrid_paths(parse, query_string, cursor_options, params, explain);

    if (rewritten && !plan_uses_mirror(plan->planTree))
    {
        PlannedStmt *alternative =
            plan_with_hybrid_paths(rewritten, query_string, cursor_options, params, explain);

        if (alternative->planTree->total_cost < plan->planTree->total_cost &&
            plan_uses_mirror(alternative->planTree))
            return alternative;
    }
    return plan;
}

static void
add_costed_path(PlannerInfo *root, UpperRelationKind stage, RelOptInfo *input,
                RelOptInfo *output, void *extra)
{
    PrismPlanningCandidate *candidate = planning_candidate;
    const PrismQuery *route;
    const Query *query;
    Path *native = NULL;
    CustomPath *path;
    PrismCost cost;
    const char *sql = NULL;
    double startup;
    double total;
    ListCell *lc;

    if (previous_upper_paths)
        previous_upper_paths(root, stage, input, output, extra);
    if (!candidate || stage != UPPERREL_FINAL || root->parent_root ||
        root->parse != candidate->parse || root->init_plans || root->glob->subplans)
        return;

    query = candidate->remote_query;
    if (query->cteList || query->setOperations || query->hasWindowFuncs)
        return;
    route = candidate->route;
    /* A join removed by PostgreSQL can still be present in the remote SQL. */
    if (!root->processed_tlist || route->relation_occurrences != bms_num_members(root->all_baserels))
        return;
    foreach(lc, output->pathlist)
    {
        Path *contender = lfirst(lc);

        if (!contender->param_info &&
            (!native || compare_path_costs(contender, native, TOTAL_COST) < 0))
            native = contender;
    }

    if (!native || !prism_estimate_cost(root, native,
                                       ((FinalPathExtraData *) extra)->limit_tuples,
                                       route_setup_ms(), &cost))
        return;

    candidate->path_costed = true;
    startup = route_cost_units(cost.startup_ms);
    total = route_cost_units(cost.total_ms);
    if (!native->disabled_nodes && native->startup_cost <= startup && native->total_cost <= total)
        return;

    if (!route->deparse_at_execution)
    {
        sql = candidate->api->deparse(candidate->remote_query, route->mirror_oids,
                                      candidate->numeric_targets);
        if (!sql)
            return;
    }

    path = makeNode(CustomPath);
    path->path.pathtype = T_CustomScan;
    path->path.parent = output;
    path->path.pathtarget = native->pathtarget;
    path->path.rows = native->rows;
    path->path.pathkeys = root->sort_pathkeys;
    path->path.startup_cost = startup;
    path->path.total_cost = total;
    path->custom_paths = list_make1(native);
    path->custom_private = lappend(route_private(candidate, sql),
                                   cost_details(&cost, native->total_cost, "Upper paths"));
    path->methods = &cost_path_methods;

    /*
     * FINAL paths are ranked by set_cheapest after this hook. Preserve the
     * native path here since add_path can free a dominated fallback path.
     */
    output->pathlist = lappend(output->pathlist, path);
}

static bool
wrap_mirror_plan(PlannedStmt *plan, const PrismPlanningCandidate *candidate, const char *sql,
                 const PrismCost *cost, double native_comparison_cost)
{
    Plan *native = plan->planTree;
    List *output = NIL;
    List *scan_tlist = NIL;
    CustomScan *scan;
    int max_node_id;
    ListCell *lc;

    if (!route_output(candidate->remote_query->targetList, native->targetlist, &output, &scan_tlist))
        return false;

    scan = makeNode(CustomScan);
    scan->methods = &route_methods;
    scan->custom_private = route_private(candidate, sql);
    if (cost)
    {
        List *estimate = cost_details(cost, native->total_cost, "Whole query");

        if (cost->native_index_heap_rows > 0)
        {
            estimate = lappend(estimate, makeFloat(psprintf("%.17g", native_comparison_cost)));
            estimate = lappend(estimate, makeFloat(psprintf("%.17g", cost->native_index_heap_rows)));
        }
        scan->custom_private = lappend(scan->custom_private, estimate);
    }
    scan->custom_scan_tlist = scan_tlist;
    scan->scan.plan.lefttree = native;
    scan->scan.plan.targetlist = output;
    max_node_id = largest_node_id(native);
    foreach(lc, plan->subplans)
    {
        int subplan_id = largest_node_id(lfirst(lc));

        max_node_id = Max(max_node_id, subplan_id);
    }
    scan->scan.plan.plan_node_id = max_node_id + 1;
    scan->scan.plan.plan_rows = native->plan_rows;
    scan->scan.plan.plan_width = native->plan_width;
    scan->scan.plan.startup_cost = cost ? route_cost_units(cost->startup_ms) : native->startup_cost;
    scan->scan.plan.total_cost = cost ? route_cost_units(cost->total_ms) : native->total_cost;
    plan->planTree = &scan->scan.plan;
    return true;
}

static void
consider_whole_query(PlannedStmt *plan, PrismPlanningCandidate *candidate, int cursor_options,
                     MemoryContext scratch)
{
    Query *query = candidate->remote_query;
    const PrismQuery *route = candidate->route;
    Plan *native = plan->planTree;
    PrismCost cost;
    bool use_mirror;
    double setup_ms = route_setup_ms();
    double comparison_cost = native->total_cost;
    const char *sql = NULL;
    MemoryContext previous;

    if (candidate->path_costed || query->setOperations || query->hasWindowFuncs ||
        (!native->disabled_nodes && native->total_cost <= route_cost_units(setup_ms) &&
         (!plan->subplans || prism_cost_pg_index_heap_tuple_us == 0)))
        return;

    previous = MemoryContextSwitchTo(scratch);
    use_mirror = prism_estimate_statement_cost(query, plan, setup_ms, &cost);
    if (use_mirror)
    {
        double heap_floor_ms = cost.native_index_heap_rows * prism_cost_pg_index_heap_tuple_us / 1000.0;

        /*
         * The planner already charges for InitPlans and repeated probes.
         * Use a measured lower bound for comparison, without double charging
         * that work or changing the native plan's own costs.
         */
        comparison_cost = Max(comparison_cost, heap_floor_ms * prism_cost_pg_units_per_ms);
        use_mirror = native->disabled_nodes || (route_cost_units(cost.total_ms) < comparison_cost &&
            (!(cursor_options & CURSOR_OPT_FAST_PLAN) ||
             route_cost_units(cost.startup_ms) < native->startup_cost));
    }
    if (use_mirror && !route->deparse_at_execution)
    {
        sql = candidate->api->deparse(query, route->mirror_oids, candidate->numeric_targets);
        use_mirror = sql != NULL;
    }
    MemoryContextSwitchTo(previous);
    if (use_mirror)
        wrap_mirror_plan(plan, candidate, sql, &cost, comparison_cost);
}

static PlannedStmt *
plan_route_internal(Query *parse, const char *query_string, int cursor_options,
                    ParamListInfo params, ExplainState *explain)
{
    const PgDuckdbPrismExecutor *api = *executor_rendezvous;
    PrismQuery route = {0};
    MemoryContext candidate;
    MemoryContext previous;
    PlannedStmt *plan;
    PrismPlanningCandidate local;
    Query *remote_query;
    char *sql = NULL;
    const char *reason;
    bool use_cost = prism_cost_based_routing && !prism_require_mirror;

    if (!api || !session_allows_route() || (cursor_options & CURSOR_OPT_SCROLL) ||
        GetDatabaseEncoding() != PG_UTF8 || parse->commandType != CMD_SELECT)
    {
        check_required_mirror(parse, !api ? "the pg_duckdb routing adapter is unavailable" :
                              "the session or statement cannot use a mirror");
        return original_plan(parse, query_string, cursor_options, params, explain);
    }

    candidate = AllocSetContextCreate(CurrentMemoryContext, "pg_prism query candidate", ALLOCSET_SMALL_SIZES);
    previous = MemoryContextSwitchTo(candidate);
    remote_query = copyObject(parse);
    reason = prepare_candidate(&local, remote_query, &route, api);
    if (!reason && !use_cost && !route.deparse_at_execution &&
        (sql = api->deparse(remote_query, route.mirror_oids, local.numeric_targets)) == NULL)
        reason = "the statement could not be translated for DuckDB";
    if (reason)
    {
        MemoryContextSwitchTo(previous);
        MemoryContextDelete(candidate);
        check_required_mirror(parse, reason);
        if (!prism_require_mirror && !parse->hasModifyingCTE && !parse->hasRecursive && !parse->rowMarks)
            return plan_hybrid(parse, query_string, cursor_options, params, explain);
        return original_plan(parse, query_string, cursor_options, params, explain);
    }
    MemoryContextSwitchTo(previous);

    local.parse = parse;
    /* Keep the PostgreSQL permission list, dependencies and full fallback. */
    if (use_cost)
    {
        PrismPlanningCandidate *saved = planning_candidate;

        planning_candidate = &local;
        PG_TRY();
        {
            plan = prism_standard_plan(parse, query_string, cursor_options, params, explain);
            consider_whole_query(plan, &local, cursor_options, candidate);
        }
        PG_FINALLY();
        {
            planning_candidate = saved;
            MemoryContextDelete(candidate);
        }
        PG_END_TRY();
        return plan;
    }
    plan = prism_standard_plan(parse, query_string, cursor_options, params, explain);
    if (!wrap_mirror_plan(plan, &local, sql, NULL, 0))
        check_required_mirror(parse, "the query output cannot be returned by the mirror");
    MemoryContextDelete(candidate);
    return plan;
}

static PlannedStmt *
plan_route(Query *parse, const char *query_string, int cursor_options,
           ParamListInfo params
#if PG_VERSION_NUM >= 190000
           , ExplainState *explain
#endif
           )
{
#if PG_VERSION_NUM < 190000
    ExplainState *explain = NULL;
#endif
    bool saved = allow_hybrid_paths;
    PlannedStmt *plan;

    /* An SPI query planned inside another planner call has its own scope. */
    allow_hybrid_paths = false;
    PG_TRY();
    {
        plan = plan_route_internal(parse, query_string, cursor_options, params, explain);
    }
    PG_FINALLY();
    {
        allow_hybrid_paths = saved;
    }
    PG_END_TRY();
    return plan;
}

static char *
quack_sql(const char *sql, const PrismReadCredentials *credentials)
{
    unsigned char digest[PRISM_SIGNING_KEY_SIZE];
    char signature[2 * sizeof(digest) + 1];
    pg_hmac_ctx *hmac = pg_hmac_create(PG_SHA256);
    StringInfoData query;
    int rc;

    if (!hmac)
        elog(ERROR, "could not allocate a pg_prism query HMAC");
    rc = pg_hmac_init(hmac, credentials->signing_key, sizeof(credentials->signing_key)) ||
        pg_hmac_update(hmac, (const uint8 *) sql, strlen(sql)) ||
        pg_hmac_final(hmac, digest, sizeof(digest));
    pg_hmac_free(hmac);
    if (rc)
        elog(ERROR, "could not sign a pg_prism query");

    prism_hex_encode(signature, digest, sizeof(digest));
    initStringInfo(&query);
    appendStringInfo(&query, "SELECT * FROM quack_query('quack:127.0.0.1:%d', '/*prism:%s*/ ",
                     credentials->port, signature);
    for (const char *ch = sql; *ch; ch++)
    {
        if (*ch == '\'')
            appendStringInfoChar(&query, '\'');
        appendStringInfoChar(&query, *ch);
    }
    appendStringInfo(&query, "', token='%s')", credentials->token);
    return query.data;
}

static void
storage_batch_sql(StringInfo sql, const Oid *oids, int count)
{
    appendStringInfoString(sql, "SELECT source_oid, block_count * block_size FROM (");
    for (int i = 0; i < count; i++)
    {
        if (i != 0)
            appendStringInfoString(sql, " UNION ALL ");
        appendStringInfo(sql,
                         "SELECT %u::BIGINT AS source_oid, count(DISTINCT b) AS block_count "
                         "FROM (SELECT unnest(list_prepend(block_id, additional_block_ids)) AS b "
                         "FROM pragma_storage_info('prism_mirror.r_%u')) WHERE b >= 0",
                         oids[i], oids[i]);
    }
    appendStringInfoString(sql,
                           ") CROSS JOIN pragma_database_size() WHERE database_name = current_database()");
}

Datum
prism_table_storage(PG_FUNCTION_ARGS)
{
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    const PgDuckdbPrismExecutor *api = executor_rendezvous ? *executor_rendezvous : NULL;
    PrismReadCredentials credentials;
    CustomScanState scan = {0};
    StringInfoData sql;
    int count;
    Oid *oids;
    void *volatile remote = NULL;

    InitMaterializedSRF(fcinfo, 0);
    if (!api || !api->allowed())
        PG_RETURN_NULL();
    oids = prism_storage_sources(&credentials, &count);
    if (!count)
        PG_RETURN_NULL();

    initStringInfo(&sql);
    NodeSetTag(&scan, T_CustomScanState);
    scan.ss.ps.ps_ExprContext = CreateStandaloneExprContext();
    scan.ss.ss_ScanTupleSlot = MakeSingleTupleTableSlot(rsinfo->setDesc, &TTSOpsVirtual);
    PG_TRY();
    {
        for (int i = 0; i < count;)
        {
            int batch = Min(count - i, PRISM_STORAGE_BATCH_SIZE);
            TupleTableSlot *slot;
            char *request;

            resetStringInfo(&sql);
            storage_batch_sql(&sql, &oids[i], batch);
            request = quack_sql(sql.data, &credentials);
            remote = api->start(&scan, request);
            pfree(request);
            CHECK_FOR_INTERRUPTS();
            /* A mirror can be dropped or rebuilt after the status snapshot. */
            while (remote && api->fetch(remote, &slot) && !TupIsNull(slot))
            {
                tuplestore_puttupleslot(rsinfo->setResult, slot);
                CHECK_FOR_INTERRUPTS();
            }
            if (remote)
            {
                api->finish(remote);
                remote = NULL;
            }
            CHECK_FOR_INTERRUPTS();
            i += batch;
        }
    }
    PG_FINALLY();
    {
        if (remote)
            api->finish(remote);
        ExecDropSingleTupleTableSlot(scan.ss.ss_ScanTupleSlot);
        FreeExprContext(scan.ss.ps.ps_ExprContext, true);
    }
    PG_END_TRY();
    PG_RETURN_NULL();
}

static const char *
route_sql(PrismRouteScan *state, CustomScanState *node)
{
    const CustomScan *scan = castNode(CustomScan, node->ss.ps.plan);
    Node *statement = linitial(scan->custom_private);
    const char *sql;

    if (IsA(statement, String))
        return strVal(statement);
    else
    {
        PrismBindings bindings = {.params = node->ss.ps.state->es_param_list_info, .complete = true};
        Query *bound = castNode(Query, bind_parameter(statement, &bindings));

        sql = bindings.complete ?
            state->api->deparse(bound, lthird(scan->custom_private), lfourth(scan->custom_private)) : NULL;
        return sql ? sql + strspn(sql, " \t\r\n\f") : NULL;
    }
}

static Jsonb *
fetch_duckdb_plan(PrismRouteScan *state, CustomScanState *node, const char *sql,
                  const PrismReadCredentials *credentials, bool profile)
{
    const char *key_expected = profile ? "analyzed_plan" : "physical_plan";
    const char *command = profile ? "EXPLAIN (ANALYZE, FORMAT JSON)" : "EXPLAIN (FORMAT JSON)";
    char *request = quack_sql(psprintf("%s %s", command, sql), credentials);
    TupleDesc descriptor = CreateTemplateTupleDesc(2);
    CustomScanState plan_scan = {0};
    void *volatile remote = NULL;
    Jsonb *result = NULL;

    TupleDescInitEntry(descriptor, 1, "explain_key", TEXTOID, -1, 0);
    TupleDescInitEntry(descriptor, 2, "explain_value", TEXTOID, -1, 0);
    NodeSetTag(&plan_scan, T_CustomScanState);
    plan_scan.ss.ps.ps_ExprContext = node->ss.ps.ps_ExprContext;
    plan_scan.ss.ss_ScanTupleSlot = MakeSingleTupleTableSlot(descriptor, &TTSOpsVirtual);
    PG_TRY();
    {
        TupleTableSlot *slot;

        remote = state->api->start(&plan_scan, request);
        while (remote && state->api->fetch(remote, &slot) && !TupIsNull(slot))
        {
            bool is_null;
            Datum key = slot_getattr(slot, 1, &is_null);

            if (!is_null && strcmp(TextDatumGetCString(key), key_expected) == 0)
            {
                Datum json = slot_getattr(slot, 2, &is_null);

                if (!is_null)
                {
                    MemoryContext previous = MemoryContextSwitchTo(node->ss.ps.state->es_query_cxt);

                    result = DatumGetJsonbP(DirectFunctionCall1(jsonb_in, CStringGetDatum(TextDatumGetCString(json))));
                    MemoryContextSwitchTo(previous);
                }
                break;
            }
        }
        CHECK_FOR_INTERRUPTS();
    }
    PG_FINALLY();
    {
        if (remote)
            state->api->finish(remote);
        ExecDropSingleTupleTableSlot(plan_scan.ss.ss_ScanTupleSlot);
    }
    PG_END_TRY();
    return result;
}

static void
close_remote(void *arg)
{
    PrismRouteScan *state = arg;

    if (state->remote)
    {
        state->api->finish(state->remote);
        state->remote = NULL;
    }
}

static void
profile_duckdb_query(PrismRouteScan *state, CustomScanState *node, const char *sql,
                     const PrismReadCredentials *credentials)
{
    uint64 rows;

    /* Quack can execute during prepare. Submit the profiling statement only
     * once, even if the remote connection fails before returning its result. */
    state->duckdb_plan = fetch_duckdb_plan(state, node, sql, credentials, true);
    if (!state->duckdb_plan)
        ereport(ERROR, (errcode(ERRCODE_CONNECTION_FAILURE),
                        errmsg("pg_prism could not collect the DuckDB execution profile")));

    state->duckdb_profiled = prism_profile_rows(state->duckdb_plan, &rows);
    if (!state->duckdb_profiled)
    {
        /* DuckDB may evaluate a metadata-only result while planning and
         * return no profile. A plain EXPLAIN can still describe that plan. */
        pfree(state->duckdb_plan);
        state->duckdb_plan = fetch_duckdb_plan(state, node, sql, credentials, false);
        if (!state->duckdb_plan || !prism_materialized_plan_rows(state->duckdb_plan, &rows))
            ereport(ERROR, (errcode(ERRCODE_CONNECTION_FAILURE),
                            errmsg("pg_prism could not collect the DuckDB execution profile")));
    }
    if (node->ss.ps.instrument)
        InstrUpdateTupleCount(node->ss.ps.instrument, (double) rows);
}

static void
begin_route(CustomScanState *node, EState *estate, int eflags)
{
    PrismRouteScan *state = (PrismRouteScan *) node;
    CustomScan *scan = castNode(CustomScan, node->ss.ps.plan);
    PrismReadCredentials credentials;

    /* A profile-only request discards the operands needed by PG finalization. */
    state->profile_remote = profile_route && estate->es_plannedstmt->planTree == &scan->scan.plan &&
        !lfourth(scan->custom_private);
    state->api = *executor_rendezvous;
    if (scan->custom_plans)
    {
        state->heap = ExecInitNode(linitial(scan->custom_plans), estate, eflags);
        node->custom_ps = list_make1(state->heap);
    }
    else
    {
        state->heap = ExecInitNode(outerPlan(&scan->scan.plan), estate, eflags);
        outerPlanState(&node->ss.ps) = state->heap;
    }
    if (list_length(state->heap->plan->targetlist) != list_length(scan->scan.plan.targetlist))
        state->heap_filter = ExecInitJunkFilter(state->heap->plan->targetlist, NULL);
    foreach_node(TargetEntry, entry, scan->scan.plan.targetlist)
        if (entry->resjunk)
        {
            state->mirror_input = ExecInitExtraTupleSlot(estate,
                ExecCleanTypeFromTL(scan->scan.plan.targetlist), &TTSOpsVirtual);
            break;
        }
    state->cleanup.func = close_remote;
    state->cleanup.arg = state;
    MemoryContextRegisterResetCallback(estate->es_query_cxt, &state->cleanup);
    if (!can_start_route || (eflags & (EXEC_FLAG_BACKWARD | EXEC_FLAG_MARK)))
        state->fallback_reason = "the session or statement cannot use a mirror";
    else if (!state->api || !state->api->allowed())
        state->fallback_reason = "pg_duckdb execution is unavailable for this session";
    else
        state->fallback_reason = prism_read_credentials(lsecond(scan->custom_private), prism_max_lag_bytes,
                                                        prism_min_lsn, &credentials);
    if (!state->fallback_reason)
    {
        /*
         * The deparser temporarily sets DateStyle. Bind before ExecutorRun
         * enters parallel mode for a plan with a parallel Heap fallback.
         */
        state->sql = route_sql(state, node);
        if (!state->sql)
            state->fallback_reason = "the bound query could not be translated for DuckDB";
    }
    state->mirror = state->fallback_reason == NULL;
}

static TupleTableSlot *
exec_heap(PrismRouteScan *state)
{
    TupleTableSlot *slot = ExecProcNode(state->heap);

    if (state->heap_filter && !TupIsNull(slot))
        return ExecFilterJunk(state->heap_filter, slot);
    return slot;
}

static void
mark_cost_backend_warm(void)
{
    if (!prism_cost_backend_warm)
    {
        prism_cost_backend_warm = true;
        if (prism_cost_based_routing)
            ResetPlanCache();
    }
}

static void *
start_remote(PrismRouteScan *state, const char *request)
{
    if (state->mirror_input)
    {
        CustomScanState input = {0};

        NodeSetTag(&input, T_CustomScanState);
        input.ss.ps.ps_ExprContext = state->css.ss.ps.ps_ExprContext;
        input.ss.ss_ScanTupleSlot = state->mirror_input;
        return state->api->start(&input, request);
    }
    return state->api->start(&state->css, request);
}

static TupleTableSlot *
mirror_output(PrismRouteScan *state, TupleTableSlot *input)
{
    TupleTableSlot *slot = state->css.ss.ss_ScanTupleSlot;
    int source = 0;
    int target = 0;

    if (!state->mirror_input)
        return input;

    /*
     * Only the final path can use this scan. DuckDB has already applied
     * ORDER BY and LIMIT, so the executor only needs placeholders for
     * hidden sort keys. PostgreSQL drops them from the visible result.
     */
    ExecClearTuple(slot);
    slot_getallattrs(input);
    foreach_node(TargetEntry, entry, state->css.ss.ps.plan->targetlist)
    {
        slot->tts_values[target] = entry->resjunk ? (Datum) 0 : input->tts_values[source];
        slot->tts_isnull[target] = entry->resjunk || input->tts_isnull[source];
        if (!entry->resjunk)
            source++;
        target++;
    }
    return ExecStoreVirtualTuple(slot);
}

static TupleTableSlot *
exec_route(CustomScanState *node)
{
    PrismRouteScan *state = (PrismRouteScan *) node;
    CustomScan *scan = castNode(CustomScan, node->ss.ps.plan);
    TupleTableSlot *slot;

    if (!state->tried && state->mirror)
    {
        PrismReadCredentials credentials;

        state->tried = true;
        state->fallback_reason = prism_enabled || prism_require_mirror ?
            prism_read_credentials(lsecond(scan->custom_private), prism_max_lag_bytes,
                                   prism_min_lsn, &credentials) : "mirror routing is disabled";
        if (!state->fallback_reason)
        {
            MemoryContext scratch = AllocSetContextCreate(CurrentMemoryContext, "pg_prism remote SQL",
                                                          ALLOCSET_SMALL_SIZES);
            MemoryContext previous = MemoryContextSwitchTo(scratch);
            const char *sql = state->sql;

            if (sql && state->profile_remote)
            {
                /* Bind and check result types without running the query. The
                 * profiling request itself must only be sent once. */
                char *probe = psprintf("SELECT * FROM (%s) AS prism_profile_probe LIMIT 0", sql);
                void *bound = start_remote(state, quack_sql(probe, &credentials));

                if (bound)
                {
                    state->api->finish(bound);
                    profile_duckdb_query(state, node, sql, &credentials);
                    mark_cost_backend_warm();
                    MemoryContextSwitchTo(previous);
                    MemoryContextDelete(scratch);
                    return NULL;
                }
            }
            else if (sql)
            {
                char *request = quack_sql(sql, &credentials);

                MemoryContextSwitchTo(previous);
                state->remote = start_remote(state, request);
                if (state->remote)
                    mark_cost_backend_warm();
            }
            /* A failed profiling probe also leaves scratch current. */
            MemoryContextSwitchTo(previous);
            if (!state->remote)
                state->fallback_reason = sql ? "the remote mirror query could not start" :
                    "the bound query could not be translated for DuckDB";
            MemoryContextDelete(scratch);
        }
        CHECK_FOR_INTERRUPTS();
        state->mirror = state->remote != NULL;
    }

    if (!state->mirror)
    {
        if (prism_require_mirror)
            require_mirror_error(state->fallback_reason);
        return exec_heap(state);
    }
    if (!state->remote)
        return NULL;

    if (!state->api->fetch(state->remote, &slot))
    {
        CHECK_FOR_INTERRUPTS();
        close_remote(state);
        if (state->returned_row)
            ereport(ERROR, (errcode(ERRCODE_CONNECTION_FAILURE),
                            errmsg("pg_prism mirror query failed after returning rows")));
        state->mirror = false;
        state->fallback_reason = "the mirror query failed before returning rows";
        if (prism_require_mirror)
            require_mirror_error(state->fallback_reason);
        return exec_heap(state);
    }
    if (TupIsNull(slot))
    {
        close_remote(state);
        return NULL;
    }
    state->returned_row = true;
    return mirror_output(state, slot);
}

static void
end_route(CustomScanState *node)
{
    PrismRouteScan *state = (PrismRouteScan *) node;

    close_remote(state);
    if (state->heap_filter)
        ExecDropSingleTupleTableSlot(state->heap_filter->jf_resultSlot);
    ExecEndNode(state->heap);
}

static void
rescan_route(CustomScanState *node)
{
    PrismRouteScan *state = (PrismRouteScan *) node;

    close_remote(state);
    state->tried = false;
    state->returned_row = false;
    ExecReScan(state->heap);
}

static void
explain_route(CustomScanState *node, List *ancestors, ExplainState *es)
{
    PrismRouteScan *state = (PrismRouteScan *) node;
    CustomScan *scan = castNode(CustomScan, node->ss.ps.plan);
    Node *statement = linitial(scan->custom_private);

    ExplainPropertyText("Execution", state->mirror ? "Shared DuckDB via pg_duckdb and Quack" : "PostgreSQL Heap", es);
    if (es->costs && list_length(scan->custom_private) > 4)
    {
        List *estimate = list_nth(scan->custom_private, 4);

        ExplainPropertyText("Cost estimate", strVal(lfourth(estimate)), es);
        ExplainPropertyFloat("Estimated projected bytes", "bytes", floatVal(linitial(estimate)), 0, es);
        ExplainPropertyFloat("Estimated mirror time", "ms", floatVal(lsecond(estimate)), 3, es);
        ExplainPropertyFloat("Native total cost", NULL, floatVal(lthird(estimate)), 2, es);
        if (list_length(estimate) > 4)
        {
            ExplainPropertyFloat("Native comparison cost", NULL, floatVal(list_nth(estimate, 4)), 2, es);
            ExplainPropertyFloat("Estimated repeated heap tuples", NULL, floatVal(list_nth(estimate, 5)), 0, es);
        }
    }
    if (state->fallback_reason)
        ExplainPropertyText("Mirror fallback", state->fallback_reason, es);
    if (state->mirror && es->verbose && IsA(statement, String))
        ExplainPropertyText("Mirror SQL", strVal(statement), es);
    if (!state->mirror)
        return;
    if (lfourth(scan->custom_private))
        ExplainPropertyBool("PostgreSQL Numeric Finalization", true, es);

    if (!state->duckdb_plan)
    {
        PrismReadCredentials credentials;
        const char *reason = prism_read_credentials(lsecond(scan->custom_private), prism_max_lag_bytes,
                                                    prism_min_lsn, &credentials);

        if (!reason)
        {
            MemoryContext scratch = AllocSetContextCreate(CurrentMemoryContext, "pg_prism EXPLAIN SQL",
                                                          ALLOCSET_SMALL_SIZES);
            MemoryContext previous = MemoryContextSwitchTo(scratch);
            const char *sql = state->sql;

            if (sql)
                state->duckdb_plan = fetch_duckdb_plan(state, node, sql, &credentials, false);
            else
                reason = "the bound query could not be translated for DuckDB";
            MemoryContextSwitchTo(previous);
            MemoryContextDelete(scratch);
        }
        if (!state->duckdb_plan)
            ExplainPropertyText("DuckDB Plan Unavailable", reason ? reason : "the mirror did not return a plan", es);
    }
    if (state->duckdb_plan)
    {
        if (state->profile_remote && !state->duckdb_profiled)
            ExplainPropertyText("DuckDB Profile", "DuckDB materialized the result during planning", es);
        prism_explain_duckdb_plan(state->duckdb_plan, state->duckdb_profiled, es);
    }
}

static const CustomExecMethods route_exec = {
    .CustomName = PRISM_SCAN_NAME,
    .BeginCustomScan = begin_route,
    .ExecCustomScan = exec_route,
    .EndCustomScan = end_route,
    .ReScanCustomScan = rescan_route,
    .ExplainCustomScan = explain_route,
};

static Node *
create_route_state(CustomScan *scan)
{
    PrismRouteScan *state = palloc0_object(PrismRouteScan);

    NodeSetTag(state, T_CustomScanState);
    state->css.methods = &route_exec;
    return (Node *) state;
}

static void
start_with_route(QueryDesc *query, int eflags)
{
    bool saved = can_start_route;
    bool saved_profile = profile_route;
    CommandDest dest = query->dest->mydest;

    can_start_route = session_allows_route() &&
        (dest == DestRemote || dest == DestRemoteExecute || dest == DestNone || dest == DestExplainSerialize);
    profile_route = can_start_route && dest == DestNone && !(eflags & EXEC_FLAG_EXPLAIN_ONLY) &&
        ActivePortal && ActivePortal->commandTag == CMDTAG_EXPLAIN;
    PG_TRY();
    {
        if (previous_start)
            previous_start(query, eflags);
        else
            standard_ExecutorStart(query, eflags);
    }
    PG_FINALLY();
    {
        can_start_route = saved;
        profile_route = saved_profile;
    }
    PG_END_TRY();
}

static void
run_with_route(QueryDesc *query, ScanDirection direction, uint64 count)
{
    executor_depth++;
    PG_TRY();
    {
        if (previous_run)
            previous_run(query, direction, count);
        else
            standard_ExecutorRun(query, direction, count);
    }
    PG_FINALLY();
    {
        executor_depth--;
    }
    PG_END_TRY();
}

static void
assign_enable(bool enabled, void *extra)
{
    if (enabled != prism_enabled && IsUnderPostmaster && IsTransactionState())
        ResetPlanCache();
}

static void
assign_required(bool required, void *extra)
{
    if (required != prism_require_mirror && IsUnderPostmaster && IsTransactionState())
        ResetPlanCache();
}

static void
assign_cost_routing(bool enabled, void *extra)
{
    if (enabled != prism_cost_based_routing && IsUnderPostmaster && IsTransactionState())
        ResetPlanCache();
}

static void
assign_cost_parameter(double value, void *extra)
{
    if (prism_cost_based_routing && IsUnderPostmaster && IsTransactionState())
        ResetPlanCache();
}

static bool
check_min_lsn(char **setting, void **extra, GucSource source)
{
    bool invalid = false;
    XLogRecPtr lsn = InvalidXLogRecPtr;
    XLogRecPtr *parsed;

    if (*setting && **setting)
    {
#if PG_VERSION_NUM >= 190000
        ErrorSaveContext error = {.type = T_ErrorSaveContext};

        lsn = pg_lsn_in_safe(*setting, (Node *) &error);
        invalid = error.error_occurred;
#else
        lsn = pg_lsn_in_internal(*setting, &invalid);
#endif
    }
    if (invalid)
    {
        GUC_check_errdetail("Expected a PostgreSQL WAL position or an empty string.");
        return false;
    }
    parsed = guc_malloc(ERROR, sizeof(*parsed));
    *parsed = lsn;
    *extra = parsed;
    return true;
}

static void
assign_min_lsn(const char *setting, void *extra)
{
    prism_min_lsn = extra ? *(XLogRecPtr *) extra : InvalidXLogRecPtr;
}

void
prism_route_init(void)
{
#ifdef USE_ICU
    const bool has_icu = true;
#else
    const bool has_icu = false;
#endif

    DefineCustomBoolVariable("prism.icu_enabled", "Whether pg_prism was built with ICU support.",
                             NULL, &prism_icu_enabled, has_icu, PGC_INTERNAL, GUC_NOT_IN_SAMPLE,
                             NULL, NULL, NULL);
    DefineCustomBoolVariable("prism.enabled", "Allow queries to use asynchronous columnar mirrors.",
                             NULL, &prism_enabled, false, PGC_USERSET, 0, NULL, assign_enable, NULL);
    DefineCustomIntVariable("prism.max_lag_bytes", "Maximum source WAL lag for mirror queries, or -1 to allow any lag.",
                            NULL, &prism_max_lag_bytes, -1, -1, PG_INT32_MAX, PGC_USERSET, GUC_UNIT_BYTE, NULL, NULL, NULL);
    DefineCustomBoolVariable("prism.require_mirror", "Require a mirror for queries reading PostgreSQL user relations.",
                             NULL, &prism_require_mirror, false, PGC_USERSET, 0, NULL, assign_required, NULL);
    DefineCustomBoolVariable("prism.cost_based_routing", "Experimentally choose between PostgreSQL and mirrors using estimated costs.",
                             NULL, &prism_cost_based_routing, false, PGC_USERSET, 0, NULL, assign_cost_routing, NULL);
    DefineCustomRealVariable("prism.cost_pg_units_per_ms", "PostgreSQL cost units per millisecond for the mirror estimate.",
                             NULL, &prism_cost_pg_units_per_ms, 1000, 0.001, 1e9,
                             PGC_USERSET, 0, NULL, assign_cost_parameter, NULL);
    DefineCustomRealVariable("prism.cost_pg_index_heap_tuple_us", "Time per estimated index-to-heap tuple for routing queries with scalar InitPlans.",
                             NULL, &prism_cost_pg_index_heap_tuple_us, 0.35, 0, 1000,
                             PGC_USERSET, 0, NULL, assign_cost_parameter, NULL);
    DefineCustomRealVariable("prism.cost_warm_startup_ms", "Estimated mirror startup time after the first use in this backend.",
                             NULL, &prism_cost_warm_startup_ms, 4, 0, 60000,
                             PGC_USERSET, GUC_UNIT_MS, NULL, assign_cost_parameter, NULL);
    DefineCustomRealVariable("prism.cost_cold_startup_ms", "Estimated first mirror startup time in a PostgreSQL backend.",
                             NULL, &prism_cost_cold_startup_ms, 70, 0, 60000,
                             PGC_USERSET, GUC_UNIT_MS, NULL, assign_cost_parameter, NULL);
    DefineCustomStringVariable("prism.min_lsn", "Minimum WAL position for mirror execution.",
                               NULL, &prism_min_lsn_setting, "", PGC_USERSET, 0, check_min_lsn, assign_min_lsn, NULL);
    executor_rendezvous = find_rendezvous_variable("pg_duckdb.prism_executor_v11");
    RegisterCustomScanMethods(&route_methods);
    previous_planner = planner_hook;
    planner_hook = plan_route;
    previous_upper_paths = create_upper_paths_hook;
    create_upper_paths_hook = add_costed_path;
    previous_rel_paths = set_rel_pathlist_hook;
    set_rel_pathlist_hook = add_hybrid_path;
    previous_start = ExecutorStart_hook;
    ExecutorStart_hook = start_with_route;
    previous_run = ExecutorRun_hook;
    ExecutorRun_hook = run_with_route;
}
