#ifndef AEREBORN_AE_CTL_DIAG_SNAPSHOT_H
#define AEREBORN_AE_CTL_DIAG_SNAPSHOT_H

#include <cstdint>
#include <map>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace aereborn
{

using Json = nlohmann::ordered_json;
extern const Json null_value;
const Json &field(const Json &object, const char *key);
const Json &item(const Json &array, std::uint64_t index);
std::size_t count(const Json &array);
const Json::array_t &array_field(const Json &object, const char *key);
std::uint64_t number(const Json &value);
std::uint64_t number(const Json &object, const char *key);
bool flag(const Json &object, const char *key);

/// @brief Own one immutable JSON document. Index entries borrow from that document.
struct Snapshot
{
    /// @brief Parse and validate one version 1 snapshot.
    /// @throws Error RetCode::INVFMT when the snapshot has an invalid format.
    explicit Snapshot(const std::string &raw_json);
    Snapshot(const Snapshot &) = delete;
    Snapshot &operator=(const Snapshot &) = delete;

    using PortRoutes = std::multimap<std::uint64_t, const Json *>;
    struct NodeRoutes
    {
        PortRoutes inputs;
        PortRoutes outputs;
    };

    const Json &node(std::uint64_t id) const;
    const Json &backend(std::uint64_t id) const;
    const NodeRoutes &routes(std::uint64_t id) const;

    const Json doc;
    std::map<std::uint64_t, const Json *> nodes;
    std::map<std::uint64_t, const Json *> backends;
    std::vector<const Json *> detached_backends;
    std::map<std::uint64_t, NodeRoutes> route_index;
    std::size_t planned_connections = 0;
};

} // namespace aereborn

#endif // AEREBORN_AE_CTL_DIAG_SNAPSHOT_H
