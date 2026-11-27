#include "postgres.h"

#include "commands/explain_format.h"
#include "fmgr.h"
#include "miscadmin.h"
#include "utils/fmgrprotos.h"
#include "utils/numeric.h"

#include "prism_explain.h"

static JsonbValue *
plan_field(JsonbContainer *object, const char *name)
{
    JsonbValue key = {.type = jbvString};

    if (!object || !JsonContainerIsObject(object))
        return NULL;
    key.val.string.val = unconstify(char *, name);
    key.val.string.len = strlen(name);
    return findJsonbValueFromContainer(object, JB_FOBJECT, &key);
}

static JsonbContainer *
plan_container(JsonbValue *value)
{
    return value && value->type == jbvBinary ? value->val.binary.data : NULL;
}

static JsonbContainer *
plan_children(JsonbContainer *node, const char *field)
{
    JsonbContainer *children = plan_container(plan_field(node, field));

    return children && JsonContainerIsArray(children) ? children : NULL;
}

static JsonbContainer *
plan_child(JsonbContainer *children, int index)
{
    if (!children || index >= JsonContainerSize(children))
        return NULL;
    return plan_container(getIthJsonbValueFromContainer(children, index));
}

static bool
plan_string_is(JsonbValue *value, const char *name)
{
    return value && value->type == jbvString &&
        value->val.string.len == strlen(name) && memcmp(value->val.string.val, name, value->val.string.len) == 0;
}

static bool
plan_rows(JsonbValue *value, uint64 *rows)
{
    char *string;
    char *end;
    unsigned long long parsed;
    bool valid;

    if (!value || (value->type != jbvNumeric && value->type != jbvString))
        return false;
    string = value->type == jbvNumeric ?
        DatumGetCString(DirectFunctionCall1(numeric_out, NumericGetDatum(value->val.numeric))) :
        pnstrdup(value->val.string.val, value->val.string.len);
    errno = 0;
    parsed = strtoull(string, &end, 10);
    valid = *string >= '0' && *string <= '9' && *end == '\0' && errno == 0;
    if (valid)
        *rows = parsed;
    pfree(string);
    return valid;
}

static bool
plan_seconds(JsonbValue *value, double *seconds)
{
    if (!value || value->type != jbvNumeric)
        return false;
    *seconds = DatumGetFloat8(DirectFunctionCall1(numeric_float8, NumericGetDatum(value->val.numeric)));
    return true;
}

static JsonbContainer *
plan_roots(Jsonb *plan, bool profiled)
{
    JsonbContainer *roots = profiled ? plan_children(&plan->root, "operator") : &plan->root;

    if (!roots || !JsonContainerIsArray(roots))
        return NULL;
    while (profiled && JsonContainerSize(roots) == 1)
    {
        JsonbContainer *node = plan_child(roots, 0);
        JsonbContainer *children;

        if (!plan_string_is(plan_field(node, "type"), "RESULT_COLLECTOR") &&
            !plan_string_is(plan_field(node, "type"), "EXPLAIN_ANALYZE"))
            break;
        children = plan_children(node, "children");
        if (!children)
            return NULL;
        roots = children;
    }
    return roots;
}

static JsonbContainer *
plan_output_operator(JsonbContainer *node)
{
    /* A materialized CTE produces the second child's rows. Its own operator
     * profile counts the materialization phase rather than the final output. */
    while (plan_string_is(plan_field(node, "type"), "CTE"))
        node = plan_child(plan_children(node, "children"), 1);
    return node;
}

bool
prism_profile_rows(Jsonb *profile, uint64 *rows)
{
    JsonbContainer *roots = plan_roots(profile, true);
    JsonbContainer *result = plan_child(roots, 0);

    if (!result || JsonContainerSize(roots) != 1)
        return false;

    return plan_rows(plan_field(plan_output_operator(result), "intermediate_rows"), rows);
}

bool
prism_materialized_plan_rows(Jsonb *plan, uint64 *rows)
{
    JsonbContainer *roots = plan_roots(plan, false);
    JsonbContainer *result = plan_child(roots, 0);
    JsonbContainer *details = plan_container(plan_field(result, "extra_info"));

    /* This cardinality describes an already materialized result, such as a
     * count answered from DuckDB's catalog statistics without a scan. */
    return result && JsonContainerSize(roots) == 1 &&
        plan_string_is(plan_field(result, "name"), "COLUMN_DATA_SCAN") &&
        plan_rows(plan_field(details, "Estimated Cardinality"), rows);
}

static char *
explain_string(JsonbValue *value, ExplainState *es)
{
    char *string = pnstrdup(value->val.string.val, value->val.string.len);

    if (es->format == EXPLAIN_FORMAT_TEXT)
        for (char *p = string; *p; p++)
            if (*p == '\n' || *p == '\r')
                *p = ' ';
    return string;
}

static void
explain_details(JsonbContainer *details, ExplainState *es)
{
    JsonbIterator *iterator;
    JsonbIteratorToken token;
    JsonbValue key;

    if (!details || !JsonContainerIsObject(details) || JsonContainerSize(details) == 0 ||
        (JsonContainerSize(details) == 1 && plan_field(details, "Estimated Cardinality")))
        return;
    ExplainOpenGroup("Details", "Details", true, es);
    iterator = JsonbIteratorInit(details);
    while ((token = JsonbIteratorNext(&iterator, &key, true)) != WJB_DONE)
    {
        JsonbValue value;
        char *label;

        if (token != WJB_KEY)
            continue;
        JsonbIteratorNext(&iterator, &value, true);
        if (plan_string_is(&key, "Estimated Cardinality"))
            continue;
        label = pnstrdup(key.val.string.val, key.val.string.len);
        if (value.type == jbvString)
            ExplainPropertyText(label, explain_string(&value, es), es);
        else if (value.type == jbvBinary && JsonContainerIsArray(value.val.binary.data))
        {
            JsonbIterator *items = JsonbIteratorInit(value.val.binary.data);
            JsonbValue item;
            List *strings = NIL;

            while ((token = JsonbIteratorNext(&items, &item, true)) != WJB_DONE)
                if (token == WJB_ELEM && item.type == jbvString)
                    strings = lappend(strings, explain_string(&item, es));
            ExplainPropertyList(label, strings, es);
        }
        else if (value.type == jbvBool)
            ExplainPropertyBool(label, value.val.boolean, es);
    }
    ExplainCloseGroup("Details", "Details", true, es);
}

static void
explain_duckdb_node(JsonbContainer *node, bool profiled, ExplainState *es)
{
    JsonbValue *name = plan_field(node, "name");
    JsonbContainer *details = plan_container(plan_field(node, "extra_info"));
    JsonbContainer *children = plan_children(node, "children");
    uint64 estimated;
    uint64 actual;
    uint64 scanned;
    double seconds;
    bool estimate = es->costs && plan_rows(plan_field(details, "Estimated Cardinality"), &estimated);
    bool has_actual = profiled && plan_rows(plan_field(plan_output_operator(node), "intermediate_rows"), &actual);
    bool has_scanned = profiled && plan_rows(plan_field(node, "rows_scanned"), &scanned);
    bool timing = profiled && es->timing && plan_seconds(plan_field(node, "timing"), &seconds);
    bool text = es->format == EXPLAIN_FORMAT_TEXT;
    char *operator_name = name && name->type == jbvString ? explain_string(name, es) : "Unknown";

    check_stack_depth();
    ExplainOpenGroup("Plan", NULL, true, es);
    if (text)
    {
        ExplainIndentText(es);
        appendStringInfo(es->str, "->  %s", operator_name);
        if (estimate)
            appendStringInfo(es->str, "  (rows=" UINT64_FORMAT ")", estimated);
        if (has_actual)
            appendStringInfo(es->str, " (actual rows=" UINT64_FORMAT ")", actual);
        if (timing)
            appendStringInfo(es->str, " (operator time=%.3f ms)", seconds * 1000.0);
        appendStringInfoChar(es->str, '\n');
        es->indent += 3;
    }
    else
    {
        ExplainPropertyText("Node Type", operator_name, es);
        if (estimate)
            ExplainPropertyUInteger("Plan Rows", NULL, estimated, es);
        if (has_actual)
            ExplainPropertyUInteger("Actual Rows", NULL, actual, es);
        if (timing)
            ExplainPropertyFloat("Operator Time", "ms", seconds * 1000.0, 3, es);
    }
    if (has_scanned)
        ExplainPropertyUInteger("Rows Scanned", NULL, scanned, es);
    explain_details(details, es);
    if (text)
        es->indent--;

    if (children && JsonContainerSize(children))
    {
        ExplainOpenGroup("Plans", "Plans", false, es);
        for (int i = 0; i < JsonContainerSize(children); i++)
            explain_duckdb_node(plan_child(children, i), profiled, es);
        ExplainCloseGroup("Plans", "Plans", false, es);
    }
    if (text)
        es->indent -= 2;
    ExplainCloseGroup("Plan", NULL, true, es);
}

void
prism_explain_duckdb_plan(Jsonb *plan, bool profiled, ExplainState *es)
{
    JsonbContainer *roots = plan_roots(plan, profiled);
    JsonbContainer *query = plan_container(plan_field(&plan->root, "query"));
    bool text = es->format == EXPLAIN_FORMAT_TEXT;
    double seconds;

    if (!roots)
        return;
    ExplainOpenGroup("DuckDB-Plan", "DuckDB Plan", true, es);
    if (text)
    {
        ExplainIndentText(es);
        appendStringInfoString(es->str, "DuckDB Plan:\n");
        es->indent++;
    }
    else
        ExplainPropertyBool("Profiled", profiled, es);
    if (profiled && es->summary && plan_seconds(plan_field(query, "total_time"), &seconds))
        ExplainPropertyFloat("DuckDB Execution Time", "ms", seconds * 1000.0, 3, es);
    ExplainOpenGroup("Plans", "Plans", false, es);
    for (int i = 0; i < JsonContainerSize(roots); i++)
        explain_duckdb_node(plan_child(roots, i), profiled, es);
    ExplainCloseGroup("Plans", "Plans", false, es);
    if (text)
        es->indent--;
    ExplainCloseGroup("DuckDB-Plan", "DuckDB Plan", true, es);
}
