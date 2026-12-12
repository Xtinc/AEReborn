#ifndef AEREBORN_APP_DIAG_METERS_H
#define AEREBORN_APP_DIAG_METERS_H

#include "aereborn_cpp.h"
#include <set>
#include <string>

namespace aereborn
{
class GraphService;

/// @brief Control-thread owner of diagnostic probes shared across client sessions.
class DiagMeters
{
  public:
    explicit DiagMeters(GraphService &graph) : graph_(graph) {}
    std::string execute(const std::string &command);

  private:
    using MeterSet = std::set<NodeId>;
    std::string attach_meter(NodeId from);
    std::string detach_meter(NodeId id);
    std::string detach_all_meters();
    std::string remove_meters(MeterSet::iterator first, MeterSet::iterator last);
    // Remove stale IDs in the selected range and return its first remaining entry.
    MeterSet::iterator prune_meters(MeterSet::iterator first, MeterSet::iterator last);
    void require_clean_draft() const;

    GraphService &graph_;
    MeterSet diag_meters_;
};

} // namespace aereborn

#endif // AEREBORN_APP_DIAG_METERS_H
