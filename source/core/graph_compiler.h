#ifndef AEREBORN_CORE_GRAPH_COMPILER_H
#define AEREBORN_CORE_GRAPH_COMPILER_H

#include "graph.h"
#include "render_plan.h"

namespace aereborn
{

/// @brief Compile the reachable graph into a complete, unpublished schedule on the control thread.
/// @pre Serialize compilation through submission. A node instance belongs to one clock and period.
/// @note Unchanged nodes retain their processing state. Discarding a candidate leaves the live plan intact.
std::unique_ptr<RenderPlan> compile(const Graph &graph, BlockPeriod period);

} // namespace aereborn

#endif // AEREBORN_CORE_GRAPH_COMPILER_H
