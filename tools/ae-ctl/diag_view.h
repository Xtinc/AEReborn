#ifndef AEREBORN_AE_CTL_DIAG_VIEW_H
#define AEREBORN_AE_CTL_DIAG_VIEW_H

#include <cstdint>
#include <map>
#include <nlohmann/json.hpp>
#include <ostream>
#include <string>
#include <vector>

namespace aereborn
{

struct DeviceInfo;

/// @brief Escape non-ASCII bytes and terminal control characters in displayed text.
std::string terminal_text(const std::string &text);

/// @brief Render the local audio devices in the same table format as diagnostics listings.
void render_devices(std::ostream &out, const std::vector<DeviceInfo> &devices);

/// @brief Render text diagnostics directly from an indexed JSON snapshot.
class DiagView
{
  public:
    /// @brief Parse and validate one version 1 snapshot.
    /// @throws Error RetCode::INVFMT when the snapshot has an invalid format.
    explicit DiagView(const std::string &raw_json);
    DiagView(const DiagView &) = delete;
    DiagView &operator=(const DiagView &) = delete;

    void render_summary(std::ostream &out) const;
    void render_status(std::ostream &out) const;
    void render_net(std::ostream &out) const;
    void render_nodes(std::ostream &out, const std::string &type_filter = {}) const;
    bool render_node(std::ostream &out, std::uint64_t node_id) const;
    void render_backends(std::ostream &out) const;
    void render_graph(std::ostream &out) const;

  private:
    using Json = nlohmann::json;
    using PortRoutes = std::multimap<std::uint64_t, const Json *>;
    struct NodeRoutes
    {
        PortRoutes inputs;
        PortRoutes outputs;
    };

    const Json &node(std::uint64_t id) const;
    const Json &backend(std::uint64_t id) const;
    const NodeRoutes &routes(std::uint64_t id) const;
    std::string endpoint(const Json &address) const;
    void render_node_routing(std::ostream &out, std::uint64_t id, const Json &value) const;
    void render_node_runtime(std::ostream &out, std::uint64_t id, const Json &value) const;

    const Json doc_;
    std::map<std::uint64_t, const Json *> nodes_;
    std::map<std::uint64_t, const Json *> backends_;
    std::vector<const Json *> detached_backends_;
    std::map<std::uint64_t, NodeRoutes> routes_;
    std::size_t planned_connections_ = 0;
};

} // namespace aereborn

#endif // AEREBORN_AE_CTL_DIAG_VIEW_H
