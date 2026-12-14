#ifndef AEREBORN_CORE_DRAFT_GRAPH_H
#define AEREBORN_CORE_DRAFT_GRAPH_H

#include "graph_node.h"
#include <atomic>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace aereborn
{

struct PortMute
{
    std::atomic<bool> muted{false};

    bool get() const noexcept { return muted.load(std::memory_order_relaxed); }
    void set(bool value) noexcept { muted.store(value, std::memory_order_relaxed); }
};

struct NodeName
{
    std::string text;
    bool shared = false; // Device selectors and WAV basenames can identify multiple endpoints.
};

/// @brief Shared by the draft and any plan that still renders this instance.
struct NodeEntry
{
    NodeEntry(NodeId id, std::unique_ptr<Node> instance, View<const PortSpec> inputs, View<const PortSpec> outputs,
              bool prepared = false, NodeName name = {})
        : id(id), name(std::move(name)), node(std::move(instance)), inputs(inputs), outputs(outputs), prepared(prepared),
          input_mutes(inputs.size()), output_mutes(outputs.size())
    {
    }
    const NodeId id;
    const NodeName name;
    std::unique_ptr<Node> node;
    const View<const PortSpec> inputs;
    const View<const PortSpec> outputs;
    bool prepared;
    bool reset_on_entry = false; // Control-thread only, set when this instance leaves a published plan.

    std::vector<PortMute> input_mutes;
    std::vector<PortMute> output_mutes;
};

struct Link
{
    static constexpr auto unconnected = std::numeric_limits<std::size_t>::max();
    std::size_t node_index = unconnected;
    std::size_t port_index = 0;
};

using NodeIndex = std::map<NodeId, std::size_t>;

/// @brief Execution order and its inverse, retained for control-side plan changes.
struct PlanOrder
{
    std::vector<NodeId> ids;
    NodeIndex index;
    bool contains(NodeId id) const noexcept { return index.count(id.base()) != 0; }
};

struct Topology
{
    std::vector<std::shared_ptr<NodeEntry>> nodes;
    NodeIndex index;
    std::vector<Link> links;
    std::vector<Connection> connections;
};

/// @brief Control-thread graph. Copies share node instances, but own their edits.
class DraftGraph
{
  public:
    PortSpec output_spec(NodeId port) const;
    NodeId add_node(std::unique_ptr<Node> instance, BlockPeriod prepare_period = {},
                    NodeName name = {});
    NodeId lookup(const std::string &name) const;
    void remove_node(NodeId id);

    /// @brief Roll back an insertion before the new node can have connections.
    void discard_new_node(NodeId id, bool previously_dirty) noexcept
    {
        nodes_.erase(id);
        dirty_ = previously_dirty;
    }

    void replace_node(NodeId id, std::unique_ptr<Node> replacement);
    void set_paused(NodeId id, bool paused);
    void set_imute(NodeId input, bool muted);
    void set_omute(NodeId output, bool muted);
    const NodeEntry &entry(NodeId id) const;
    Node *node(NodeId id) const;
    const Node *node_if_present(NodeId id) const noexcept;
    bool paused(NodeId id) const;
    ConnId connect(NodeId from, NodeId to);
    void disconnect(ConnId id);
    void disconnect_input(NodeId to);
    std::vector<NodeId> draft_nodes() const;
    std::vector<Connection> draft_connections() const;
    Topology resolve() const;

    bool owns(const NodeEntry &entry) const noexcept
    {
        const auto found = nodes_.find(entry.id);
        return found != nodes_.end() && found->second.entry.get() == &entry;
    }

    void reset_nodes() noexcept
    {
        for (const auto &item : nodes_)
            item.second.entry->node->reset();
    }

    bool dirty() const noexcept
    {
        return dirty_;
    }

    void mark_clean() noexcept
    {
        dirty_ = false;
    }

  private:
    struct DraftNode
    {
        std::shared_ptr<NodeEntry> entry;
        std::vector<ConnId> inputs;
        bool paused = false;
    };
    struct ConnectionPorts
    {
        NodeId from;
        NodeId to;
    };
    using Nodes = std::map<NodeId, DraftNode>;
    using Connections = std::map<ConnId, ConnectionPorts>;
    NodeId source_of(ConnId id) const noexcept;
    bool would_cycle(NodeId from, NodeId to) const;
    Connections::iterator erase_connection(Connections::iterator connection) noexcept;
    void visit(const DraftNode &draft, Topology &topology) const;

    Nodes nodes_;
    Connections connections_;
    bool dirty_ = true;
};

} // namespace aereborn

#endif // AEREBORN_CORE_DRAFT_GRAPH_H
