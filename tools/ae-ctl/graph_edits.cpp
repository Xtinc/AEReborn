#include "graph_edits.h"
#include "diag/diag_commands.h"
#include "diag_format.h"
#include <algorithm>

namespace aereborn
{

GraphEdits::GraphEdits(const std::string &raw) : base_(raw)
{
    const auto &engine = field(base_.doc, "engine");
    if (!field(engine, "plan").is_number_unsigned() || !field(engine, "dirty").is_boolean())
        throw Error(RetCode::INVFMT, "Missing host plan or draft state");
    if (flag(engine, "dirty"))
        throw Error(RetCode::ESTATE, "Host draft has uncommitted changes");
    plan_ = number(engine, "plan");
}

NodeId GraphEdits::resolve(NodeId id, const std::string &name) const
{
    const auto &nodes = base_.nodes;
    const auto found = id ? nodes.find(id.node()) : std::find_if(nodes.begin(), nodes.end(), [&](const auto &entry) {
        return field(*entry.second, "name") == name;
    });
    const auto resolved = found == nodes.end() ? NodeId{} : NodeId::make(found->first);
    if (!resolved)
        throw Error(RetCode::ENODE, "Unknown node " + (id ? "#" + std::to_string(id.node()) : "@" + name));
    return resolved;
}

std::string GraphEdits::label(NodeId id, bool port) const
{
    if (!id)
        return "Empty";
    const auto name = name_suffix(base_.node(id.node()));
    const auto node = name.empty() ? "#" + std::to_string(id.node()) : name.substr(1);
    return port ? node + ":" + std::to_string(id.port()) : node;
}

const Json &GraphEdits::spec(NodeId port, bool input) const
{
    const auto &ports = field(base_.node(port.node()), input ? "inputs" : "outputs");
    const auto &value = item(ports, port.port());
    if (!value.is_object())
        throw Error(RetCode::EPORT, std::string(input ? "Invalid input " : "Invalid output ") + label(port));
    return value;
}

GraphEdits::RouteChange GraphEdits::route(NodeId to) const
{
    const auto pending = routes_.find(to);
    if (pending != routes_.end())
        return pending->second;

    const auto &inputs = base_.routes(to.node()).inputs;
    const auto it = inputs.find(to.port());
    if (it == inputs.end())
        return {};
    const auto &from = field(*it->second, "from");
    const auto source = NodeId::make(number(from[0]), static_cast<std::size_t>(number(from[1])));
    return {source, source};
}

void GraphEdits::set_input(NodeId to, NodeId from)
{
    const auto &input = spec(to, true);
    const auto change = route(to);
    if (from)
    {
        if (change.after)
            throw Error(RetCode::INPUTBUSY, label(to) + " already connected to " + label(change.after) +
                                               ". Use unlink first.");
        const auto &output = spec(from, false);
        for (const auto *key : {"rate", "channels", "format"})
            if (field(output, key) != field(input, key))
                throw Error(RetCode::INVFMT, label(from) + " -> " + label(to) + ": " + key + " mismatch");
    }
    else if (!change.after)
        throw Error(RetCode::ECONN, label(to) + " is not connected");

    if (from == change.before)
        routes_.erase(to);
    else
        routes_[to] = {change.before, from};
}

void GraphEdits::pause(NodeId node, bool paused)
{
    if (flag(base_.node(node.node()), "paused") == paused)
        pauses_.erase(node);
    else
        pauses_[node] = paused;
}

void GraphEdits::diff(UiWriter &ui) const
{
    ui.line("Pending changes (plan " + std::to_string(plan_) + ")");
    for (const auto &entry : routes_)
        ui.line("  " + label(entry.first) + "  " + label(entry.second.before) + " -> " + label(entry.second.after));
    for (const auto &entry : pauses_)
        ui.line("  " + label(entry.first, false) + "  pause " + (entry.second ? "off -> on" : "on -> off"));
}

std::string GraphEdits::request() const
{
    namespace control = control_command;
    const auto port = [](NodeId id) {
        return std::to_string(id.node()) + " " + std::to_string(id.port());
    };
    std::string body = std::string(control::commit) + " " + std::to_string(plan_);
    for (const auto &entry : routes_)
    {
        const auto to = port(entry.first);
        if (entry.second.before)
            body += ' ' + std::string(control::unlink) + ' ' + to;
        if (entry.second.after)
            body += ' ' + std::string(control::link) + ' ' + port(entry.second.after) + ' ' + to;
    }
    for (const auto &entry : pauses_)
        body += ' ' + diag_verb(control::pause, entry.first) + ' ' + (entry.second ? control::on : control::off);
    return body;
}

} // namespace aereborn
