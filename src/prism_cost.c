#include "postgres.h"

#include <math.h>

#include "access/sysattr.h"
#include "access/table.h"
#include "miscadmin.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "optimizer/plancat.h"
#include "parser/parse_relation.h"
#include "parser/parsetree.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"

#include "pg_prism.h"
#include "prism_cost.h"

/*
 * Approximate warm-cache rates from the 10-thread single-table benchmarks.
 * Scan bandwidth is in projected logical bytes per millisecond. It folds
 * compression and vectorized decoding into a single rate and therefore uses
 * the widths of the referenced columns, never the width of a Heap page.
 */
#define PRISM_VECTOR_ROWS 2048
#define PRISM_SCAN_BYTES_PER_MS 60000000.0
#define PRISM_SCAN_MS_PER_VECTOR 0.000035
#define PRISM_FILTER_MS_PER_ROW 0.00000014
#define PRISM_LIKE_MS_PER_ROW 0.000010
#define PRISM_REGEX_MS_PER_ROW 0.000085
#define PRISM_JOIN_MEMBERSHIP_SETUP_MS 0.85
#define PRISM_AGG_MS_PER_ROW 0.000000022
#define PRISM_GROUP_MS_PER_ROW 0.00000040
#define PRISM_JOIN_MS_PER_ROW 0.000002
#define PRISM_SORT_MS_PER_COMPARISON 0.0000025
#define PRISM_RESULT_MS_PER_ROW 0.0006
#define PRISM_RESULT_BYTES_PER_MS 500000.0
#define PRISM_REFERENCE_THREADS 10
#define PRISM_SUBQUERY_SETUP_MS 1.25

typedef struct PrismExpressionWork
{
    double ms_per_row;
    int memberships;
} PrismExpressionWork;

static bool
expression_cost(Node *node, PrismExpressionWork *work)
{
    if (!node)
        return false;
    if (IsA(node, OpExpr))
    {
        Oid function = castNode(OpExpr, node)->opfuncid;

        if (function == F_TEXTLIKE || function == F_TEXTNLIKE || function == F_TEXTICLIKE)
            work->ms_per_row += PRISM_LIKE_MS_PER_ROW;
    }
    else if (IsA(node, FuncExpr) && castNode(FuncExpr, node)->funcid == F_REGEXP_REPLACE_TEXT_TEXT_TEXT)
        work->ms_per_row += PRISM_REGEX_MS_PER_ROW;
    else if (IsA(node, ScalarArrayOpExpr))
        work->memberships++;
    return expression_tree_walker(node, expression_cost, work);
}

static double
attribute_width(Oid oid, AttrNumber attnum)
{
    int32 width = get_attavgwidth(oid, attnum);

    if (width <= 0)
    {
        Oid type;
        Oid collation;
        int32 typmod;

        get_atttypetypmodcoll(oid, attnum, &type, &typmod, &collation);
        width = get_typavgwidth(type, typmod);
    }
    return Max(width, 1);
}

static double
projected_width(PlannerInfo *root, RelOptInfo *rel, Index rti)
{
    Oid oid = planner_rt_fetch(rti, root)->relid;
    Bitmapset *columns = NULL;
    double width = 0;
    int member = -1;

    /* Include filter columns even when they are omitted from the output. */
    pull_varattnos((Node *) rel->reltarget->exprs, rti, &columns);
    foreach_node(RestrictInfo, restriction, rel->baserestrictinfo)
        pull_varattnos((Node *) restriction->clause, rti, &columns);
    foreach_node(RestrictInfo, restriction, rel->joininfo)
        pull_varattnos((Node *) restriction->clause, rti, &columns);

    while ((member = bms_next_member(columns, member)) >= 0)
    {
        AttrNumber attnum = member + FirstLowInvalidHeapAttributeNumber;
        int32 attr_width;

        if (attnum <= 0 || attnum > rel->max_attr)
            continue;
        attr_width = rel->attr_widths[attnum - rel->min_attr];
        width += attr_width > 0 ? attr_width : attribute_width(oid, attnum);
    }
    bms_free(columns);
    return width;
}

static double
sort_cost(double rows, double limit_tuples)
{
    double retained_rows = rows;

    /* Small LIMIT plus OFFSET can use DuckDB's bounded Top-N. */
    if (limit_tuples > 0 && (limit_tuples <= 5000 || limit_tuples <= rows * 0.007))
        retained_rows = Min(rows, limit_tuples);
    return PRISM_SORT_MS_PER_COMPARISON * rows * log2(Max(2.0, retained_rows));
}

static double
thread_scale(void)
{
    /* A smaller configured pool reduces the throughput used for costing. */
    if (prism_duckdb_threads > 0 && prism_duckdb_threads < PRISM_REFERENCE_THREADS)
        return (double) PRISM_REFERENCE_THREADS / prism_duckdb_threads;
    return 1;
}

static double
transfer_cost(double rows, int width)
{
    return rows * (PRISM_RESULT_MS_PER_ROW + width / PRISM_RESULT_BYTES_PER_MS);
}

bool
prism_estimate_cost(PlannerInfo *root, const Path *native, double limit_tuples,
                    double setup_ms, PrismCost *cost)
{
    Query *query = root->parse;
    double vectors = 0;
    double input_rows = 0;
    double operator_ms = 0;
    double filter_ms = 0;
    PrismExpressionWork projection = {0};
    double scan_ms;
    double result_ms;
    double scale = thread_scale();
    int rti = -1;
    int relations = 0;
    bool group = query->groupClause || query->distinctClause;
    bool blocking = group || query->hasAggs || query->sortClause;

    *cost = (PrismCost) {0};
    while ((rti = bms_next_member(root->all_baserels, rti)) >= 0)
    {
        RelOptInfo *rel = root->simple_rel_array[rti];
        double rows;
        PrismExpressionWork filter = {.ms_per_row = PRISM_FILTER_MS_PER_ROW};

        if (!rel || planner_rt_fetch(rti, root)->rtekind != RTE_RELATION)
            return false;
        rows = Max(rel->tuples, rel->rows);
        /* Only actual mirror row-group bounds could justify pruning here. */
        cost->projected_bytes += rows * projected_width(root, rel, rti);
        vectors += ceil(rows / PRISM_VECTOR_ROWS);
        if (rel->baserestrictinfo)
        {
            foreach_node(RestrictInfo, restriction, rel->baserestrictinfo)
                expression_cost((Node *) restriction->clause, &filter);
            filter_ms += rows * filter.ms_per_row;
        }
        foreach_node(RestrictInfo, restriction, rel->joininfo)
            if (restriction->orclause &&
                bms_next_member(restriction->required_relids, -1) == rti)
            {
                PrismExpressionWork join_filter = {0};

                /*
                 * IN lists in a cross-table OR can become separate MARK
                 * joins in DuckDB, with startup work even for few matches.
                 * Charge each restriction once across its input relations.
                 */
                expression_cost((Node *) restriction->clause, &join_filter);
                setup_ms += join_filter.memberships * PRISM_JOIN_MEMBERSHIP_SETUP_MS;
            }
        input_rows += rel->rows;
        relations++;
    }
    if (!relations)
        return false;

    if (relations > 1)
    {
        RelOptInfo *join = find_join_rel(root, root->all_query_rels);

        if (!join)
            return false;
        operator_ms += PRISM_JOIN_MS_PER_ROW * (input_rows + join->rows);
        input_rows = join->rows;
        blocking = true; /* Allow for building a hash table before output. */
    }
    if (query->hasAggs)
        operator_ms += PRISM_AGG_MS_PER_ROW * input_rows * Max(1, list_length(root->agginfos));
    if (group)
        operator_ms += PRISM_GROUP_MS_PER_ROW * input_rows;
    expression_cost((Node *) root->processed_tlist, &projection);
    operator_ms += projection.ms_per_row * input_rows;
    if (query->sortClause)
    {
        double sort_rows = IsA(native, LimitPath) ?
            castNode(LimitPath, native)->subpath->rows : native->rows;
        if (sort_rows > 1)
            operator_ms += sort_cost(sort_rows, query->limitOption == LIMIT_OPTION_COUNT ? limit_tuples : -1);
    }

    scan_ms = cost->projected_bytes / PRISM_SCAN_BYTES_PER_MS +
        vectors * PRISM_SCAN_MS_PER_VECTOR + filter_ms;
    result_ms = transfer_cost(native->rows, native->pathtarget->width);
    cost->total_ms = setup_ms + (scan_ms + operator_ms) * scale + result_ms;
    cost->startup_ms = setup_ms + (blocking ? scan_ms + operator_ms :
        scan_ms / Max(1.0, vectors)) * scale;
    return isfinite(cost->total_ms);
}

typedef struct PrismStatementWork
{
    double projected_bytes;
    double vectors;
    int scopes;
} PrismStatementWork;

static bool
estimate_statement_sources(Node *node, PrismStatementWork *work)
{
    if (!node)
        return false;
    if (IsA(node, Query))
    {
        Query *query = castNode(Query, node);

        work->scopes++;
        foreach_node(RangeTblEntry, rte, query->rtable)
        {
            RTEPermissionInfo *permissions;
            Relation relation;
            BlockNumber pages;
            double rows;
            double all_visible;
            double width = 0;
            int member = -1;

            if (rte->rtekind != RTE_RELATION)
                continue;
            if (!rte->perminfoindex)
                return true;
            permissions = getRTEPermissionInfo(query->rteperminfos, rte);
            while ((member = bms_next_member(permissions->selectedCols, member)) >= 0)
            {
                AttrNumber attnum = member + FirstLowInvalidHeapAttributeNumber;

                if (attnum <= 0)
                    return true;
                width += attribute_width(rte->relid, attnum);
            }

            /* The original query already holds the relation lock. */
            relation = table_open(rte->relid, NoLock);
            estimate_rel_size(relation, NULL, &pages, &rows, &all_visible);
            table_close(relation, NoLock);
            work->projected_bytes += rows * width;
            work->vectors += ceil(rows / PRISM_VECTOR_ROWS);
        }
        return query_tree_walker(query, estimate_statement_sources, work, QTW_IGNORE_JOINALIASES);
    }
    return expression_tree_walker(node, estimate_statement_sources, work);
}

static double
statement_operator_cost(const Plan *plan, double *index_heap_rows, Bitmapset **scalar_initplans)
{
    double left_rows;
    double right_rows;
    double cost;
    PrismExpressionWork filter = {0};
    PrismExpressionWork projection = {0};
    List *children = NIL;
    ListCell *lc;

    if (!plan)
        return 0;
    check_stack_depth();
    if (scalar_initplans)
        foreach_node(SubPlan, init, plan->initPlan)
            if (init->subLinkType == EXPR_SUBLINK && !init->parParam)
                *scalar_initplans = bms_add_member(*scalar_initplans, init->plan_id);
    left_rows = plan->lefttree ? plan->lefttree->plan_rows : 0;
    right_rows = plan->righttree ? plan->righttree->plan_rows : 0;
    expression_cost((Node *) plan->qual, &filter);
    expression_cost((Node *) plan->targetlist, &projection);
    cost = filter.ms_per_row * Max(plan->plan_rows, left_rows + right_rows) +
        projection.ms_per_row * Max(plan->plan_rows, left_rows);
    if (IsA(plan, Agg))
    {
        const Agg *agg = (const Agg *) plan;

        cost += left_rows * (PRISM_AGG_MS_PER_ROW +
                            (agg->numCols ? PRISM_GROUP_MS_PER_ROW : 0));
    }
    else if (IsA(plan, HashJoin) || IsA(plan, NestLoop) || IsA(plan, MergeJoin))
    {
        cost += PRISM_JOIN_MS_PER_ROW * (left_rows + right_rows + plan->plan_rows);
        /*
         * Count repeated index-to-heap tuples under a parameterized nested
         * loop. Index-only scans and memoized inputs have different costs.
         */
        if (IsA(plan, NestLoop) && ((const NestLoop *) plan)->nestParams &&
            plan->righttree && IsA(plan->righttree, IndexScan))
            *index_heap_rows += left_rows * right_rows;
    }
    else if (IsA(plan, SubqueryScan))
        cost += statement_operator_cost(((const SubqueryScan *) plan)->subplan,
                                        index_heap_rows, scalar_initplans);
    else if (IsA(plan, Append))
        children = ((const Append *) plan)->appendplans;
    else if (IsA(plan, MergeAppend))
        children = ((const MergeAppend *) plan)->mergeplans;
    foreach(lc, children)
        cost += statement_operator_cost(lfirst(lc), index_heap_rows, scalar_initplans);
    cost += statement_operator_cost(plan->lefttree, index_heap_rows, scalar_initplans);
    cost += statement_operator_cost(plan->righttree, index_heap_rows, scalar_initplans);
    return cost;
}

bool
prism_estimate_statement_cost(Query *query, const PlannedStmt *native, double setup_ms,
                              PrismCost *cost)
{
    PrismStatementWork work = {0};
    const Plan *plan = native->planTree;
    double operator_ms;
    double scan_ms;
    double main_heap_rows = 0;
    double init_heap_rows = 0;
    Bitmapset *scalar_initplans = NULL;
    ListCell *lc;

    if (estimate_statement_sources((Node *) query, &work))
        return false;

    /*
     * Count each occurrence of a source in the SQL, and use native estimates
     * of operator inputs as work hints. In particular, do not multiply a
     * correlated subplan by PG's loop count: DuckDB can decorrelate it.
     */
    operator_ms = statement_operator_cost(plan, &main_heap_rows, &scalar_initplans);
    foreach(lc, native->subplans)
    {
        double heap_rows = 0;

        operator_ms += statement_operator_cost(lfirst(lc), &heap_rows, NULL);
        if (bms_is_member(foreach_current_index(lc) + 1, scalar_initplans))
            init_heap_rows += heap_rows;
    }
    bms_free(scalar_initplans);
    /* This calibration is for scalar InitPlans which themselves probe Heap. */
    cost->native_index_heap_rows = init_heap_rows > 0 ? main_heap_rows + init_heap_rows : 0;
    if (query->sortClause)
    {
        bool limited = IsA(plan, Limit) && plan->lefttree;
        double rows = limited ? plan->lefttree->plan_rows : plan->plan_rows;
        double retained = limited && !query->limitOffset && IsA(query->limitCount, Const) ?
            plan->plan_rows : -1;

        operator_ms += sort_cost(rows, retained);
    }

    scan_ms = work.projected_bytes / PRISM_SCAN_BYTES_PER_MS +
        work.vectors * PRISM_SCAN_MS_PER_VECTOR;
    cost->projected_bytes = work.projected_bytes;
    cost->startup_ms = setup_ms + Max(0, work.scopes - 1) * PRISM_SUBQUERY_SETUP_MS +
        (scan_ms + operator_ms) * thread_scale();
    cost->total_ms = cost->startup_ms + transfer_cost(plan->plan_rows, plan->plan_width);
    return isfinite(cost->total_ms);
}
