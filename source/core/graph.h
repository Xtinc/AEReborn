#ifndef AEREBORN_CORE_GRAPH_H
#define AEREBORN_CORE_GRAPH_H

#include "node_entry.h"
#include <map>
#include <vector>

namespace aereborn
{

[[noreturn]] void throw_unexpected_node_type(NodeId id, const Node &node);

/// @brief Control-thread graph. Copies share node instances, but own their edits.
class Graph
{
  public:
    PortSpec output_spec(NodeId port) const;
    NodeId add_node(std::unique_ptr<Node> instance, BlockPeriod prepare_period = {});
    template <class T, class... Args> NodeId emplace_node(Args &&...args)
    {
        return add_node(std::make_unique<T>(std::forward<Args>(args)...));
    }

    void set_name(NodeId id, const std::string &name);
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
    /// Keep a removed endpoint alive until its binding releases the borrowed node.
    std::shared_ptr<const NodeEntry> retain_entry(NodeId id) const;
    Node *node(NodeId id);
    const Node *node(NodeId id) const;
    template <class T> T *node(NodeId id)
    {
        auto *instance = node(id);
        if (auto *typed = dynamic_cast<T *>(instance))
            return typed;
        throw_unexpected_node_type(id, *instance);
    }

    const Node *node_if_present(NodeId id) const noexcept;
    bool paused(NodeId id) const;
    ConnId connect(NodeId from, NodeId to);
    void disconnect(ConnId id);
    void disconnect(NodeId to);
    std::vector<NodeId> draft_nodes() const;
    std::vector<Connection> draft_connections() const;

    bool dirty() const noexcept { return dirty_; }

    void mark_clean() noexcept { dirty_ = false; }

  private:
    friend struct PlanBuilder;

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
    NodeId find_by_name(const std::string &name) const;
    NodeId source_of(ConnId id) const noexcept;
    bool would_cycle(NodeId from, NodeId to) const;
    Connections::iterator erase_connection(Connections::iterator connection) noexcept;

    Nodes nodes_;
    Connections connections_;
    bool dirty_ = true;
};

} // namespace aereborn

#endif // AEREBORN_CORE_GRAPH_H
