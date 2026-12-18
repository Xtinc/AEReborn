#ifndef AEREBORN_AE_CTL_DIAG_VIEW_H
#define AEREBORN_AE_CTL_DIAG_VIEW_H

#include "diag_snapshot.h"
#include "term_ui.h"

namespace aereborn
{

/// @brief Render text diagnostics directly from an indexed JSON snapshot.
class DiagView
{
  public:
    explicit DiagView(const std::string &raw_json) : snapshot_(raw_json) {}

    std::uint64_t find_node(const std::string &name) const
    {
        for (const auto &node : snapshot_.nodes)
            if (field(*node.second, "name") == name)
                return node.first;
        return 0;
    }

    bool has_journal() const { return number(snapshot_.doc["engine"], "journal_seq") != 0; }

    void render_status(UiWriter &ui, bool detailed = true) const;
    void render_net(UiWriter &ui) const;
    void render_nodes(UiWriter &ui, const std::string &type_filter = {}) const;
    bool render_node(UiWriter &ui, std::uint64_t node_id) const;
    void render_backends(UiWriter &ui) const;
    void render_graph(UiWriter &ui) const;
    void render_plan(UiWriter &ui) const;
    std::string graph_svg() const;
    void render_meters(UiWriter &ui) const;

  private:
    void render_summary(UiWriter &ui) const;
    void append_meter(Table &table, const Glyphs &glyphs, std::uint64_t id, const Json &value) const;
    std::string endpoint(const Json &address) const;
    void render_node_routing(UiWriter &ui, std::uint64_t id, const Json &value) const;
    void render_plan_order(UiWriter &ui) const;
    void render_connections(UiWriter &ui) const;
    void render_off_plan_nodes(UiWriter &ui) const;

    const Snapshot snapshot_;
};

} // namespace aereborn

#endif // AEREBORN_AE_CTL_DIAG_VIEW_H
