#ifndef AEREBORN_AE_CTL_DIAG_FORMAT_H
#define AEREBORN_AE_CTL_DIAG_FORMAT_H

#include "diag_snapshot.h"
#include "term_ui.h"
#include <algorithm>
#include <type_traits>

namespace aereborn
{

template <typename Text>
void append(Text &result, const std::common_type_t<Text> &value, const char *separator)
{
    if (!value.empty())
    {
        if (!result.empty())
            result += separator;
        result += value;
    }
}

enum class QueueLabel { Bar, PercentOnly, WithFrames, WithCapacity };

enum class NodeView { Generic, Endpoint, Matrix, Mixer, Player, NetTx, NetRx, Meter };

std::string text(const Json &object, const char *key, const char *fallback = "-");
bool has_node_name(const Json &node);
void append_node_name(Table::Row &row, const Json &node, bool show_names);
std::string name_suffix(const Json &node);
std::string node_label(const Json &node);
std::string fmt_number(double value);
std::string fixed(double value, int digits, bool sign = false);
std::string decimal(const Json &object, const char *key, int digits, bool sign = false);
std::string lower(std::string value);
Style state_style(const std::string &state);
StyledText styled_state(const std::string &state);
StyledText styled_badge(const std::string &text, Style style);
StyledText styled_node_state(const Json &node, bool bracketed = false);
std::string section_count(std::size_t count);
std::string fmt_spec(const Json &port, bool omit_f32p = false);
StyledText styled_error_count(const std::string &label, std::uint64_t count);
StyledText styled_queue_bar(const Glyphs &glyphs, const Json &frames, std::uint64_t capacity,
                                   QueueLabel label = QueueLabel::Bar);
StyledText styled_queue_bar(const Glyphs &glyphs, const Json &queue, QueueLabel label = QueueLabel::Bar);
StyledText styled_meter_bar(const Glyphs &glyphs, const Json &meter, int cells = 12);
std::string fmt_dbfs(const Json &value, const char *unit = "dB");
std::string fmt_count(std::uint64_t count);
std::string fmt_duration(std::uint64_t seconds);
std::string fmt_loss(std::uint64_t frames, std::uint64_t rate);
std::string fmt_xruns(const Json &node, bool compact = false);
bool active_voice(const Json &voice);
std::string hresult(const Json &backend);
const char *backend_mode(const Json &backend);
std::string backend_features(const Json &driver, bool spaced);
bool has_error(const Json &status);
bool alert_error(const Json &status);
std::string backend_error(const Json &driver);
StyledText styled_error(const Json &status);
const Json &backend_drift(const Json &driver);
std::string fmt_drift(const Json &drift, const char *missing = "-");
bool large_drift(const Json &drift);
std::string fmt_target(const std::string &value);
std::string quote_terminal(const std::string &value);
std::string backend_target(const Json &node, const Json &driver);
bool distinct_backend_error(const Json &device, const Json &driver);
void append_endpoint_errors(StyledText &result, const Json &device, const Json &driver);
NodeView node_view(const Json &type);
std::string node_spec(const Json &value, bool detailed);
std::string compact_queue(const Json &queue);
std::string fmt_backend_family(const std::string &type);
bool hardware_drift_alert(const Json &drift, const std::string &family);
std::string unavailable_device_state(const Json &device);
std::string endpoint_backend(const Json &driver, const std::string &unavailable, bool inline_state);
void add_alert(Table &alerts, const std::string &source, const std::string &message);
void render_alerts(UiWriter &ui, const Table &alerts);
std::string token_text(const Json &endpoint, const char *key);
std::string tx_identity(const Json &tx);
StyledText tx_node_summary(const Json &node);
StyledText rx_node_summary(const Json &rx);
void render_tx_node(UiWriter &ui, const Json &node);
void render_rx_node(UiWriter &ui, const Json &node);
StyledText mixer_tags(const Json &slot, bool bracketed, bool muted);
std::string format_node_alerts(const Json &node, bool bracketed);
bool priority_outputs(const std::string &type);

struct MatrixMap
{
    struct Row
    {
        std::string label, expression;
    };
    explicit MatrixMap(const Json &node, UiMode mode = UiMode::Rich);

    std::vector<Row> rows;
    bool identity = false;
};

struct PlayerView
{
    explicit PlayerView(const Json &node)
        : PlayerView(field(node, "player_status"), field(node, "player"))
    {
    }

    const Json::array_t &voices;
    const Json &slots;
    std::size_t total;
    std::uint64_t capacity;
    bool offline;

  private:
    PlayerView(const Json &status, const Json &player)
        : voices(array_field(status, "voices")), slots(field(player, "slots")),
          total(std::max(voices.size(), count(slots))), capacity(number(player, "capacity")),
          offline(field(status, "online") == false)
    {
    }
};

struct NetworkEndpoint
{
    std::uint64_t id;
    const Json &node;
    const Json &data;
};

struct NetworkView
{
    bool add(std::uint64_t id, const Json &node)
    {
        const auto &tx = field(node, "net_tx");
        const bool sender = tx.is_object();
        const auto &data = sender ? tx : field(node, "net_rx");
        if (!sender && !data.is_object())
            return false;

        (sender ? senders : receivers).push_back({id, node, data});
        if (!sender)
            receive_errors = std::max(receive_errors, number(data, "receive_errors"));
        else if (session_ip.empty())
            session_ip = text(tx, "session_ip", "");
        if (!listen_port)
            listen_port = number(data, "listen_port");
        return true;
    }

    bool empty() const { return senders.empty() && receivers.empty(); }

    std::vector<NetworkEndpoint> senders;
    std::vector<NetworkEndpoint> receivers;
    std::string session_ip;
    std::uint64_t receive_errors = 0;
    std::uint64_t listen_port = 0;
};

void append_voice_rows(Table &table, const PlayerView &player, const Glyphs &glyphs,
                              const std::string &node_prefix = "");
bool network_node_has_alert(const Json &node);
void append_network_alerts(Table &alerts, const NetworkView &net);
void render_network_summary(UiWriter &ui, const NetworkView &net);
bool node_has_alert(const Json &value, const Json &driver);
Table make_meters_table();
void render_meter_table(UiWriter &ui, const Table &table);

} // namespace aereborn

#endif // AEREBORN_AE_CTL_DIAG_FORMAT_H
