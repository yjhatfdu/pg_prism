#ifndef PRISM_PERCENTILE_H
#define PRISM_PERCENTILE_H

#include <stdbool.h>
#include "duckdb.h"

#ifdef __cplusplus
extern "C" {
#endif

void prism_set_percentile_budget(int megabytes);
bool prism_register_percentiles(duckdb_connection connection);

#ifdef __cplusplus
}
#endif

#endif
