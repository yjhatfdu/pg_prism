#include "postgres.h"

#include "access/sysattr.h"
#include "access/transam.h"
#include "catalog/pg_aggregate.h"
#include "catalog/pg_class.h"
#include "catalog/pg_constraint.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_type_d.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/clauses.h"
#include "optimizer/optimizer.h"
#include "parser/parse_oper.h"
#include "parser/parse_relation.h"
#include "parser/parsetree.h"
#include "rewrite/rewriteManip.h"
#include "utils/fmgroids.h"
#include "utils/lsyscache.h"

#include "pg_prism.h"

static bool
relation_var_at_join(Node *node, Index rti, Index nullable_join)
{
    Var *var;

    if (!node || !IsA(node, Var))
        return false;
    var = castNode(Var, node);
    return var->varno == rti && var->varlevelsup == 0 && var->varattno > 0 &&
        (bms_is_empty(var->varnullingrels) ||
         (nullable_join && bms_membership(var->varnullingrels) == BMS_SINGLETON &&
          bms_is_member(nullable_join, var->varnullingrels)));
}

static bool
relation_var(Node *node, Index rti)
{
    return relation_var_at_join(node, rti, 0);
}

static RangeTblRef *
range_ref(Index rti)
{
    RangeTblRef *ref = makeNode(RangeTblRef);

    ref->rtindex = rti;
    return ref;
}

static void
append_projection(Query *query, List **names, Expr *expr)
{
    int position = list_length(query->targetList) + 1;
    char *name = psprintf("column_%d", position);

    query->targetList = lappend(query->targetList, makeTargetEntry(expr, position, name, false));
    *names = lappend(*names, makeString(name));
}

static RangeTblEntry *
aggregate_rte(Query *inner, const char *alias, List *names)
{
    RangeTblEntry *rte = makeNode(RangeTblEntry);

    rte->rtekind = RTE_SUBQUERY;
    rte->subquery = inner;
    rte->eref = makeAlias(alias, names);
    rte->inFromCl = true;
    return rte;
}

typedef struct ScalarLookup
{
    List *group_keys;
    bool valid;
    bool correlated;
} ScalarLookup;

static Node *
bind_lookup_keys(Node *node, void *context)
{
    ScalarLookup *lookup = context;

    if (!node || !lookup->valid)
        return node;
    if (IsA(node, Var))
    {
        Var *var = castNode(Var, node);

        if (var->varlevelsup == 0)
            return copyObject(node);
        foreach_node(TargetEntry, entry, lookup->group_keys)
        {
            Var *key = castNode(Var, entry->expr);

            if (var->varlevelsup == 1 && var->varno == key->varno &&
                var->varattno == key->varattno && var->vartype == key->vartype &&
                var->vartypmod == key->vartypmod && var->varcollid == key->varcollid &&
                bms_is_empty(var->varnullingrels))
            {
                lookup->correlated = true;
                return (Node *) makeVar(1, entry->resno, key->vartype, key->vartypmod, key->varcollid, 1);
            }
        }
        lookup->valid = false;
        return node;
    }
    if (IsA(node, Query) || IsA(node, SubLink) || IsA(node, Aggref))
    {
        lookup->valid = false;
        return node;
    }
    return expression_tree_mutator(node, bind_lookup_keys, context);
}

static Expr *
scalar_on_groups(Query *outer, SubLink *scalar, List *group_keys)
{
    SubLink *result;
    Query *lookup;
    ScalarLookup bindings = {.group_keys = group_keys, .valid = true};

    if (scalar->subLinkType != EXPR_SUBLINK || !IsA(scalar->subselect, Query))
        return NULL;
    lookup = castNode(Query, scalar->subselect);
    if (lookup->commandType != CMD_SELECT || lookup->hasAggs || lookup->hasSubLinks ||
        lookup->hasWindowFuncs || lookup->hasTargetSRFs || lookup->hasRowSecurity ||
        lookup->cteList || lookup->setOperations || lookup->rowMarks ||
        list_length(lookup->rtable) != 1 || linitial_node(RangeTblEntry, lookup->rtable)->rtekind != RTE_RELATION ||
        contain_volatile_functions((Node *) lookup))
        return NULL;

    result = castNode(SubLink, flatten_group_exprs(NULL, outer, (Node *) scalar));
    lookup = castNode(Query, result->subselect);
    result->subselect = (Node *) query_tree_mutator(lookup, bind_lookup_keys, &bindings, 0);
    return bindings.valid && bindings.correlated ? (Expr *) result : NULL;
}

/*
 * Make a grouped input for the outer query. Keep the lookup as a scalar
 * SubPlan, including PostgreSQL's zero-row and multiple-row behavior.
 */
Query *
prism_group_before_scalar_lookup(Query *query, Index fact_rti)
{
    RangeTblEntry *fact = rt_fetch(fact_rti, query->rtable);
    Query *inner;
    Query *outer;
    List *names = NIL;
    List *group_keys = NIL;
    int *positions;
    bool has_lookup = false;

    if (!query->hasSubLinks || query->groupingSets || query->cteList || query->hasRowSecurity ||
        query->hasWindowFuncs || query->hasTargetSRFs || query->distinctClause || query->setOperations ||
        query->limitCount || query->limitOffset || fact->tablesample || fact->securityQuals ||
        checkExprHasSubLink(query->jointree->quals) || checkExprHasSubLink(query->havingQual) ||
        contain_volatile_functions((Node *) query->targetList))
        return NULL;

    inner = copyObject(query);
    inner->targetList = NIL;
    inner->hasSubLinks = false;
    inner->sortClause = NIL;
    positions = palloc0_array(int, list_length(query->targetList));
    foreach_node(TargetEntry, entry, query->targetList)
    {
        if (IsA(entry->expr, SubLink))
            continue;
        if (checkExprHasSubLink((Node *) entry->expr))
            return NULL;
        append_projection(inner, &names, copyObject(entry->expr));
        llast_node(TargetEntry, inner->targetList)->ressortgroupref = entry->ressortgroupref;
        positions[foreach_current_index(entry)] = list_length(inner->targetList);
    }
    foreach_node(SortGroupClause, group, query->groupClause)
    {
        TargetEntry *entry = get_sortgroupref_tle(group->tleSortGroupRef, query->targetList);
        Node *key = flatten_group_exprs(NULL, query, (Node *) entry->expr);
        TargetEntry *projected;

        if (!relation_var(key, fact_rti))
            return NULL;
        projected = get_sortgroupref_tle(group->tleSortGroupRef, inner->targetList);
        group_keys = lappend(group_keys, makeTargetEntry((Expr *) key, projected->resno, NULL, false));
    }

    outer = copyObject(query);
    foreach_node(TargetEntry, entry, outer->targetList)
    {
        Node *expr = (Node *) entry->expr;
        int position = positions[foreach_current_index(entry)];

        if (position)
            entry->expr = (Expr *) makeVar(1, position, exprType(expr), exprTypmod(expr), exprCollation(expr), 0);
        else
        {
            entry->expr = scalar_on_groups(query, castNode(SubLink, expr), group_keys);
            if (!entry->expr)
                return NULL;
            has_lookup = true;
        }
    }
    if (!has_lookup)
        return NULL;
    outer->hasAggs = false;
    outer->hasGroupRTE = false;
    outer->groupClause = NIL;
    outer->groupDistinct = false;
    outer->havingQual = NULL;
    outer->rtable = list_make1(aggregate_rte(inner, fact->eref->aliasname, names));
    outer->rteperminfos = NIL;
    outer->jointree = makeFromExpr(list_make1(range_ref(1)), NULL);
    return outer;
}

static bool
unsafe_fact_filter(Node *node, void *context)
{
    Index fact_rti = *(Index *) context;

    if (!node)
        return false;
    switch (nodeTag(node))
    {
        case T_Var:
            return !relation_var(node, fact_rti);
        case T_Const:
        case T_Param:
            return false;
        case T_OpExpr:
        {
            OpExpr *op = castNode(OpExpr, node);
            char *name = op->opno < FirstNormalObjectId ? get_opname(op->opno) : NULL;

            /* A predicate evaluated before the join also sees unmatched facts. */
            if (!name || op->opresulttype != BOOLOID ||
                (strcmp(name, "=") && strcmp(name, "<>") && strcmp(name, "<") &&
                 strcmp(name, "<=") && strcmp(name, ">") && strcmp(name, ">=")))
                return true;
            break;
        }
        case T_BoolExpr:
        case T_BooleanTest:
        case T_NullTest:
        case T_RelabelType:
            break;
        default:
            return true;
    }
    return expression_tree_walker(node, unsafe_fact_filter, context);
}

static bool
partition_filters(Query *query, Index fact_rti, Index dictionary_rti, Index nullable_join, bool merge_groups,
                  List **fact_filters, List **dictionary_filters)
{
    foreach_ptr(Node, clause, make_ands_implicit((Expr *) query->jointree->quals))
    {
        Bitmapset *relations = pull_varnos(NULL, clause);

        if (nullable_join)
            relations = bms_del_member(relations, nullable_join);
        if (contain_volatile_functions(clause) || bms_num_members(relations) > 1)
            return false;
        if (bms_is_member(fact_rti, relations))
        {
            Node *copy = copyObject(clause);

            if (merge_groups && unsafe_fact_filter(clause, &fact_rti))
                return false;
            ChangeVarNodes(copy, fact_rti, 1, 0);
            *fact_filters = lappend(*fact_filters, copy);
        }
        else if (bms_is_empty(relations) || bms_is_member(dictionary_rti, relations))
            *dictionary_filters = lappend(*dictionary_filters, copyObject(clause));
        else
            return false;
    }
    return true;
}

static Bitmapset *
dictionary_grouping_keys(Query *query, Index dictionary_rti, Index nullable_join, bool *deterministic)
{
    Bitmapset *grouping_keys = NULL;

    foreach_node(SortGroupClause, group, query->groupClause)
    {
        Node *key = get_sortgroupclause_expr(group, query->targetList);
        Var *var;
        Oid equals;

        key = flatten_group_exprs(NULL, query, key);
        if (!relation_var_at_join(key, dictionary_rti, nullable_join))
            return NULL;
        var = castNode(Var, key);
        get_sort_group_operators(var->vartype, false, true, false, NULL, &equals, NULL, NULL);
        if (equals != group->eqop)
            return NULL;
        if (OidIsValid(var->varcollid) && !get_collation_isdeterministic(var->varcollid))
            *deterministic = false;
        grouping_keys = bms_add_member(grouping_keys, var->varattno - FirstLowInvalidHeapAttributeNumber);
    }
    return grouping_keys;
}

static Node *
join_key(Node *arg)
{
    if (IsA(arg, RelabelType))
    {
        RelabelType *cast = castNode(RelabelType, arg);

        if (cast->resulttype == TEXTOID && exprType((Node *) cast->arg) == VARCHAROID &&
            cast->resultcollid == exprCollation((Node *) cast->arg))
            return (Node *) cast->arg;
    }
    return arg;
}

static bool
same_join_key_type(const Var *fact, const Var *dictionary, const OpExpr *op)
{
    if (fact->vartype != dictionary->vartype)
        return false;
    if (fact->vartype == TEXTOID || fact->vartype == VARCHAROID)
        return OidIsValid(op->inputcollid) && fact->varcollid == op->inputcollid &&
            dictionary->varcollid == op->inputcollid && get_collation_isdeterministic(op->inputcollid);
    return fact->vartype == INT2OID || fact->vartype == INT4OID ||
        fact->vartype == INT8OID || fact->vartype == UUIDOID;
}

static bool
add_join_keys(Query *inner, List **names, List **outer_quals, Node *quals,
              Index fact_rti, Index dictionary_rti, Bitmapset *primary_key)
{
    Bitmapset *matched_keys = NULL;

    foreach_ptr(Node, clause, make_ands_implicit((Expr *) quals))
    {
        OpExpr *op;
        Node *left;
        Node *right;
        Var *fact;
        Var *dictionary;
        Var *projected;
        SortGroupClause *group;
        Oid less;
        Oid equals;
        bool hashable;
        int position;

        if (!IsA(clause, OpExpr) || list_length(castNode(OpExpr, clause)->args) != 2)
            return false;
        op = copyObject(castNode(OpExpr, clause));
        left = join_key(linitial(op->args));
        right = join_key(lsecond(op->args));
        if (relation_var(left, fact_rti) && relation_var(right, dictionary_rti))
        {
            fact = castNode(Var, left);
            dictionary = castNode(Var, right);
        }
        else if (relation_var(right, fact_rti) && relation_var(left, dictionary_rti))
        {
            fact = castNode(Var, right);
            dictionary = castNode(Var, left);
        }
        else
            return false;
        if (!same_join_key_type(fact, dictionary, op))
            return false;
        get_sort_group_operators(fact->vartype, false, true, false, &less, &equals, NULL, &hashable);
        if (op->opno != equals)
            return false;
        matched_keys = bms_add_member(matched_keys, dictionary->varattno - FirstLowInvalidHeapAttributeNumber);

        projected = copyObject(fact);
        ChangeVarNodes((Node *) projected, fact_rti, 1, 0);
        append_projection(inner, names, (Expr *) projected);
        position = list_length(inner->targetList);
        llast_node(TargetEntry, inner->targetList)->ressortgroupref = position;
        group = makeNode(SortGroupClause);
        group->tleSortGroupRef = position;
        group->eqop = equals;
        group->sortop = less;
        group->hashable = hashable;
        inner->groupClause = lappend(inner->groupClause, group);

        fact->varattno = position;
        fact->varattnosyn = position;
        *outer_quals = lappend(*outer_quals, op);
    }
    return bms_is_subset(primary_key, matched_keys);
}

static bool
fact_aggregate(Aggref *agg, Index fact_rti, bool merge_groups)
{
    if (agg->agglevelsup || agg->aggdistinct || agg->aggorder || agg->aggdirectargs ||
        (agg->aggfilter && (!merge_groups || unsafe_fact_filter((Node *) agg->aggfilter, &fact_rti))))
        return false;
    if (agg->aggfnoid == F_COUNT_)
        return agg->aggstar && !agg->args;
    return (agg->aggfnoid == F_COUNT_ANY || agg->aggfnoid == F_SUM_INT8 ||
            agg->aggfnoid == F_SUM_NUMERIC || agg->aggfnoid == F_AVG_INT8 ||
            agg->aggfnoid == F_AVG_NUMERIC) && list_length(agg->args) == 1 &&
        relation_var((Node *) linitial_node(TargetEntry, agg->args)->expr, fact_rti);
}

static bool
rewrite_projection(Query *outer, Query *inner, List **names, Index fact_rti, Index dictionary_rti)
{
    foreach_node(TargetEntry, entry, outer->targetList)
    {
        Node *expr = flatten_group_exprs(NULL, outer, (Node *) entry->expr);

        if (relation_var(expr, dictionary_rti))
            entry->expr = (Expr *) expr;
        else if (IsA(expr, Aggref) && fact_aggregate(castNode(Aggref, expr), fact_rti, false))
        {
            Aggref *agg = copyObject(castNode(Aggref, expr));

            ChangeVarNodes((Node *) agg, fact_rti, 1, 0);
            append_projection(inner, names, (Expr *) agg);
            entry->expr = (Expr *) makeVar(fact_rti, list_length(inner->targetList),
                                            exprType(expr), exprTypmod(expr), exprCollation(expr), 0);
            inner->hasAggs = true;
        }
        else
            return false;
    }
    return inner->hasAggs;
}

typedef struct GroupMerge
{
    Query *inner;
    List **names;
    Index fact_rti;
    Index dictionary_rti;
    Index nullable_join;
    bool valid;
} GroupMerge;

static Var *
project_partial(GroupMerge *merge, Aggref *agg, Oid function, Oid type)
{
    Aggref *partial = copyObject(agg);
    int position;

    partial->aggfnoid = function;
    partial->aggtype = type;
    partial->aggtranstype = InvalidOid;
    ChangeVarNodes((Node *) partial, merge->fact_rti, 1, 0);
    foreach_node(TargetEntry, entry, merge->inner->targetList)
        if (equal(entry->expr, partial))
            return makeVar(merge->fact_rti, entry->resno, type, -1, InvalidOid, 0);

    append_projection(merge->inner, merge->names, (Expr *) partial);
    merge->inner->hasAggs = true;
    position = list_length(merge->inner->targetList);
    return makeVar(merge->fact_rti, position, type, -1, InvalidOid, 0);
}

static Expr *
sum_partial(Var *value)
{
    Aggref *sum = makeNode(Aggref);

    sum->aggfnoid = value->vartype == INT8OID ? F_SUM_INT8 : F_SUM_NUMERIC;
    sum->aggtype = NUMERICOID;
    sum->aggargtypes = list_make1_oid(value->vartype);
    sum->args = list_make1(makeTargetEntry((Expr *) value, 1, NULL, false));
    sum->aggkind = AGGKIND_NORMAL;
    sum->aggno = -1;
    sum->aggtransno = -1;
    sum->location = -1;
    return (Expr *) sum;
}

static Node *
merge_group_expr(Node *node, void *context)
{
    GroupMerge *merge = context;

    if (!node || !merge->valid)
        return node;
    if (IsA(node, Aggref))
    {
        Aggref *agg = castNode(Aggref, node);
        Expr *sum;

        if (!fact_aggregate(agg, merge->fact_rti, true))
        {
            merge->valid = false;
            return node;
        }
        if (agg->aggfnoid == F_AVG_INT8 || agg->aggfnoid == F_AVG_NUMERIC)
        {
            Oid sum_fn = agg->aggfnoid == F_AVG_INT8 ? F_SUM_INT8 : F_SUM_NUMERIC;
            Expr *count = sum_partial(project_partial(merge, agg, F_COUNT_ANY, INT8OID));

            sum = sum_partial(project_partial(merge, agg, sum_fn, NUMERICOID));
            /* AVG uses numeric division on the total sum and nonnull count.
             * A zero count has a NULL sum, so the strict division returns NULL. */
            return (Node *) makeFuncExpr(F_NUMERIC_DIV, NUMERICOID, list_make2(sum, count),
                                         InvalidOid, InvalidOid, COERCE_EXPLICIT_CALL);
        }

        sum = sum_partial(project_partial(merge, agg, agg->aggfnoid, agg->aggtype));
        if (agg->aggtype == INT8OID)
            return (Node *) makeFuncExpr(F_INT8_NUMERIC, INT8OID, list_make1(sum),
                                         InvalidOid, InvalidOid, COERCE_EXPLICIT_CAST);
        return (Node *) sum;
    }
    if (IsA(node, Var))
    {
        if (!relation_var_at_join(node, merge->dictionary_rti, merge->nullable_join))
            merge->valid = false;
        return node;
    }
    return expression_tree_mutator(node, merge_group_expr, context);
}

static bool
rewrite_merged_projection(Query *outer, Query *inner, List **names, Index fact_rti, Index dictionary_rti,
                          Index nullable_join)
{
    GroupMerge merge = {.inner = inner, .names = names, .fact_rti = fact_rti,
                        .dictionary_rti = dictionary_rti, .nullable_join = nullable_join, .valid = true};

    foreach_node(TargetEntry, entry, outer->targetList)
        entry->expr = (Expr *) merge_group_expr(flatten_group_exprs(NULL, outer, (Node *) entry->expr), &merge);
    outer->havingQual = merge_group_expr(flatten_group_exprs(NULL, outer, outer->havingQual), &merge);
    return merge.valid && inner->hasAggs;
}

static RangeTblEntry *
left_join_rte(Query *query, Index join_rti, Index fact_rti, List *targetlist, List *names)
{
    RangeTblEntry *rte = copyObject(rt_fetch(join_rti, query->rtable));
    int old_fact_columns = list_length(rte->joinleftcols);
    List *dictionary_vars = list_copy_tail(rte->joinaliasvars, old_fact_columns);
    List *dictionary_names = list_copy_tail(rte->eref->colnames, old_fact_columns);

    /* Preserve the right side's original nulling references. Replace the
     * fact side's old Heap columns with the new aggregate subquery columns. */
    rte->joinleftcols = NIL;
    rte->joinaliasvars = NIL;
    foreach_node(TargetEntry, entry, targetlist)
    {
        Node *expr = (Node *) entry->expr;
        Var *value = makeVar(fact_rti, entry->resno, exprType(expr), exprTypmod(expr), exprCollation(expr), 0);

        rte->joinleftcols = lappend_int(rte->joinleftcols, entry->resno);
        rte->joinaliasvars = lappend(rte->joinaliasvars, value);
    }
    rte->joinaliasvars = list_concat(rte->joinaliasvars, dictionary_vars);
    rte->eref->colnames = list_concat(list_copy(names), dictionary_names);
    return rte;
}

/*
 * Each dictionary row matches at most one aggregate group. If the report
 * groups across dictionary keys, combine the partial aggregates in PostgreSQL.
 */
Query *
prism_group_before_join(Query *query, Index fact_rti, Index dictionary_rti)
{
    RangeTblEntry *fact = rt_fetch(fact_rti, query->rtable);
    RangeTblEntry *dictionary = rt_fetch(dictionary_rti, query->rtable);
    JoinExpr *join = linitial_node(JoinExpr, query->jointree->fromlist);
    Bitmapset *primary_key;
    Bitmapset *grouping_keys;
    Index nullable_join = join->jointype == JOIN_LEFT ? join->rtindex : 0;
    bool deterministic = true;
    bool merge_groups;
    Oid constraint;
    Query *inner;
    Query *outer;
    RangeTblEntry *subquery;
    List *names = NIL;
    List *fact_filters = NIL;
    List *outer_quals = NIL;
    List *join_quals = NIL;

    if (!query->hasAggs || !query->groupClause || query->groupingSets ||
        query->cteList || query->hasSubLinks || query->hasRowSecurity || query->hasWindowFuncs ||
        query->hasTargetSRFs || query->distinctClause || query->setOperations ||
        !fact->perminfoindex || !dictionary->perminfoindex ||
        fact->securityQuals || dictionary->securityQuals || fact->tablesample || dictionary->tablesample ||
        get_rel_relkind(dictionary->relid) != RELKIND_RELATION || get_rel_relkind(fact->relid) != RELKIND_RELATION ||
        (dictionary->inh && has_subclass(dictionary->relid)))
        return NULL;
    primary_key = get_primary_key_attnos(dictionary->relid, false, &constraint);
    grouping_keys = dictionary_grouping_keys(query, dictionary_rti, nullable_join, &deterministic);
    if (!primary_key || !grouping_keys)
        return NULL;
    merge_groups = nullable_join || !bms_is_subset(primary_key, grouping_keys);
    /* A nondeterministic collation can choose different label spellings
     * when a group contains rows from multiple dictionary keys. */
    if ((merge_groups ? !deterministic : query->havingQual != NULL) ||
        !partition_filters(query, fact_rti, dictionary_rti, nullable_join, merge_groups,
                           &fact_filters, &outer_quals))
        return NULL;

    inner = makeNode(Query);
    inner->commandType = CMD_SELECT;
    inner->querySource = QSRC_ORIGINAL;
    inner->jointree = makeFromExpr(list_make1(range_ref(1)), (Node *) make_ands_explicit(fact_filters));
    inner->rteperminfos = list_make1(copyObject(getRTEPermissionInfo(query->rteperminfos, fact)));
    fact = copyObject(fact);
    fact->perminfoindex = 1;
    inner->rtable = list_make1(fact);
    if (!add_join_keys(inner, &names, &join_quals, join->quals, fact_rti, dictionary_rti, primary_key))
        return NULL;

    outer = copyObject(query);
    if (merge_groups ?
        !rewrite_merged_projection(outer, inner, &names, fact_rti, dictionary_rti, nullable_join) :
        !rewrite_projection(outer, inner, &names, fact_rti, dictionary_rti))
        return NULL;
    outer->hasAggs = merge_groups;
    outer->hasGroupRTE = false;
    if (!merge_groups)
    {
        outer->groupClause = NIL;
        outer->groupDistinct = false;
    }
    outer->constraintDeps = list_append_unique_oid(outer->constraintDeps, constraint);
    outer->rteperminfos = list_make1(copyObject(getRTEPermissionInfo(query->rteperminfos, dictionary)));
    dictionary = copyObject(dictionary);
    dictionary->perminfoindex = 1;

    subquery = aggregate_rte(inner, fact->eref->aliasname, names);
    outer->rtable = fact_rti == 1 ? list_make2(subquery, dictionary) : list_make2(dictionary, subquery);
    if (nullable_join)
    {
        JoinExpr *left_join = copyObject(join);

        left_join->quals = (Node *) make_ands_explicit(join_quals);
        outer->jointree = makeFromExpr(list_make1(left_join), (Node *) make_ands_explicit(outer_quals));
        outer->rtable = lappend(outer->rtable, left_join_rte(query, nullable_join, fact_rti,
                                                          inner->targetList, names));
    }
    else
        outer->jointree = makeFromExpr(list_make2(range_ref(1), range_ref(2)),
                                      (Node *) make_ands_explicit(list_concat(outer_quals, join_quals)));
    return outer;
}
