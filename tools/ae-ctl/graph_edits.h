#ifndef AEREBORN_AE_CTL_GRAPH_EDITS_H
#define AEREBORN_AE_CTL_GRAPH_EDITS_H

#include "core/audio_types.h"
#include "diag_snapshot.h"

namespace aereborn
{

class UiWriter;

/// A session's net changes relative to one immutable, clean host snapshot.
class GraphEdits
{
  public:
    explicit GraphEdits(const std::string &raw);
    NodeId resolve(NodeId id, const std::string &name) const;
    void set_input(NodeId to, NodeId from); // Empty source means unlink.
    void pause(NodeId node, bool paused);
    std::size_t size() const { return routes_.size() + pauses_.size(); }
    void diff(UiWriter &ui) const;
    std::string request() const;

  private:
    std::string label(NodeId id, bool port = true) const;
    const Json &spec(NodeId port, bool input) const;
    struct RouteChange
    {
        NodeId before;
        NodeId after;
    };
    RouteChange route(NodeId to) const;

    Snapshot base_;
    std::uint64_t plan_;
    std::map<NodeId, RouteChange> routes_; // One change per destination input.
    std::map<NodeId, bool> pauses_;
};

} // namespace aereborn

#endif
