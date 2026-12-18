#include "diag_snapshot.h"
#include "diag/diag_protocol.h"
#include "core/audio_types.h"

namespace aereborn
{

const Json null_value;

const Json &field(const Json &object, const char *key)
{
    const auto found = object.find(key);
    return found == object.end() ? null_value : *found;
}

const Json &item(const Json &array, std::uint64_t index)
{
    return array.is_array() && index < array.size() ? array[static_cast<std::size_t>(index)] : null_value;
}

std::size_t count(const Json &array)
{
    return array.is_array() ? array.size() : 0;
}

const Json::array_t &array_field(const Json &object, const char *key)
{
    static const Json::array_t empty;
    const auto *array = field(object, key).get_ptr<const Json::array_t *>();
    return array ? *array : empty;
}

std::uint64_t number(const Json &value)
{
    return value.is_number_unsigned() ? value.get<std::uint64_t>() : 0;
}

std::uint64_t number(const Json &object, const char *key)
{
    return number(field(object, key));
}

bool flag(const Json &object, const char *key)
{
    return field(object, key) == true;
}

static bool route_address(const Json &address)
{
    return address.is_array() && address.size() == 2 && address[0].is_number_unsigned() &&
           address[1].is_number_unsigned();
}

Snapshot::Snapshot(const std::string &raw_json) : doc(Json::parse(raw_json, nullptr, false))
{
    if (doc.is_discarded())
        throw Error(RetCode::INVFMT, "Invalid diagnostics JSON");
    if (number(doc, "version") != diag_snapshot_version)
        throw Error(RetCode::INVFMT, "Unsupported diagnostics schema version");
    const auto &plan = field(doc, "render_plan");
    if (!field(doc, "engine").is_object() || (doc.contains("render_plan") && !field(plan, "steps").is_array()) ||
        !field(doc, "nodes").is_array() || !field(doc, "connections").is_array() ||
        !field(doc, "backends").is_array())
        throw Error(RetCode::INVFMT, "Invalid diagnostics snapshot: missing engine or graph data");
    for (const auto &value : doc["nodes"])
    {
        const auto id = number(value, "id");
        if (!id || !nodes.emplace(id, &value).second)
            throw Error(RetCode::INVFMT, "Invalid diagnostics snapshot: missing or duplicate node ID");
    }
    for (const auto &value : doc["backends"])
    {
        const auto id = number(value, "node");
        if (nodes.count(id))
            backends.emplace(id, &value);
        else
            detached_backends.push_back(&value);
    }
    for (const auto &value : doc["connections"])
    {
        const auto &from = field(value, "from");
        const auto &to = field(value, "to");
        if (!route_address(from) || !route_address(to))
            throw Error(RetCode::INVFMT, "Invalid diagnostics snapshot: invalid connection address");
        route_index[number(from[0])].outputs.emplace(number(from[1]), &value);
        route_index[number(to[0])].inputs.emplace(number(to[1]), &value);
        planned_connections += flag(value, "in_plan");
    }
    for (const auto &step : array_field(plan, "steps"))
        if (!number(step, "node"))
            throw Error(RetCode::INVFMT, "Invalid diagnostics snapshot: invalid plan node ID");
}

const Json &Snapshot::node(std::uint64_t id) const
{
    const auto found = nodes.find(id);
    return found == nodes.end() ? null_value : *found->second;
}

const Json &Snapshot::backend(std::uint64_t id) const
{
    const auto found = backends.find(id);
    return found == backends.end() ? null_value : *found->second;
}

const Snapshot::NodeRoutes &Snapshot::routes(std::uint64_t id) const
{
    static const NodeRoutes empty;
    const auto found = route_index.find(id);
    return found == route_index.end() ? empty : found->second;
}

} // namespace aereborn
