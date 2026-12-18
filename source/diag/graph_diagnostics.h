#ifndef AEREBORN_DIAG_GRAPH_DIAGNOSTICS_H
#define AEREBORN_DIAG_GRAPH_DIAGNOSTICS_H

#include "core/audio_engine.h"
#include "core/graph.h"
#include "diag_journal.h"
#include "backend/backend.h"
#include <string>

namespace aereborn
{

/// @brief Topology scope exported by dump_json().
enum class DiagScope
{
    Plan, ///< Export only the committed render plan.
    Draft ///< Export the full draft topology and mark committed plan members.
};

/// @brief Optional callback emitting extra control-plane fields for a node.
/// @note Balance nested containers and use a dedicated sub-object to avoid node field collisions.
using NodeInspectHook = void (*)(NodeId id, DiagWriter &out, void *context);

/// @brief Return versioned JSON of the engine topology and supplied backends.
/// @pre Call on the serialized control side with live backends and endpoints.
/// @note Metrics are sampled independently. WAV backends expose only the configured file name.
/// @note In Draft scope, render_plan.steps may contain IDs removed from the draft before commit.
std::string dump_json(const Graph &graph, const Engine &engine, View<const Backend *const> backends = {},
                      DiagScope scope = DiagScope::Plan,
                      NodeInspectHook inspect_node = nullptr, void *context = nullptr,
                      DiagJournal::Summary journal = {});

std::string journal_json(const DiagJournal &journal, std::uint64_t since = 0);

} // namespace aereborn

#endif
