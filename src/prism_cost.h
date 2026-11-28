#ifndef PRISM_COST_H
#define PRISM_COST_H

#include "nodes/pathnodes.h"
#include "nodes/plannodes.h"

typedef struct PrismCost
{
    double projected_bytes;
    double startup_ms;
    double total_ms;
    double native_index_heap_rows;
} PrismCost;

extern bool prism_estimate_cost(PlannerInfo *root, const Path *native, double limit_tuples,
                                double setup_ms, PrismCost *cost);
extern bool prism_estimate_statement_cost(Query *query, const PlannedStmt *native,
                                          double setup_ms, PrismCost *cost);

#endif
