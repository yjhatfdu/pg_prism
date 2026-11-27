#include "postgres.h"

#include "access/table.h"
#include "access/transam.h"
#include "access/xact.h"
#include "catalog/catalog.h"
#include "catalog/pg_type_d.h"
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
#include "optimizer/planner.h"
#include "parser/parse_oper.h"
#include "tcop/dest.h"
#include "tcop/pquery.h"
#include "utils/builtins.h"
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
#include "utils/tuplestore.h"

#include "pg_prism.h"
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
    bool has_parameters;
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
    char *(*deparse)(Query *, List *, List *);
    void *(*start)(CustomScanState *, const char *);
    bool (*fetch)(void *, TupleTableSlot **);
    void (*finish)(void *);
} PgDuckdbPrismExecutor;

typedef struct PrismRouteScan
{
    CustomScanState css;
    PlanState *heap;
    JunkFilter *heap_filter;
    MemoryContextCallback cleanup;
    const PgDuckdbPrismExecutor *api;
    const char *fallback_reason;
    void *remote;
    Jsonb *duckdb_plan;
    bool profile_remote;
    bool duckdb_profiled;
    bool tried;
    bool mirror;
    bool returned_row;
} PrismRouteScan;

static bool prism_enabled;
static bool prism_require_mirror;
static int prism_max_lag_bytes;
static char *prism_min_lsn_setting;
static XLogRecPtr prism_min_lsn;
static planner_hook_type previous_planner;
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

    if (operator >= FirstGenbkiObjectId)
        return false;
    name = get_opname(operator);
    if (!name)
        return false;
    if (strcmp(name, "=") == 0 || strcmp(name, "<>") == 0)
        return (text_type(left) && text_type(right) && compatible_collation(collation, false)) ||
            (integer_type(left) && integer_type(right)) ||
            (left == right && value_type(left) && !text_type(left));
    if (strcmp(name, "<") != 0 && strcmp(name, "<=") != 0 &&
        strcmp(name, ">") != 0 && strcmp(name, ">=") != 0)
        return false;
    if (text_type(left) && text_type(right))
        return compatible_collation(collation, true);
    return (integer_type(left) && integer_type(right)) ||
        (left == right && (left == NUMERICOID || left == DATEOID ||
                           left == TIMESTAMPOID || left == TIMESTAMPTZOID));
}

static bool
comparison_expression_supported(OpExpr *expression)
{
    return list_length(expression->args) == 2 &&
        comparison_supported(expression->opno, exprType(linitial(expression->args)),
                             exprType(lsecond(expression->args)), expression->inputcollid);
}

static bool
operator_supported(OpExpr *op)
{
    Oid function;
    Oid left;
    Oid right;
    const char *name;

    /* A user-defined operator can reuse the name of a built-in operator. */
    if (op->opno >= FirstGenbkiObjectId || list_length(op->args) != 2)
        return false;
    function = get_opcode(op->opno);
    left = exprType(linitial(op->args));
    right = exprType(lsecond(op->args));
    if (op->opresulttype == BOOLOID)
    {
        if (function == F_TEXTLIKE || function == F_TEXTNLIKE)
            return compatible_collation(op->inputcollid, false);
        return comparison_expression_supported(op);
    }
    if (function == F_NUMERIC_ADD || function == F_NUMERIC_SUB || function == F_NUMERIC_MUL ||
        function == F_TEXTCAT)
        return true;
    if (!integer_type(left) || !integer_type(right) || !integer_type(op->opresulttype))
        return false;
    name = get_opname(op->opno);
    return name && (strcmp(name, "+") == 0 || strcmp(name, "-") == 0 || strcmp(name, "*") == 0);
}

static bool
aggregate_supported(Oid function, Oid collation)
{
    switch (function)
    {
        case F_COUNT_ANY:
        case F_COUNT_:
        case F_SUM_INT8:
        case F_SUM_INT4:
        case F_SUM_INT2:
        case F_MIN_INT8:
        case F_MIN_INT4:
        case F_MIN_INT2:
        case F_MAX_INT8:
        case F_MAX_INT4:
        case F_MAX_INT2:
        case F_SUM_NUMERIC:
        case F_MIN_NUMERIC:
        case F_MAX_NUMERIC:
        case F_MIN_DATE:
        case F_MAX_DATE:
        case F_MIN_TIMESTAMP:
        case F_MAX_TIMESTAMP:
        case F_MIN_TIMESTAMPTZ:
        case F_MAX_TIMESTAMPTZ:
        case F_BOOL_AND:
        case F_BOOL_OR:
            return true;
        case F_MIN_TEXT:
        case F_MAX_TEXT:
            return compatible_collation(collation, true);
        default:
            return false;
    }
}

static bool
scalar_function_supported(FuncExpr *function)
{
    switch (function->funcid)
    {
        case F_INT8_INT4:
        case F_INT8_INT2:
        case F_INT4_INT8:
        case F_INT4_INT2:
        case F_INT2_INT8:
        case F_INT2_INT4:
        case F_NUMERIC_INT2:
        case F_NUMERIC_INT4:
        case F_NUMERIC_INT8:
            return true;
        case F_EXTRACT_TEXT_DATE:
        {
            Node *field = linitial(function->args);

            return IsA(field, Const) && !castNode(Const, field)->constisnull &&
                pg_strcasecmp(TextDatumGetCString(castNode(Const, field)->constvalue), "year") == 0;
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
        default:
            return false;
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
numeric_output(Node *expression)
{
    if (IsA(expression, OpExpr))
        return get_opcode(castNode(OpExpr, expression)->opno) == F_NUMERIC_DIV;
    if (IsA(expression, Aggref))
    {
        Oid function = castNode(Aggref, expression)->aggfnoid;

        return function == F_AVG_NUMERIC || function == F_AVG_INT2 ||
            function == F_AVG_INT4 || function == F_AVG_INT8;
    }
    return false;
}

static void
allow_numeric_averages(Node *node, PrismQuery *route)
{
    check_stack_depth();
    if (IsA(node, Aggref))
    {
        Aggref *agg = castNode(Aggref, node);

        if (agg->aggfnoid == F_AVG_NUMERIC && list_length(agg->args) == 1)
        {
            Expr *arg = linitial_node(TargetEntry, agg->args)->expr;

            /* A fixed input scale makes DuckDB SUM's scale match PG's. */
            if (IsA(arg, Var) && castNode(Var, arg)->vartypmod >= VARHDRSZ)
                route->numeric_averages = lappend(route->numeric_averages, agg);
        }
    }
    else if (IsA(node, OpExpr))
    {
        OpExpr *op = castNode(OpExpr, node);
        Oid function = get_opcode(op->opno);

        if (function == F_NUMERIC_ADD || function == F_NUMERIC_SUB || function == F_NUMERIC_MUL)
            foreach_ptr(Node, arg, op->args)
                allow_numeric_averages(arg, route);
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
    if (!rte->alias)
        rte->alias = makeAlias(rte->eref->aliasname, NIL);
    rte->inh = true;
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
                query->groupingSets || query->hasDistinctOn ||
                query->limitOption == LIMIT_OPTION_WITH_TIES ||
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
                    window->startOffset || window->endOffset ||
                    window->frameOptions & (FRAMEOPTION_EXCLUDE_CURRENT_ROW |
                                            FRAMEOPTION_EXCLUDE_GROUP | FRAMEOPTION_EXCLUDE_TIES))
                    return true;
            }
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
            if (!value_type(exprType((Node *) castNode(TargetEntry, node)->expr)))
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
            route->has_parameters = true;
            return parameter->paramkind != PARAM_EXTERN || !value_type(parameter->paramtype);
        }
        case T_SortGroupClause:
            return false; /* Checked against its owning target list. */
        case T_OpExpr:
            if (!operator_supported(castNode(OpExpr, node)) && !list_member_ptr(route->numeric_outputs, node))
                return true;
            allow_comparison_averages(castNode(OpExpr, node), route);
            break;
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
            if (!scalar_function_supported(castNode(FuncExpr, node)))
                return true;
            break;
        case T_Aggref:
        {
            Aggref *agg = castNode(Aggref, node);

            if ((!aggregate_supported(agg->aggfnoid, agg->inputcollid) &&
                 !list_member_ptr(route->numeric_outputs, node) &&
                 !list_member_ptr(route->numeric_averages, node)) || agg->aggorder || agg->aggdirectargs ||
                !sort_groups_supported(agg->aggdistinct, agg->args, false))
                return true;
            break;
        }
        case T_WindowFunc:
        {
            WindowFunc *window = castNode(WindowFunc, node);

            if (window->winagg ? !aggregate_supported(window->winfnoid, window->inputcollid) :
                (window->winfnoid != F_ROW_NUMBER && window->winfnoid != F_RANK_ &&
                 window->winfnoid != F_DENSE_RANK_))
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
            break;
        default:
            return true;
    }
    return expression_tree_walker(node, route_unsupported, route);
}

static PlannedStmt *
original_plan(Query *parse, const char *query_string, int cursor_options,
              ParamListInfo params, ExplainState *explain)
{
    if (previous_planner)
        return previous_planner(parse, query_string, cursor_options, params, explain);
    return standard_planner(parse, query_string, cursor_options, params, explain);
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

static PlannedStmt *
plan_route(Query *parse, const char *query_string, int cursor_options,
           ParamListInfo params, ExplainState *explain)
{
    const PgDuckdbPrismExecutor *api = *executor_rendezvous;
    PrismQuery route = {0};
    MemoryContext candidate;
    MemoryContext previous;
    PlannedStmt *plan;
    CustomScan *scan;
    Query *remote_query;
    char *sql = NULL;
    const char *reason = NULL;
    List *output = NIL;
    List *scan_tlist = NIL;
    List *numeric_targets = NIL;
    ListCell *lc;
    int max_node_id;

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
    /* PG finishes projected averages/division with the original result scale. */
    foreach_node(TargetEntry, entry, remote_query->targetList)
        if (!entry->resjunk && !entry->ressortgroupref && numeric_output((Node *) entry->expr))
        {
            route.numeric_outputs = lappend(route.numeric_outputs, entry->expr);
            numeric_targets = lappend_int(numeric_targets, entry->resno);
        }
    if (route_unsupported((Node *) remote_query, &route) || !route.sources)
        reason = "the statement is not eligible for mirror execution";
    else if (!prism_sources_known(route.sources))
        reason = "a source has no available mirror registration";
    else if (!api->allowed())
        reason = "this role cannot execute through pg_duckdb";
    else if (!route.has_parameters && (sql = api->deparse(remote_query, route.mirror_oids, numeric_targets)) == NULL)
        reason = "the statement could not be translated for DuckDB";
    if (reason)
    {
        MemoryContextSwitchTo(previous);
        MemoryContextDelete(candidate);
        check_required_mirror(parse, reason);
        return original_plan(parse, query_string, cursor_options, params, explain);
    }
    MemoryContextSwitchTo(previous);

    /* Keep the PostgreSQL permission list, dependencies and full fallback. */
    plan = standard_planner(parse, query_string, cursor_options, params, explain);
    if (!route_output(remote_query->targetList, plan->planTree->targetlist, &output, &scan_tlist))
    {
        MemoryContextDelete(candidate);
        check_required_mirror(parse, "the query output cannot be returned by the mirror");
        return plan;
    }

    scan = makeNode(CustomScan);
    scan->methods = &route_methods;
    scan->custom_private = copyObject(list_make4(
        route.has_parameters ? (Node *) remote_query : (Node *) makeString(sql + strspn(sql, " \t\r\n\f")),
        route.sources, route.mirror_oids, numeric_targets));
    scan->custom_scan_tlist = scan_tlist;
    scan->scan.plan.lefttree = plan->planTree;
    scan->scan.plan.targetlist = output;
    max_node_id = largest_node_id(plan->planTree);
    foreach(lc, plan->subplans)
    {
        int subplan_id = largest_node_id(lfirst(lc));

        max_node_id = Max(max_node_id, subplan_id);
    }
    scan->scan.plan.plan_node_id = max_node_id + 1;
    scan->scan.plan.plan_rows = plan->planTree->plan_rows;
    scan->scan.plan.plan_width = plan->planTree->plan_width;
    scan->scan.plan.startup_cost = plan->planTree->startup_cost;
    scan->scan.plan.total_cost = plan->planTree->total_cost;
    plan->planTree = &scan->scan.plan;
    MemoryContextDelete(candidate);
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
    state->heap = ExecInitNode(outerPlan(&scan->scan.plan), estate, eflags);
    outerPlanState(&node->ss.ps) = state->heap;
    if (list_length(state->heap->plan->targetlist) != list_length(scan->scan.plan.targetlist))
        state->heap_filter = ExecInitJunkFilter(state->heap->plan->targetlist, NULL);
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
            const char *sql = route_sql(state, node);

            if (sql && state->profile_remote)
            {
                profile_duckdb_query(state, node, sql, &credentials);
                MemoryContextSwitchTo(previous);
                MemoryContextDelete(scratch);
                return NULL;
            }
            if (sql)
            {
                char *request = quack_sql(sql, &credentials);

                MemoryContextSwitchTo(previous);
                state->remote = state->api->start(node, request);
            }
            else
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
    return slot;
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
            const char *sql = route_sql(state, node);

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

static bool
check_min_lsn(char **setting, void **extra, GucSource source)
{
    ErrorSaveContext error = {.type = T_ErrorSaveContext};
    XLogRecPtr lsn = InvalidXLogRecPtr;
    XLogRecPtr *parsed;

    if (*setting && **setting)
        lsn = pg_lsn_in_safe(*setting, (Node *) &error);
    if (error.error_occurred)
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
    DefineCustomBoolVariable("prism.enabled", "Allow queries to use asynchronous columnar mirrors.",
                             NULL, &prism_enabled, false, PGC_USERSET, 0, NULL, assign_enable, NULL);
    DefineCustomIntVariable("prism.max_lag_bytes", "Maximum source WAL lag for mirror queries, or -1 to allow any lag.",
                            NULL, &prism_max_lag_bytes, -1, -1, PG_INT32_MAX, PGC_USERSET, GUC_UNIT_BYTE, NULL, NULL, NULL);
    DefineCustomBoolVariable("prism.require_mirror", "Require a mirror for queries reading PostgreSQL user relations.",
                             NULL, &prism_require_mirror, false, PGC_USERSET, 0, NULL, assign_required, NULL);
    DefineCustomStringVariable("prism.min_lsn", "Minimum WAL position for mirror execution.",
                               NULL, &prism_min_lsn_setting, "", PGC_USERSET, 0, check_min_lsn, assign_min_lsn, NULL);
    executor_rendezvous = find_rendezvous_variable("pg_duckdb.prism_executor_v5");
    RegisterCustomScanMethods(&route_methods);
    previous_planner = planner_hook;
    planner_hook = plan_route;
    previous_start = ExecutorStart_hook;
    ExecutorStart_hook = start_with_route;
    previous_run = ExecutorRun_hook;
    ExecutorRun_hook = run_with_route;
}
