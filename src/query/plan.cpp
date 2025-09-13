/**
 * ============================================================================
 * FILE: plan.cpp
 * ============================================================================
 * PURPOSE:
 *   Plan node implementation file. Currently, all plan node classes are
 *   header-only (defined entirely in plan.h) since they are simple data
 *   containers with inline methods. This file exists as a compilation
 *   unit placeholder and may hold future non-inline implementations.
 *
 * WHY HEADER-ONLY PLAN NODES:
 *   Plan nodes are lightweight data structures (constructors, getters).
 *   Keeping them header-only avoids the overhead of separate compilation
 *   and makes the code easier to navigate for educational purposes.
 *   Production databases often do the same for simple node types.
 *
 * FUTURE EXTENSIONS:
 *   If plan nodes gain complex methods (e.g., toString() for EXPLAIN,
 *   cost estimation, serialization), those implementations would go here
 *   to reduce header bloat and improve compile times.
 *
 * ============================================================================
 */

#include "query/plan.h"

namespace minidb {

// Plan node implementations are currently header-only.
// See include/query/plan.h for all plan node classes.

} // namespace minidb
// plan: aggregate and sort plan nodes with cost annotations
