#include "diag_meters.h"
#include "diag/diag_commands.h"
#include "graph_service.h"
#include "plugins/dsp_nodes.h"
#include <iterator>
#include <locale>
#include <sstream>

using namespace aereborn;
namespace meter = aereborn::meter_command;

constexpr std::size_t max_diag_meters = 16;

std::string DiagMeters::execute(const std::string &command)
{
    std::istringstream input(command);
    input.imbue(std::locale::classic());
    std::string verb, target, port, extra;
    input >> verb >> target >> port >> extra;
    const bool attaching = verb == meter::attach, detaching = verb == meter::detach;
    if (!attaching && !detaching && verb != meter::reset)
        throw Error(RetCode::EPARAM, "unknown control command");
    if (target.empty() || !extra.empty() || (attaching ? port.empty() : !port.empty()))
        throw Error(RetCode::EPARAM, "invalid control command arguments");
    if (detaching && target == meter::all)
        return detach_all_meters();

    const auto id = parse_diag_node_id(target);
    if (!id)
        throw Error(RetCode::EPARAM, "invalid node ID");
    if (attaching)
    {
        std::size_t index = 0;
        const auto result = parse_diag_output_port(port, index);
        if (!result)
            throw Error(result, result == RetCode::EPARAM ? "invalid output port" : result.what());
        return attach_meter(id[index]);
    }
    if (detaching)
        return detach_meter(id);

    graph_.node<Meter>(id).reset_hold();
    return meter::ok;
}

void DiagMeters::require_clean_draft() const
{
    if (graph_.dirty())
        throw Error(RetCode::ESTATE, "draft has uncommitted changes");
}

DiagMeters::MeterSet::iterator DiagMeters::prune_meters(MeterSet::iterator first, MeterSet::iterator last)
{
    auto live = last;
    for (auto it = first; it != last;)
    {
        if (!graph_.find_node<Meter>(*it))
            it = diag_meters_.erase(it);
        else
        {
            if (live == last)
                live = it;
            ++it;
        }
    }
    return live;
}

std::string DiagMeters::attach_meter(NodeId from)
{
    require_clean_draft();
    const auto spec = graph_.output_spec(from);
    if (!graph_.in_plan(from))
        throw Error(RetCode::ESTATE, "source node is not in the current plan");
    if (spec.format != SampleFormat::F32P)
        throw Error(RetCode::INVFMT, "meter requires an F32P output");
    if (diag_meters_.size() >= max_diag_meters)
    {
        prune_meters(diag_meters_.begin(), diag_meters_.end());
        if (diag_meters_.size() >= max_diag_meters)
            throw Error(RetCode::TOOLARGE,
                        "at most " + std::to_string(max_diag_meters) + " diagnostic meters can be attached");
    }

    NodeId id;
    std::string reply;
    auto rollback = make_scope_exit([&]() noexcept { diag_meters_.erase(id); });
    graph_.edit_nodes([&] {
        id = graph_.add_node(std::make_unique<Meter>(spec.bandwidth, spec.channels));
        diag_meters_.insert(id);
        reply = meter::id_prefix + std::to_string(id.node());
        graph_.connect(from, id);
    });
    rollback.dismiss();
    return reply;
}

std::string DiagMeters::detach_meter(NodeId id)
{
    require_clean_draft();
    const auto first = diag_meters_.find(id);
    if (first == diag_meters_.end())
        throw Error(RetCode::EPARAM, "node is not a diagnostic meter");
    return remove_meters(first, std::next(first));
}

std::string DiagMeters::detach_all_meters()
{
    require_clean_draft();
    return remove_meters(diag_meters_.begin(), diag_meters_.end());
}

std::string DiagMeters::remove_meters(MeterSet::iterator first, MeterSet::iterator last)
{
    first = prune_meters(first, last);
    const auto count = std::distance(first, last);
    auto reply = meter::count_prefix + std::to_string(count);
    if (!count)
        return reply;

    graph_.edit_nodes([&] {
        for (auto it = first; it != last; ++it)
            graph_.remove(*it);
    });
    diag_meters_.erase(first, last);
    return reply;
}
