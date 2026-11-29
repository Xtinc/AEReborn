#ifndef AEREBORN_DIAG_GRAPH_DIAGNOSTICS_H
#define AEREBORN_DIAG_GRAPH_DIAGNOSTICS_H

#include "core/audio_engine.h"
#include "backend/backend.h"
#include <string>

namespace aereborn
{

/// @brief Return versioned JSON of the committed plan and supplied backends.
/// @pre Call on the serialized control side with live backends and endpoints.
/// @note Metrics are sampled independently. WAV backends expose only the configured file name.
std::string dump_json(const Engine &engine, View<const Backend *const> backends = {});

/// @brief Hardware state borrowed for one diagnostic snapshot.
struct DeviceStatus
{
    const char *state = nullptr;
    RetCode error;
    const char *device = nullptr; ///< Borrowed active or last configured hardware name.
};

/// @brief Draft node metadata and a borrowed node for one diagnostic snapshot.
struct ConfiguredNode
{
    NodeId id;
    const Node *node;
    bool paused;
    DeviceStatus device{};
};

/// @brief Return JSON of the caller's configured topology, marking members of the committed plan.
/// @pre Call on the serialized control side with live node and backend pointers.
std::string dump_json(const Engine &engine, View<const ConfiguredNode> nodes, View<const Connection> connections,
                      View<const Backend *const> backends);

} // namespace aereborn

#endif
