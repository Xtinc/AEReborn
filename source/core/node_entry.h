#ifndef AEREBORN_CORE_NODE_ENTRY_H
#define AEREBORN_CORE_NODE_ENTRY_H

#include "graph_node.h"
#include <memory>
#include <string>
#include <utility>

namespace aereborn
{

class PortMutes
{
  public:
    PortMask snapshot() const noexcept { return bits_.load(std::memory_order_relaxed); }
    void set(std::size_t port, bool muted) noexcept { set_port_bit(bits_, port_bit(port), muted); }

  private:
    std::atomic<std::uint64_t> bits_{0};
};

/// @brief Shared by the draft and any plan that still renders this instance.
struct NodeEntry
{
    NodeEntry(NodeId id, std::unique_ptr<Node> instance, View<const PortSpec> inputs, View<const PortSpec> outputs,
              bool prepared = false, std::string name = {})
        : id(id), name(std::move(name)), node(std::move(instance)), inputs(inputs), outputs(outputs), prepared(prepared)
    {
    }
    const NodeId id;
    std::string name; // Control-thread only.
    std::unique_ptr<Node> node;
    const View<const PortSpec> inputs;
    const View<const PortSpec> outputs;
    bool prepared;
    bool reset_on_entry = false; // Control-thread only, set when this instance leaves a published plan.

    PortMutes input_mutes;
    PortMutes output_mutes;
};

} // namespace aereborn

#endif // AEREBORN_CORE_NODE_ENTRY_H
