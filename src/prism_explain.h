#ifndef PRISM_EXPLAIN_H
#define PRISM_EXPLAIN_H

#include "commands/explain_state.h"
#include "utils/jsonb.h"

extern bool prism_profile_rows(Jsonb *profile, uint64 *rows);
extern bool prism_materialized_plan_rows(Jsonb *plan, uint64 *rows);
extern void prism_explain_duckdb_plan(Jsonb *plan, bool profiled, ExplainState *es);

#endif
