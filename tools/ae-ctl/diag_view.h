#ifndef AEREBORN_AE_CTL_DIAG_VIEW_H
#define AEREBORN_AE_CTL_DIAG_VIEW_H

#include "term_ui.h"
#include <cstdint>
#include <map>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace aereborn
{

struct DeviceInfo;

/// @brief Render the local audio devices in the same table format as diagnostics listings.
void render_devices(UiWriter &ui, const std::vector<DeviceInfo> &devices);
inline void render_devices(std::ostream &out, const std::vector<DeviceInfo> &devices)
{
    UiWriter ui(out);
    render_devices(ui, devices);
}

/// @brief Render text diagnostics directly from an indexed JSON snapshot.
class DiagView
{
  public:
    /// @brief Parse and validate one version 1 snapshot.
    /// @throws Error RetCode::INVFMT when the snapshot has an invalid format.
    explicit DiagView(const std::string &raw_json);
    DiagView(const DiagView &) = delete;
    DiagView &operator=(const DiagView &) = delete;

    void render_summary(UiWriter &ui) const;
    void render_status(UiWriter &ui) const;
    void render_net(UiWriter &ui) const;
    void render_nodes(UiWriter &ui, const std::string &type_filter = {}) const;
    bool render_node(UiWriter &ui, std::uint64_t node_id) const;
    void render_backends(UiWriter &ui) const;
    void render_graph(UiWriter &ui) const;

    void render_summary(std::ostream &out) const { UiWriter ui(out); render_summary(ui); }
    void render_status(std::ostream &out) const { UiWriter ui(out); render_status(ui); }
    void render_net(std::ostream &out) const { UiWriter ui(out); render_net(ui); }
    void render_nodes(std::ostream &out, const std::string &filter = {}) const
    {
        UiWriter ui(out);
        render_nodes(ui, filter);
    }
    bool render_node(std::ostream &out, std::uint64_t id) const { UiWriter ui(out); return render_node(ui, id); }
    void render_backends(std::ostream &out) const { UiWriter ui(out); render_backends(ui); }
    void render_graph(std::ostream &out) const { UiWriter ui(out); render_graph(ui); }

  private:
    using Json = nlohmann::ordered_json;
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
    void render_node_routing(UiWriter &ui, std::uint64_t id, const Json &value) const;

    const Json doc_;
    std::map<std::uint64_t, const Json *> nodes_;
    std::map<std::uint64_t, const Json *> backends_;
    std::vector<const Json *> detached_backends_;
    std::map<std::uint64_t, NodeRoutes> routes_;
    std::size_t planned_connections_ = 0;
};

} // namespace aereborn

#endif // AEREBORN_AE_CTL_DIAG_VIEW_H
