#include "diag_view.h"
#include "audio_types.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <initializer_list>
#include <locale>
#include <set>
#include <sstream>
#include <type_traits>
#include <utility>

namespace aereborn
{

using Json = nlohmann::ordered_json;
static const Json null_value;

static const Json &field(const Json &object, const char *key)
{
    const auto found = object.find(key);
    return found == object.end() ? null_value : *found;
}

static const Json &item(const Json &array, std::uint64_t index)
{
    return array.is_array() && index < array.size() ? array[static_cast<std::size_t>(index)] : null_value;
}

static std::size_t count(const Json &array)
{
    return array.is_array() ? array.size() : 0;
}

static const Json::array_t &array_field(const Json &object, const char *key)
{
    static const Json::array_t empty;
    const auto *array = field(object, key).get_ptr<const Json::array_t *>();
    return array ? *array : empty;
}

static std::uint64_t number(const Json &value)
{
    return value.is_number_unsigned() ? value.get<std::uint64_t>() : 0;
}

static std::uint64_t number(const Json &object, const char *key)
{
    return number(field(object, key));
}

static bool flag(const Json &object, const char *key)
{
    return field(object, key) == true;
}

static std::string text(const Json &object, const char *key, const char *fallback = "-")
{
    const auto &value = field(object, key);
    return value.is_string() ? terminal_text(value.get_ref<const std::string &>()) : fallback;
}

static std::string fixed(double value, int digits, bool sign = false)
{
    std::ostringstream out;
    out.imbue(std::locale::classic());
    if (sign)
        out << std::showpos;
    out << std::fixed << std::setprecision(digits) << value;
    return out.str();
}

static std::string decimal(const Json &object, const char *key, int digits, bool sign = false)
{
    const auto &value = field(object, key);
    return value.is_number() ? fixed(value.get<double>(), digits, sign) : "-";
}

static std::string lower(std::string value)
{
    for (auto &ch : value)
        if (ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch + ('a' - 'A'));
    return value;
}

static Style state_style(const std::string &state)
{
    const auto name = lower(state);
    if (name == "run" || name == "running" || name == "online" || name == "playing" || name == "draining")
        return Style::Ok;
    if (name == "ready")
        return Style::Accent;
    if (name == "paused" || name == "pause*" || name == "waiting" || name == "priming" || name == "prefill")
        return Style::Warn;
    if (name == "failed" || name == "devlost" || name == "fault")
        return Style::Error;
    if (name == "off-plan" || name == "offline" || name == "stopped" || name == "idle" || name == "-")
        return Style::Dim;
    return Style::Plain;
}

static StyledText styled_state(const std::string &state)
{
    return StyledText(state, state_style(state));
}

static StyledText styled_badge(const std::string &text, Style style)
{
    return StyledText('[' + text + ']', style);
}

static StyledText styled_node_state(const Json &node, bool bracketed = false)
{
    const bool paused = flag(node, "paused");
    const bool in_plan = flag(node, "in_plan");
    const auto *label = paused ? (in_plan ? "PAUSE*" : "PAUSED") : (in_plan ? "RUN" : "OFF-PLAN");
    const auto style = paused ? Style::Warn : in_plan ? Style::Ok : Style::Dim;
    return bracketed ? styled_badge(label, style) : StyledText(label, style);
}

static std::string section_count(std::size_t count)
{
    return '(' + std::to_string(count) + ')';
}

static std::string rate_name(std::uint64_t rate)
{
    auto result = std::to_string(rate / 1000);
    if (const auto rest = rate % 1000)
    {
        auto digits = std::to_string(1000 + rest).substr(1);
        digits.erase(digits.find_last_not_of('0') + 1);
        result += '.' + digits;
    }
    return result + 'k';
}

static std::string fmt_spec(const Json &port, bool omit_f32p = false)
{
    const auto rate = number(port, "rate");
    if (!rate)
        return "-";
    const auto format = text(port, "format", "");
    auto result = rate_name(rate) + '/' + std::to_string(number(port, "channels")) + "ch";
    if (!format.empty() && !(omit_f32p && format == "F32P"))
        result += ' ' + format;
    return result;
}

static StyledText styled_error_count(const std::string &label, std::uint64_t count, const char *suffix = "")
{
    return StyledText(label + std::to_string(count) + suffix, count ? Style::Error : Style::Plain);
}

template <typename Text>
static void append(Text &result, const std::common_type_t<Text> &value, const char *separator)
{
    if (!value.empty())
    {
        if (!result.empty())
            result += separator;
        result += value;
    }
}

static int queue_percent(const Json &frames, std::uint64_t capacity)
{
    if (!frames.is_number_unsigned() || capacity == 0)
        return -1;
    return static_cast<int>(100.0 * (static_cast<double>(std::min(number(frames), capacity)) /
                                    static_cast<double>(capacity)) + 0.5);
}

static std::string fmt_pct(int percent)
{
    if (percent < 0)
        return "   -";
    const auto digits = std::to_string(percent);
    return std::string(3 - digits.size(), ' ') + digits + '%';
}

enum class QueueLabel { Percent, WithFrames, WithCapacity };

static StyledText styled_queue_bar(const Glyphs &glyphs, const Json &frames, std::uint64_t capacity,
                                   QueueLabel label = QueueLabel::Percent)
{
    const auto percent = queue_percent(frames, capacity);
    const auto filled = percent < 0 ? 0 : (percent + 5) / 10;
    const bool boundary = percent >= 0 && (percent <= 10 || percent >= 90);
    auto result = StyledText(glyphs.bar_open);
    result.repeat(glyphs.bar_fill, filled, Style::Ok).repeat(glyphs.bar_empty, 10 - filled, Style::Dim);
    result += std::string(glyphs.bar_close) + ' ';
    result += StyledText(fmt_pct(percent), boundary ? Style::Warn : percent < 0 ? Style::Dim : Style::Plain);
    if (label != QueueLabel::Percent)
    {
        result += " (" + (frames.is_number_unsigned() ? std::to_string(number(frames)) : "-");
        if (label == QueueLabel::WithCapacity)
            result += '/' + std::to_string(capacity);
        result += ")";
    }
    return result;
}

static StyledText styled_queue_bar(const Glyphs &glyphs, const Json &queue, QueueLabel label = QueueLabel::Percent)
{
    return styled_queue_bar(glyphs, field(queue, "frames"), number(queue, "capacity"), label);
}

static StyledText styled_xruns(std::uint64_t underrun, std::uint64_t overflow)
{
    std::string result;
    if (underrun)
        result = "u:" + std::to_string(underrun) + 'f';
    if (overflow)
        append(result, "o:" + std::to_string(overflow) + 'f', " ");
    return result.empty() ? StyledText("-", Style::Dim) : StyledText(std::move(result), Style::Error);
}

struct MixerFlag
{
    const char *key;
    const char *tag;
    const char *summary;
};

static constexpr MixerFlag mixer_flags[] = {
    {"high", "HIGH", "high"}, {"muted", "MUTE", "mute"}, {"suppressed", "SUPP", "supp"}
};

static StyledText mixer_tags(const Json &slot, bool bracketed)
{
    StyledText result;
    for (const auto &entry : mixer_flags)
        if (flag(slot, entry.key))
            append(result, bracketed ? styled_badge(entry.tag, Style::Warn) : StyledText(entry.tag, Style::Warn),
                   bracketed ? " " : ", ");
    return result;
}

static std::string mixer_summary(const Json &value, std::size_t connected)
{
    const auto &slots = array_field(value, "slots");
    auto result = std::to_string(connected) + '/' + std::to_string(count(field(value, "inputs"))) + " I";
    for (const auto &entry : mixer_flags)
    {
        std::string indexes;
        for (std::size_t i = 0; i < slots.size(); ++i)
            if (flag(slots[i], entry.key))
                append(indexes, std::to_string(i), ",");
        if (!indexes.empty())
            result += ' ' + std::string(entry.summary) + ":[" + indexes + ']';
    }
    return result;
}

static bool active_voice(const Json &voice)
{
    const auto &phase = field(voice, "phase");
    return phase.is_string() && phase != "idle";
}

static std::string hresult(const Json &backend)
{
    if (!field(backend, "hresult").is_number_unsigned())
        return {};
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << "0x" << std::hex << std::uppercase << std::setw(8) << std::setfill('0')
        << static_cast<std::uint32_t>(number(backend, "hresult"));
    return out.str();
}

static const char *backend_mode(const Json &backend)
{
    if (!flag(backend, "active"))
        return "passive";
    return flag(backend, "async") ? "async" : "sync";
}

static std::string backend_features(const Json &driver, bool bracketed)
{
    const std::pair<const char *, const char *> features[] = {{"fir", "FIR"}, {"channel_map", "MAP"}};
    std::string result;
    for (const auto &feature : features)
        if (flag(driver, feature.first))
            result += bracketed ? "  [" + std::string(feature.second) + ']' : ',' + std::string(feature.second);
    return result;
}

static bool has_error(const Json &status)
{
    const auto &code = field(status, "error");
    return code.is_string() && code != "OK";
}

static bool alert_error(const Json &status)
{
    return has_error(status) && field(status, "error") != "EOS";
}

static std::string backend_error(const Json &driver)
{
    if (!has_error(driver))
        return "-";
    auto result = text(driver, "error");
    const auto native = hresult(driver);
    if (!native.empty())
        result += " (" + native + ')';
    return result;
}

static StyledText styled_error(const Json &status)
{
    return StyledText(backend_error(status), has_error(status) ? Style::Error : Style::Dim);
}

static const Json &backend_drift(const Json &driver)
{
    return flag(driver, "async") ? field(driver, "drift_ppm") : null_value;
}

static std::string fmt_drift(const Json &drift, const char *missing = "-")
{
    return drift.is_number() ? fixed(drift.get<double>(), 1, true) + "ppm" : missing;
}

static bool large_drift(const Json &drift)
{
    return drift.is_number() && std::abs(drift.get<double>()) >= 1500.0;
}

static bool is_wasapi_id(const std::string &value)
{
    return value.size() > 18 && value.back() == '}' &&
           (value.compare(0, 7, "{0.0.0.") == 0 || value.compare(0, 7, "{0.0.1.") == 0);
}

static std::string fmt_target(const std::string &value)
{
    if (is_wasapi_id(value))
        return value.substr(0, 6) + "..." + value.substr(value.size() - 9);
    constexpr std::size_t width = 26;
    if (value.size() <= width)
        return value;
    auto left = (width - 3) / 2;
    while (left && value[left - 1] == '.')
        --left;
    auto right = value.size() - (width - 3 - left);
    while (right < value.size() && value[right] == '.')
        ++right;
    return value.substr(0, left) + "..." + value.substr(right);
}

static std::string quote_terminal(const std::string &value)
{
    std::string result(1, '"');
    for (const auto ch : value)
    {
        if (ch == '"')
            result += '\\';
        result += ch;
    }
    return result + '"';
}

static std::string backend_target(const Json &node, const Json &driver)
{
    const auto file = text(driver, "file", "");
    if (!file.empty())
        return fmt_target(file);
    const auto device = text(field(node, "device_status"), "device", "");
    const auto name = text(node, "name", "");
    const bool named = !name.empty() && name != "default" && !is_wasapi_id(name);
    return fmt_target(device.empty() || named ? name : device);
}

static StyledText error_tag(const Json &status)
{
    return has_error(status) ? styled_badge(text(status, "error"), Style::Error) : StyledText();
}

static bool distinct_backend_error(const Json &device, const Json &driver)
{
    return field(driver, "error") != field(device, "error");
}

static void append_endpoint_errors(StyledText &result, const Json &device, const Json &driver)
{
    append(result, error_tag(device), " ");
    if (distinct_backend_error(device, driver))
        append(result, error_tag(driver), " ");
}

static bool active_phase(const Json &phase)
{
    return phase == "priming" || phase == "playing" || phase == "draining";
}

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
    std::string udp() const { return listen_port ? "udp=:" + std::to_string(listen_port) : "udp=-"; }

    std::vector<NetworkEndpoint> senders;
    std::vector<NetworkEndpoint> receivers;
    std::string session_ip;
    std::uint64_t receive_errors = 0;
    std::uint64_t listen_port = 0;
};

struct ReceiveDrops
{
    explicit ReceiveDrops(const Json &rx)
        : codec(number(rx, "dropped_unsupported_codec")), invalid(number(rx, "dropped_invalid_packets")),
          sources(number(rx, "dropped_sources"))
    {
    }

    bool any() const { return codec || invalid || sources; }
    std::string counts() const { return std::to_string(codec) + '/' + std::to_string(invalid) + '/' + std::to_string(sources); }

    std::uint64_t codec;
    std::uint64_t invalid;
    std::uint64_t sources;
};

static std::string source_flags(const Json &source)
{
    const bool high = flag(source, "high");
    const bool muted = flag(source, "muted");
    if (high && muted)
        return " [HIGH, MUTE]";
    return high ? " [HIGH]" : muted ? " [MUTE]" : "";
}

static std::string token_text(const Json &endpoint, const char *key)
{
    return "tok=" + std::to_string(number(endpoint, key));
}

static std::string tx_packet_spec(const Json &tx, const char *separator)
{
    const auto codec = text(tx, "codec", "");
    const auto period = std::to_string(number(tx, "packet_period_ms")) + "ms";
    return codec.empty() ? period : codec + separator + period;
}

static std::string tx_identity(const Json &tx, const char *spacing)
{
    return token_text(tx, "send_token") + spacing + tx_packet_spec(tx, spacing);
}

static std::string tx_summary(const Json &tx, const char *spacing)
{
    return tx_identity(tx, spacing) +
           "  dst=" + std::to_string(count(field(tx, "destinations"))) + spacing +
           "sent=" + std::to_string(number(tx, "packets_sent"));
}

static std::string fmt_source_addr(const Json &source, const char *spacing)
{
    const auto session = text(source, "session_ip");
    const auto gateway = text(source, "gateway_ip");
    return session == gateway ? "from=" + session : "session=" + session + spacing + "gw=" + gateway;
}

static std::string network_details(const NetworkView &net)
{
    auto result = net.udp();
    if (!net.session_ip.empty())
        result += "  session=" + net.session_ip;
    return result;
}

enum class NodeView { Generic, Endpoint, Matrix, Mixer, Player, NetTx, NetRx };

static NodeView node_view(const Json &type)
{
    if (type == "Capture" || type == "Playback")
        return NodeView::Endpoint;
    if (type == "Matrix")
        return NodeView::Matrix;
    if (type == "Mixer")
        return NodeView::Mixer;
    if (type == "Player")
        return NodeView::Player;
    if (type == "NetTx")
        return NodeView::NetTx;
    if (type == "NetRx")
        return NodeView::NetRx;
    return NodeView::Generic;
}

static bool reserved_node_key(const std::string &key)
{
    for (const auto *reserved : {"id", "type", "in_plan", "paused", "inputs", "outputs", "summary", "alerts"})
        if (key == reserved)
            return true;
    return false;
}

static std::string diagnostic_value(const Json &value)
{
    if (value.is_null())
        return "-";
    if (value.is_string())
        return quote_terminal(terminal_text(value.get_ref<const std::string &>()));
    if (value.is_number_float())
    {
        std::ostringstream out;
        out.imbue(std::locale::classic());
        out << std::defaultfloat << std::setprecision(6) << value.get<double>();
        return out.str();
    }
    return terminal_text(value.dump(-1, ' ', true));
}

static std::string diagnostic_fields(const Json &object, bool top_level, std::size_t limit)
{
    std::string fields;
    for (auto it = object.begin(); it != object.end() && limit; ++it)
    {
        if (top_level && (reserved_node_key(it.key()) || !it->is_primitive()))
            continue;
        append(fields, terminal_text(it.key()) + '=' + diagnostic_value(*it), "  ");
        --limit;
    }
    return fields;
}

static std::string node_metadata_summary(const Json &node, NodeView view)
{
    auto summary = text(node, "summary", "");
    if (summary.empty() && (view == NodeView::Generic || view == NodeView::Matrix))
        summary = diagnostic_fields(node, true, 3);
    return summary;
}

static std::string format_node_alerts(const Json &node, bool bracketed)
{
    std::string result;
    for (const auto &alert : array_field(node, "alerts"))
    {
        const auto *message = alert.get_ptr<const Json::string_t *>();
        if (message && !message->empty())
        {
            const auto escaped = terminal_text(*message);
            append(result, bracketed ? '[' + escaped + ']' : escaped, bracketed ? " " : "  ");
        }
    }
    return result;
}

static std::string diagnostic_heading(std::string key, bool uppercase = false)
{
    for (std::size_t i = 0; i < key.size(); ++i)
    {
        auto &ch = key[i];
        if (ch == '_')
            ch = ' ';
        else if ((uppercase || i == 0) && ch >= 'a' && ch <= 'z')
            ch = static_cast<char>(ch - 'a' + 'A');
    }
    return terminal_text(key);
}

static bool render_object_array(UiWriter &ui, const Json &array)
{
    if (array.empty() || !array.front().is_object() || array.front().empty())
        return false;

    std::vector<std::string> keys;
    std::vector<StyledText> headings;
    for (auto it = array.front().begin(); it != array.front().end(); ++it)
    {
        keys.push_back(it.key());
        headings.push_back(diagnostic_heading(it.key(), true));
    }
    Table table(keys.size());
    table.set_header(std::move(headings));
    enum class CellKind { Null, Number, Other };
    std::vector<CellKind> kinds(keys.size(), CellKind::Null);
    for (const auto &record : array)
    {
        if (!record.is_object())
            return false;
        std::vector<StyledText> row;
        row.reserve(keys.size());
        for (std::size_t i = 0; i < keys.size(); ++i)
        {
            const auto &cell = field(record, keys[i].c_str());
            if (cell.is_number())
            {
                if (kinds[i] == CellKind::Null)
                    kinds[i] = CellKind::Number;
            }
            else if (!cell.is_null())
                kinds[i] = CellKind::Other;
            row.push_back(diagnostic_value(cell));
        }
        table.add_row(std::move(row));
    }
    for (std::size_t i = 0; i < keys.size(); ++i)
        if (kinds[i] == CellKind::Number)
            table.right_align(i);
    table.render(ui, 2);
    return true;
}

static void render_generic_node(UiWriter &ui, const Json &node)
{
    bool wrote_state = false;
    for (auto it = node.begin(); it != node.end(); ++it)
    {
        if (reserved_node_key(it.key()))
            continue;
        if (it->is_primitive())
        {
            if (!wrote_state)
            {
                ui.section("State");
                ui.wrapped("  " + diagnostic_fields(node, true, node.size()), 2, 88);
                wrote_state = true;
            }
            continue;
        }

        ui.section(diagnostic_heading(it.key()));
        if (it->is_object())
        {
            const auto fields = diagnostic_fields(*it, false, it->size());
            ui.wrapped(fields.empty() ? "  -" : "  " + fields, 2, 88);
        }
        else if (!render_object_array(ui, *it))
            ui.wrapped("  " + diagnostic_value(*it), 2, 88);
    }
}

static bool route_address(const Json &address)
{
    return address.is_array() && address.size() == 2 && address[0].is_number_unsigned() &&
           address[1].is_number_unsigned();
}

DiagView::DiagView(const std::string &raw_json) : doc_(Json::parse(raw_json, nullptr, false))
{
    if (doc_.is_discarded())
        throw Error(RetCode::INVFMT, "Invalid diagnostics JSON");
    if (!field(doc_, "version").is_number_integer() || field(doc_, "version") != 1)
        throw Error(RetCode::INVFMT, "Unsupported diagnostics schema version (expected 1)");
    if (!field(doc_, "engine").is_object() || !field(doc_, "plan_order").is_array() ||
        !field(doc_, "nodes").is_array() || !field(doc_, "connections").is_array() ||
        !field(doc_, "backends").is_array())
        throw Error(RetCode::INVFMT, "Invalid diagnostics snapshot: missing engine or graph data");
    for (const auto &value : doc_["nodes"])
    {
        const auto id = number(value, "id");
        if (!id || !nodes_.emplace(id, &value).second)
            throw Error(RetCode::INVFMT, "Invalid diagnostics snapshot: missing or duplicate node ID");
    }
    for (const auto &value : doc_["backends"])
    {
        const auto id = number(value, "node");
        if (nodes_.count(id))
            backends_.emplace(id, &value);
        else
            detached_backends_.push_back(&value);
    }
    for (const auto &value : doc_["connections"])
    {
        const auto &from = field(value, "from");
        const auto &to = field(value, "to");
        if (!route_address(from) || !route_address(to))
            throw Error(RetCode::INVFMT, "Invalid diagnostics snapshot: invalid connection address");
        routes_[number(from[0])].outputs.emplace(number(from[1]), &value);
        routes_[number(to[0])].inputs.emplace(number(to[1]), &value);
        planned_connections_ += flag(value, "in_plan");
    }
    for (const auto &value : doc_["plan_order"])
        if (!number(value))
            throw Error(RetCode::INVFMT, "Invalid diagnostics snapshot: invalid plan node ID");
}

const Json &DiagView::node(std::uint64_t id) const
{
    const auto found = nodes_.find(id);
    return found == nodes_.end() ? null_value : *found->second;
}

const Json &DiagView::backend(std::uint64_t id) const
{
    const auto found = backends_.find(id);
    return found == backends_.end() ? null_value : *found->second;
}

const DiagView::NodeRoutes &DiagView::routes(std::uint64_t id) const
{
    static const NodeRoutes empty;
    const auto found = routes_.find(id);
    return found == routes_.end() ? empty : found->second;
}

static std::string node_spec(const Json &value, bool detailed)
{
    const auto &input = item(field(value, "inputs"), 0);
    const auto &output = item(field(value, "outputs"), 0);
    const auto from = fmt_spec(input, !detailed);
    const auto to = fmt_spec(output, !detailed);
    const auto &type = field(value, "type");
    if (type == "Convert" && from == to && from != "-")
        return "passthrough";
    if (from == "-" || to == "-" || from == to)
        return from == "-" ? to : from;

    const auto rate = number(input, "rate");
    const auto in_channels = number(input, "channels");
    const auto out_channels = number(output, "channels");
    if (type == "Matrix" && rate == number(output, "rate") && in_channels != out_channels &&
        field(input, "format") == "F32P" && field(output, "format") == "F32P")
        return rate_name(rate) + (detailed ? "  " : " ") + std::to_string(in_channels) +
               (detailed ? "ch -> " : "->") + std::to_string(out_channels) + "ch";
    if (type == "Convert" && !detailed && in_channels == out_channels)
    {
        const auto format = text(output, "format", "");
        return from + " -> " + rate_name(number(output, "rate")) +
               (format.empty() || format == "F32P" ? "" : " " + format);
    }
    return from + " -> " + to;
}

static std::string compact_queue(const Json &queue)
{
    return "q:" + fmt_pct(queue_percent(field(queue, "frames"), number(queue, "capacity")));
}

static std::string fmt_backend_family(const std::string &type)
{
    if (type.compare(0, 6, "Wasapi") == 0)
        return "WASAPI";
    if (type.compare(0, 4, "Alsa") == 0)
        return "ALSA";
    if (type.compare(0, 3, "Wav") == 0)
        return "WAV";
    if (type.compare(0, 3, "Usr") == 0)
        return "Callback";
    if (type == "PushSource")
        return "Push";
    if (type == "PullSink")
        return "Pull";
    if (type.compare(0, 4, "Null") == 0)
        return "Null";
    return type;
}

static bool hardware_drift_alert(const Json &drift, const std::string &family)
{
    return (family == "WASAPI" || family == "ALSA") && large_drift(drift);
}

static std::string unavailable_device_state(const Json &device)
{
    const auto &state = field(device, "state");
    return state == "waiting" || state == "failed" ? state.get<std::string>() : "";
}

static std::string endpoint_backend(const Json &driver, const std::string &unavailable, bool inline_state)
{
    if (driver.is_object())
    {
        auto type = fmt_backend_family(text(driver, "type"));
        if (inline_state && field(driver, "state").is_string() && field(driver, "state") != "Running")
            type += '(' + text(driver, "state") + ')';
        return type;
    }
    if (unavailable.empty())
        return "-";
    return inline_state ? unavailable : '(' + unavailable + ')';
}

static StyledText endpoint_info(StyledText info, const Json &device, const Json &driver)
{
    if (field(driver, "state").is_string() && field(driver, "state") != "Running")
    {
        const auto state = text(driver, "state");
        append(info, styled_badge(state, state_style(state)), " ");
    }
    append_endpoint_errors(info, device, driver);
    return info.empty() ? "-" : info;
}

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

static void append_voice_rows(Table &table, const PlayerView &player, const Glyphs &glyphs,
                              const std::string &node_prefix = "")
{
    const bool detailed = node_prefix.empty();
    const auto label = detailed ? QueueLabel::WithFrames : QueueLabel::Percent;
    for (std::size_t i = 0; i < player.voices.size(); ++i)
    {
        const auto &voice = player.voices[i];
        if (!active_voice(voice))
            continue;
        const auto &slot = item(player.slots, i);
        auto phase = styled_state(text(voice, "phase"));
        if (detailed && field(voice, "phase") == "playing" && field(slot, "online") == false)
            phase += StyledText(" !gate", Style::Warn);
        auto file = text(voice, "file");
        table.add_row({node_prefix + std::to_string(i), std::move(phase),
            flag(voice, "high") ? StyledText("HIGH", Style::Warn) : StyledText("-"), decimal(voice, "gain", 2),
            styled_queue_bar(glyphs, field(slot, "frames"), player.capacity, label),
            detailed ? std::move(file) : fmt_target(file)});
    }
}

static StyledText styled_engine_state(std::string state)
{
    for (auto &ch : state)
        if (ch >= 'a' && ch <= 'z')
            ch = static_cast<char>(ch - ('a' - 'A'));
    return styled_badge(state, state_style(state));
}

void DiagView::render_summary(UiWriter &ui) const
{
    const auto &engine = doc_["engine"];
    const auto period = number(engine, "period_ms");
    const auto cost = number(engine, "tick_us");
    auto line = "Engine  " + styled_engine_state(text(engine, "state")) + "  " + std::to_string(period) + "ms  plan=#" +
        std::to_string(number(engine, "plan")) + "  tick=#" + std::to_string(number(engine, "tick")) +
        "  cost=" + std::to_string(cost) + "us";
    if (period)
        line += " (" + fixed(static_cast<double>(cost) / (10.0 * period), 1) + "%)";
    if (const auto missed = number(engine, "missed_periods"))
        line += "  " + styled_badge("MISSED=" + std::to_string(missed), Style::Error);
    if (flag(engine, "dirty"))
        line += "  " + styled_badge("DIRTY", Style::Warn);
    ui.wrapped(line);
}

static StyledText source_identity(const Json &source, const char *address_spacing = "  ")
{
    auto line = token_text(source, "send_token") + "  " + fmt_source_addr(source, address_spacing) + "  " +
        styled_state(text(source, "phase")) + "  " + fmt_spec(source, true);
    const auto codec = text(source, "codec", "");
    if (!codec.empty())
        line += " " + codec;
    return line + StyledText(source_flags(source), Style::Warn);
}

static StyledText source_metrics(const Json &source, bool detailed)
{
    auto line = StyledText("buf=" + decimal(source, "buffered_ms", 1) + '/' + decimal(source, "target_ms", 1) + "ms");
    if (detailed)
        line += " (jb=" + decimal(source, "jitter_buffer_ms", 1) +
                " po=" + decimal(source, "playout_buffer_ms", 1) + ')';
    line += "  clk=" + fmt_drift(field(source, "clock_ppm"), "-ppm");
    if (detailed)
        line += "  drift=" + fmt_drift(field(source, "drift_ppm"), "-ppm");
    line += "  jit=" + decimal(source, "jitter_avg_ms", 1) + '/' + decimal(source, "jitter_max_ms", 1) + "ms";
    return line;
}

void DiagView::render_net(UiWriter &ui) const
{
    NetworkView net;
    for (const auto &entry : nodes_)
        net.add(entry.first, *entry.second);
    if (net.empty())
    {
        ui.line("Network not configured (no NetTx/NetRx nodes).");
        return;
    }
    auto heading = StyledText("Network  " + network_details(net));
    if (net.receive_errors)
        heading += StyledText("  rx_err=" + std::to_string(net.receive_errors) + " [!]", Style::Error);
    ui.wrapped(heading);

    if (!net.senders.empty())
    {
        ui.section("Senders", section_count(net.senders.size()));
        Table table({{"ID", Table::Numeric}, "STATE", {"TOK", Table::Numeric}, "SPEC", {"PKT", Table::Numeric},
                 {"DST", Table::Numeric}, {"QUEUE", Table::Fixed}, {"OVF", Table::Numeric},
                 {"SENT", Table::Numeric}, {"ERR", Table::Numeric}, "FLAGS"});
        for (const auto &sender : net.senders)
        {
            const auto &tx = sender.data;
            const auto &queue = field(sender.node, "queue");
            const auto overflow = number(queue, "overflow");
            const auto errors = number(tx, "send_errors");
            table.add_row({std::to_string(sender.id), styled_node_state(sender.node),
                std::to_string(number(tx, "send_token")), node_spec(sender.node, false),
                tx_packet_spec(tx, "/"), std::to_string(count(field(tx, "destinations"))),
                styled_queue_bar(ui.glyphs(), queue),
                overflow ? styled_error_count("", overflow, "f") : StyledText("-"),
                std::to_string(number(tx, "packets_sent")), errors ? styled_error_count("", errors) : StyledText("-"),
                flag(tx, "high_priority") ? StyledText("HIGH", Style::Warn) : StyledText("-")});
        }
        table.render(ui, 2);
    }

    std::vector<std::pair<std::uint64_t, const Json *>> active_sources;
    if (!net.receivers.empty())
    {
        ui.section("Receivers", section_count(net.receivers.size()));
        Table table({{"ID", Table::Numeric}, "STATE", {"TOK", Table::Numeric}, "SPEC", {"SRC", Table::Numeric},
                 {"MUTES", Table::Numeric}, {"DROP(codec/inv/src)", Table::Numeric}});
        for (const auto &receiver : net.receivers)
        {
            const auto &rx = receiver.data;
            const auto &sources = array_field(rx, "sources");
            const ReceiveDrops drops(rx);
            table.add_row({std::to_string(receiver.id), styled_node_state(receiver.node),
                std::to_string(number(rx, "recv_token")), node_spec(receiver.node, false), std::to_string(sources.size()),
                std::to_string(count(field(rx, "mute_rules"))),
                drops.any() ? StyledText(drops.counts(), Style::Error) : StyledText("-")});
            for (const auto &source : sources)
                if (active_phase(field(source, "phase")))
                    active_sources.emplace_back(receiver.id, &source);
        }
        table.render(ui, 2);
    }

    if (!active_sources.empty())
    {
        ui.section("Active Sources", section_count(active_sources.size()));
        for (const auto &entry : active_sources)
        {
            if (&entry != &active_sources.front())
                ui.blank();
            ui.wrapped("  #" + std::to_string(entry.first) + "  " + source_identity(*entry.second, " "));
            const auto indent = 5 + std::to_string(entry.first).size();
            ui.wrapped(std::string(indent, ' ') + source_metrics(*entry.second, false), indent);
        }
    }
}

static std::vector<StyledText> network_status(const NetworkView &net, std::vector<std::string> &alerts)
{
    std::vector<StyledText> lines;
    for (const auto &sender : net.senders)
    {
        const auto &tx = sender.data;
        const auto errors = number(tx, "send_errors");
        const auto overflow = number(field(sender.node, "queue"), "overflow");
        const auto id = std::to_string(sender.id);
        if (errors || overflow)
        {
            auto alert = '#' + id + " NetTx";
            if (errors)
                alert += "  send_errors=" + std::to_string(errors);
            if (overflow)
                alert += "  overflow=" + std::to_string(overflow) + 'f';
            alerts.push_back(std::move(alert));
        }
        auto line = StyledText("  TX  #" + id + "  " + tx_summary(tx, "  "));
        if (errors)
            line += styled_error_count("  err=", errors);
        lines.push_back(std::move(line));
    }
    if (net.receive_errors)
        alerts.push_back("Network  socket_rx_errors=" + std::to_string(net.receive_errors));
    for (const auto &receiver : net.receivers)
    {
        const auto &rx = receiver.data;
        const auto id = std::to_string(receiver.id);
        const auto label = '#' + id + " NetRx  ";
        const ReceiveDrops drops(rx);
        if (drops.any())
            alerts.push_back(label + "drop(codec/inv/src)=" + drops.counts());
        const auto &sources = array_field(rx, "sources");
        double worst_jitter = 0;
        for (const auto &source : sources)
        {
            const auto &jitter = field(source, "jitter_max_ms");
            if (jitter.is_number())
                worst_jitter = std::max(worst_jitter, jitter.get<double>());
            const auto overflow = number(source, "overflow_drops");
            const auto underruns = number(source, "underrun_frames");
            const auto rebuffers = number(source, "rebuffer_count");
            const auto &clock = field(source, "clock_ppm");
            const bool drifting = large_drift(clock);
            if (!overflow && !underruns && !rebuffers && !drifting)
                continue;
            auto alert = label + token_text(source, "send_token") + "  " + fmt_source_addr(source, "  ");
            if (drifting)
                alert += "  clk=" + fmt_drift(clock);
            if (overflow)
                alert += "  ovf=" + std::to_string(overflow);
            if (underruns)
                alert += "  underrun=" + std::to_string(underruns) + 'f';
            if (rebuffers)
                alert += "  rebuf=" + std::to_string(rebuffers);
            alerts.push_back(std::move(alert));
        }
        auto line = StyledText("  RX  #" + id + "  " + token_text(rx, "recv_token") +
            "  src=" + std::to_string(sources.size()));
        if (!sources.empty())
            line += "  jit_max=" + fixed(worst_jitter, 1) + "ms";
        lines.push_back(std::move(line));
    }
    return lines;
}

static void append_endpoint_status(Table &endpoints, std::vector<std::string> &alerts, const Glyphs &glyphs,
                                   const std::string &id, const Json &value, const Json &driver)
{
    const auto label = text(value, "type");
    const auto &queue = field(value, "queue");
    const auto &device = field(value, "device_status");
    if (node_view(field(value, "type")) != NodeView::Endpoint && !queue.is_object() &&
        !device.is_object() && driver.is_null())
        return;
    const auto unavailable = unavailable_device_state(device);
    const auto underrun = number(queue, "underrun");
    const auto overflow = number(queue, "overflow");
    auto target = backend_target(value, driver);
    auto family = endpoint_backend(driver, unavailable, false);
    const auto &drift = backend_drift(driver);
    auto drift_info = fmt_drift(drift, "");
    const bool drifting = hardware_drift_alert(drift, family);
    const bool device_alert = alert_error(device);
    const bool backend_alert = alert_error(driver);
    if (!unavailable.empty() || underrun || overflow || drifting || device_alert || backend_alert)
    {
        auto alert = '#' + id + ' ' + label;
        if (!unavailable.empty())
            alert += "  " + unavailable;
        if (device_alert)
            alert += " (" + text(device, "error") + ')';
        if (backend_alert && distinct_backend_error(device, driver))
            alert += "  backend error=" + backend_error(driver);
        if (underrun)
            alert += "  underrun=" + std::to_string(underrun) + 'f';
        if (overflow)
            alert += "  overflow=" + std::to_string(overflow) + 'f';
        if (drifting)
            alert += "  drift=" + drift_info;
        if (!target.empty())
            alert += (field(driver, "file").is_string() ? "  file=" : "  dev=") + quote_terminal(target);
        alerts.push_back(std::move(alert));
    }
    endpoints.add_row({id, label, styled_node_state(value),
        queue.is_object() ? styled_queue_bar(glyphs, queue) : StyledText("-"), styled_xruns(underrun, overflow),
        StyledText(std::move(family), state_style(unavailable)), target.empty() ? "-" : std::move(target),
        endpoint_info(std::move(drift_info), device, driver)});
}

void DiagView::render_status(UiWriter &ui) const
{
    render_summary(ui);
    const auto &engine = doc_["engine"];
    NetworkView net;
    std::vector<std::string> alerts;
    if (const auto missed = number(engine, "missed_periods"))
        alerts.push_back("engine: missed periods=" + std::to_string(missed));
    Table endpoints({{"ID", Table::Numeric}, "TYPE", "STATE", {"QUEUE", Table::Fixed}, "XRUN",
                     {"BACKEND", Table::Fixed}, {"TARGET", Table::Fixed}, "INFO"});
    Table players({{"NODE", Table::Numeric}, "PHASE", "PRIO", {"GAIN", Table::Numeric}, {"QUEUE", Table::Fixed},
                   {"FILE", Table::Fixed}});
    std::size_t planned_nodes = 0, paused_nodes = 0, player_slots = 0;
    bool has_players = false;
    for (const auto &entry : nodes_)
    {
        const auto &value = *entry.second;
        planned_nodes += flag(value, "in_plan");
        paused_nodes += flag(value, "paused");
        const auto id = std::to_string(entry.first);
        const auto label = text(value, "type");
        const auto node_alerts = format_node_alerts(value, false);
        if (!node_alerts.empty())
            alerts.push_back('#' + id + ' ' + label + "  " + node_alerts);
        if (net.add(entry.first, value))
            continue;
        const auto view = node_view(field(value, "type"));
        if (view == NodeView::Player)
        {
            has_players = true;
            const PlayerView player(value);
            player_slots += player.total;
            append_voice_rows(players, player, ui.glyphs(), '#' + id + ':');
            continue;
        }

        append_endpoint_status(endpoints, alerts, ui.glyphs(), id, value, backend(entry.first));
    }
    for (const auto *driver : detached_backends_)
    {
        const auto type = text(*driver, "type");
        const auto &drift = backend_drift(*driver);
        const bool drifting = hardware_drift_alert(drift, fmt_backend_family(type));
        const bool failed = alert_error(*driver);
        if (!drifting && !failed)
            continue;
        auto alert = "detached " + type;
        if (failed)
            alert += " backend error " + backend_error(*driver);
        if (drifting)
            alert += "  drift=" + fmt_drift(drift);
        alerts.push_back(std::move(alert));
    }

    const auto network_summary = network_status(net, alerts);
    ui.wrapped("Graph   " + std::to_string(nodes_.size()) + " nodes (" + std::to_string(planned_nodes) +
        " in plan, " + std::to_string(paused_nodes) + " paused)  " + std::to_string(doc_["connections"].size()) + " conns (" +
        std::to_string(planned_connections_) + " in plan)  " + std::to_string(doc_["backends"].size()) + " backends");
    if (!alerts.empty())
    {
        ui.section("Alerts", section_count(alerts.size()));
        for (const auto &alert : alerts)
            ui.wrapped("  " + styled_badge("!", Style::Error) + " " + alert);
    }
    ui.section("Endpoints & Devices", endpoints.size() ? section_count(endpoints.size()) : "");
    endpoints.render(ui, 2, true, "(none)");
    if (has_players)
    {
        ui.section("Players", players.size() ? '(' + std::to_string(players.size()) + " active / " +
            std::to_string(player_slots) + " slots)" : "");
        if (players.size())
            players.render(ui, 2);
        else
            ui.line(StyledText("  0 active / " + std::to_string(player_slots) + " slots", Style::Dim));
    }
    if (!network_summary.empty())
    {
        ui.section("Network", " " + network_details(net));
        for (const auto &line : network_summary)
            ui.wrapped(line);
    }
}

static StyledText player_summary(const Json &value)
{
    const PlayerView player(value);
    std::size_t active = 0;
    const Json *first_file = nullptr;
    for (const auto &voice : player.voices)
    {
        if (!active_voice(voice))
            continue;
        ++active;
        if (!first_file && field(voice, "file").is_string())
            first_file = &voice;
    }
    auto label = std::to_string(active) + '/' + std::to_string(player.total) + " active";
    if (first_file)
    {
        label += " (" + fmt_target(text(*first_file, "file"));
        if (active > 1)
            label += " +" + std::to_string(active - 1);
        label += ')';
    }
    auto result = StyledText(std::move(label));
    if (player.offline)
        result += " " + styled_badge("OFFLINE", Style::Dim);
    return result;
}

static StyledText tx_node_summary(const Json &tx, const Json &queue)
{
    auto result = StyledText(compact_queue(queue) + "  " + tx_summary(tx, " "));
    if (const auto errors = number(tx, "send_errors"))
        result += styled_error_count(" err=", errors);
    if (const auto overflow = number(queue, "overflow"))
        append(result, styled_xruns(0, overflow), " ");
    return result;
}

static StyledText rx_node_summary(const Json &rx)
{
    const auto &sources = array_field(rx, "sources");
    std::size_t playing = 0, priming = 0, draining = 0, muted = 0;
    for (const auto &source : sources)
    {
        const auto &phase = field(source, "phase");
        if (!active_phase(phase))
            continue;
        if (flag(source, "muted"))
            ++muted;
        else if (phase == "playing")
            ++playing;
        else if (phase == "draining")
            ++draining;
        else
            ++priming;
    }
    auto result = StyledText(token_text(rx, "recv_token") + "  src=" + std::to_string(sources.size()));
    StyledText phases;
    if (playing)
        append(phases, StyledText(std::to_string(playing) + " playing", Style::Ok), ", ");
    if (draining)
        append(phases, StyledText(std::to_string(draining) + " draining", Style::Ok), ", ");
    if (priming)
        append(phases, StyledText(std::to_string(priming) + " priming", Style::Warn), ", ");
    if (muted)
        append(phases, StyledText(std::to_string(muted) + " muted", Style::Warn), ", ");
    if (!phases.empty())
        result += " (" + phases + ")";
    return result;
}

static StyledText endpoint_summary(const Json &value, const Json &driver)
{
    const auto &queue = field(value, "queue");
    StyledText result;
    if (queue.is_object())
        result = compact_queue(queue);
    const auto &device = field(value, "device_status");
    const auto description = endpoint_backend(driver, unavailable_device_state(device), true);
    if (description != "-")
        append(result, description, "  ");
    append(result, backend_target(value, driver), "  ");
    append_endpoint_errors(result, device, driver);
    const auto underrun = number(queue, "underrun"), overflow = number(queue, "overflow");
    if (underrun || overflow)
        append(result, styled_xruns(underrun, overflow), " ");
    return result.empty() ? "-" : result;
}

static StyledText node_summary(const Json &value, const Json &driver, std::size_t connected_inputs)
{
    const auto view = node_view(field(value, "type"));
    auto summary = StyledText(node_metadata_summary(value, view));
    switch (view)
    {
    case NodeView::Generic:
    case NodeView::Matrix:
        append(summary, StyledText(format_node_alerts(value, true), Style::Error), "  ");
        return summary.empty() ? "-" : summary;
    case NodeView::Mixer:
        return summary.empty() ? mixer_summary(value, connected_inputs) : summary;
    case NodeView::Player:
        return summary.empty() ? player_summary(value) : summary;
    default:
        break;
    }
    if (!summary.empty())
        return summary;
    // Runtime fields can supply a summary even when the node type does not describe them.
    const auto &tx = field(value, "net_tx");
    if (tx.is_object())
        return tx_node_summary(tx, field(value, "queue"));
    const auto &rx = field(value, "net_rx");
    if (rx.is_object())
        return rx_node_summary(rx);
    return endpoint_summary(value, driver);
}

void DiagView::render_nodes(UiWriter &ui, const std::string &type_filter) const
{
    Table table({{"ID", Table::Numeric}, "TYPE", "STATE", "IO", "SPEC", "SUMMARY"});
    const auto filter = lower(type_filter);
    for (const auto &entry : nodes_)
    {
        const auto &value = *entry.second;
        const auto type = text(value, "type");
        if (!filter.empty() && !(filter == "net" && (type == "NetTx" || type == "NetRx")) && lower(type) != filter)
            continue;
        const auto io = std::to_string(count(field(value, "inputs"))) + "->" +
                        std::to_string(count(field(value, "outputs")));
        table.add_row({std::to_string(entry.first), type, styled_node_state(value), io, node_spec(value, false),
                              node_summary(value, backend(entry.first), routes(entry.first).inputs.size())});
    }
    table.render(ui);
    if (table.size() == 0)
        ui.line("No matching nodes.");
}

static void render_node_header(UiWriter &ui, std::uint64_t id, const Json &value, NodeView view)
{
    const auto type = text(value, "type");
    auto line = StyledText("Node #" + std::to_string(id) + "  " + type, Style::Bold) + "  " +
        styled_node_state(value, true);
    const auto spec = node_spec(value, true);
    if (spec != "-")
        line += "  " + spec;
    const auto &tx = field(value, "net_tx");
    const auto &rx = field(value, "net_rx");
    if (view == NodeView::Player && field(field(value, "player_status"), "online") == false)
        line += "  " + styled_badge("OFFLINE", Style::Dim);
    else if (view != NodeView::Generic && tx.is_object())
    {
        line += "  " + tx_identity(tx, "  ");
        if (flag(tx, "high_priority"))
            line += "  " + styled_badge("HIGH", Style::Warn);
    }
    else if (view != NodeView::Generic && rx.is_object())
        line += "  " + token_text(rx, "recv_token");
    append(line, node_metadata_summary(value, view), "  ");
    ui.wrapped(line, 2);
}

std::string DiagView::endpoint(const Json &address) const
{
    const auto id = number(address[0]);
    return '#' + std::to_string(id) + ':' + std::to_string(number(address[1])) + ' ' + text(node(id), "type", "(removed)");
}

static bool priority_outputs(const std::string &type)
{
    return type == "Player" || type == "NetRx";
}

void DiagView::render_node_routing(UiWriter &ui, std::uint64_t id, const Json &value) const
{
    const auto &links = routes(id);
    const auto type = text(value, "type");
    const auto &slots = field(value, "slots");
    const bool mixer = type == "Mixer";
    const bool show_spec = type == "Matrix" || type == "Convert";
    ui.section("Routing", mixer ? '(' + std::to_string(links.inputs.size()) + '/' +
        std::to_string(count(field(value, "inputs"))) + " I connected)" : "");
    auto table = show_spec ? Table({Table::Text, Table::Text, Table::Text, Table::WrapFirst, Table::Text})
                           : Table({Table::Text, Table::Text, Table::WrapFirst, Table::Text});
    const auto add = [&](const std::string &port, const Json &spec, bool input,
                         const StyledText &peers, const StyledText &tags) {
        std::vector<StyledText> row{port};
        if (show_spec)
            row.push_back(fmt_spec(spec));
        row.emplace_back(input ? "<-" : "->");
        row.push_back(peers);
        row.push_back(tags);
        table.add_row(std::move(row));
    };
    for (const bool input : {true, false})
    {
        const auto &ports = array_field(value, input ? "inputs" : "outputs");
        const auto &port_routes = input ? links.inputs : links.outputs;
        const auto direction = input ? "I[" : "O[";
        for (std::size_t i = 0; i < ports.size(); ++i)
        {
            auto port = direction + std::to_string(i) + ']';
            const auto peers = port_routes.equal_range(i);
            StyledText tags;
            if (mixer && input)
                tags = mixer_tags(item(slots, i), true);
            if (!input && priority_outputs(type))
                tags = i == 0 ? "(normal)" : "(high)";
            if (peers.first == peers.second)
            {
                auto end = i + 1;
                if (mixer && input && tags.empty())
                    while (end < ports.size() && port_routes.find(end) == port_routes.end() &&
                           mixer_tags(item(slots, end), true).empty())
                        ++end;
                if (end > i + 1)
                {
                    port = direction + std::to_string(i) + ".." + std::to_string(end - 1) + ']';
                    add(port, null_value, input,
                        StyledText('(' + std::to_string(end - i) + " unconnected)", Style::Dim), "");
                    i = end - 1;
                }
                else
                    add(port, ports[i], input, StyledText("(unconnected)", Style::Dim), tags);
                continue;
            }

            std::string planned, draft;
            for (auto peer = peers.first; peer != peers.second; ++peer)
            {
                const auto &route = *peer->second;
                append(flag(route, "in_plan") ? planned : draft, endpoint(route[input ? "from" : "to"]), ", ");
            }
            if (!planned.empty())
                add(port, ports[i], input, planned, tags);
            if (!draft.empty())
            {
                append(tags, styled_badge("off-plan", Style::Dim), "  ");
                add(planned.empty() ? port : "", ports[i], input, draft, tags);
            }
        }
    }
    table.render(ui, 2, true, "(unconnected)");
}

static void render_player_node(UiWriter &ui, const Json &value)
{
    const PlayerView player(value);
    Table table({{"SLOT", Table::Numeric}, "PHASE", "PRIO", {"GAIN", Table::Numeric}, {"QUEUE", Table::Fixed},
                 {"FILE", Table::Fixed}});
    append_voice_rows(table, player, ui.glyphs());
    ui.section("Voices", '(' + std::to_string(table.size()) + '/' + std::to_string(player.total) +
        " active, cap=" + std::to_string(player.capacity) + "f)");
    table.render(ui, 2, true, "(idle)");
}

static void render_tx_node(UiWriter &ui, const Json &tx, const Json &queue)
{
    ui.section("Tx");
    const auto overflow = number(queue, "overflow"), errors = number(tx, "send_errors");
    ui.wrapped("  " + styled_queue_bar(ui.glyphs(), queue, QueueLabel::WithCapacity) + "  " +
        styled_error_count("ovf=", overflow) +
        "  sent=" + std::to_string(number(tx, "packets_sent")) + "  " +
        styled_error_count("err=", errors));
    const auto &destinations = array_field(tx, "destinations");
    ui.section("Destinations", section_count(destinations.size()));
    Table table({{"#", Table::Numeric}, "IP", {"PORT", Table::Numeric}, {"RECV_TOK", Table::Numeric}});
    for (std::size_t i = 0; i < destinations.size(); ++i)
    {
        const auto &destination = destinations[i];
        table.add_row({std::to_string(i), text(destination, "ip"),
            std::to_string(number(destination, "port")), std::to_string(number(destination, "recv_token"))});
    }
    table.render(ui, 2, true, "(none)");
}

static void render_rx_node(UiWriter &ui, const Json &rx)
{
    const ReceiveDrops drops(rx);
    if (drops.any())
    {
        ui.section("Drops");
        ui.line("  " + styled_error_count("codec=", drops.codec) +
            "  " + styled_error_count("invalid=", drops.invalid) + "  " + styled_error_count("sources=", drops.sources));
    }
    const auto &rules = array_field(rx, "mute_rules");
    if (!rules.empty())
    {
        ui.section("Mute Rules", section_count(rules.size()));
        Table table({{"#", Table::Numeric}, "SESSION_IP", "GATEWAY_IP", {"SEND_TOK", Table::Numeric}});
        for (std::size_t i = 0; i < rules.size(); ++i)
        {
            const auto &rule = rules[i];
            const auto session = text(rule, "session_ip", "");
            const auto gateway = text(rule, "gateway_ip", "");
            table.add_row({std::to_string(i), session.empty() ? "*" : session,
                gateway.empty() ? "*" : gateway, std::to_string(number(rule, "send_token"))});
        }
        table.render(ui, 2);
    }
    const auto &sources = array_field(rx, "sources");
    ui.section("Sources", section_count(sources.size()));
    if (sources.empty())
        ui.line(StyledText("  (none)", Style::Dim));
    for (std::size_t i = 0; i < sources.size(); ++i)
    {
        if (i)
            ui.blank();
        const auto &source = sources[i];
        const auto label = std::to_string(i);
        const auto indent = 5 + label.size();
        const std::string prefix(indent, ' ');
        ui.wrapped("  [" + label + "] " + source_identity(source), indent);
        ui.wrapped(prefix + source_metrics(source, true), indent);
        ui.wrapped(prefix + "playout: conceal=" + std::to_string(number(source, "concealed_packets")) +
            "  rebuf=" + std::to_string(number(source, "rebuffer_count")) +
            "  underrun=" + std::to_string(number(source, "underrun_frames")) + "f  ovf=" +
            std::to_string(number(source, "overflow_drops")), indent);
    }
}

static void render_endpoint_node(UiWriter &ui, const Json &value, const Json &driver)
{
    const auto &queue = field(value, "queue");
    const auto &device = field(value, "device_status");
    if (queue.is_object())
    {
        ui.section("Queue");
        auto line = "  " + styled_queue_bar(ui.glyphs(), queue, QueueLabel::WithCapacity);
        for (const auto *key : {"underrun", "overflow"})
        {
            const auto &frames = field(queue, key);
            if (frames.is_number_unsigned())
            {
                const auto lost = number(frames);
                line += "  " + styled_error_count(std::string(key) + '=', lost, lost ? "f" : "");
            }
        }
        if (field(queue, "bound") == false)
            line += "  " + styled_badge("UNBOUND", Style::Dim);
        else if (field(queue, "online") == false)
            line += "  " + styled_badge("OFFLINE", Style::Dim);
        else if (field(queue, "steady") == false)
            line += "  " + styled_badge("PREFILL", Style::Warn);
        ui.wrapped(line);
    }
    if (!driver.is_object() && !device.is_object())
        return;
    ui.section("Backend");
    const auto state = text(driver.is_object() ? driver : device, "state");
    auto line = "  " + (driver.is_object() ? StyledText(text(driver, "type")) : StyledText("(no backend)", Style::Dim)) +
        " " + styled_badge(state, state_style(state));
    if (driver.is_object())
        line += "  " + std::string(backend_mode(driver));
    const auto file = text(driver, "file", "");
    const auto actual = text(device, "device", "");
    const auto configured = text(value, "name", "");
    if (!file.empty())
        line += "  file=" + quote_terminal(file);
    if (!actual.empty())
        line += "  dev=" + quote_terminal(actual);
    if (!configured.empty() && field(value, "name") != field(device, "device"))
        line += " (cfg=" + quote_terminal(configured) + ')';
    ui.wrapped(line, 2);
    if (driver.is_object())
    {
        line = "  " + fmt_spec(field(driver, "device")) + "  max=" + std::to_string(number(driver, "max_frames")) + 'f';
        line += backend_features(driver, true);
        const auto drift = fmt_drift(backend_drift(driver), "");
        if (!drift.empty())
            line += "  drift=" + drift;
        ui.wrapped(line, 2);
    }
    const bool device_failed = has_error(device);
    const bool backend_failed = has_error(driver);
    if (device_failed || backend_failed)
    {
        line = "  " + StyledText("error=" + text(device_failed ? device : driver, "error"), Style::Error);
        if (backend_failed)
        {
            if (device_failed && distinct_backend_error(device, driver))
                line += "  " + StyledText("backend_error=" + text(driver, "error"), Style::Error);
            const auto message = text(driver, "error_message", "");
            if (!message.empty())
                line += " (" + quote_terminal(message) + ')';
        }
        ui.wrapped(line, 2);
    }
    const auto native = hresult(driver);
    if (!native.empty())
        ui.wrapped("  native: op=" + text(driver, "operation") + " hresult=" + native, 2);
}

static void render_node_runtime(UiWriter &ui, const Json &value, NodeView view, const Json &driver)
{
    switch (view)
    {
    case NodeView::Player:
        render_player_node(ui, value);
        break;
    case NodeView::NetTx:
        render_tx_node(ui, field(value, "net_tx"), field(value, "queue"));
        break;
    case NodeView::NetRx:
        render_rx_node(ui, field(value, "net_rx"));
        break;
    case NodeView::Endpoint:
        render_endpoint_node(ui, value, driver);
        break;
    case NodeView::Generic:
        render_generic_node(ui, value);
        break;
    case NodeView::Matrix:
    case NodeView::Mixer:
        break;
    }
}

bool DiagView::render_node(UiWriter &ui, std::uint64_t id) const
{
    const auto &value = node(id);
    if (value.is_null())
        return false;
    const auto view = node_view(field(value, "type"));
    render_node_header(ui, id, value, view);
    render_node_routing(ui, id, value);
    render_node_runtime(ui, value, view, view == NodeView::Endpoint ? backend(id) : null_value);
    return true;
}

static std::vector<StyledText> backend_columns(const Json &value, const Json &driver)
{
    auto target = backend_target(value, driver);
    std::vector<StyledText> row{text(driver, "type"), styled_state(text(driver, "state")), fmt_spec(field(driver, "device")),
                                 std::to_string(number(driver, "max_frames")), backend_mode(driver) + backend_features(driver, false),
                                 target.empty() ? "-" : std::move(target)};
    if (!value.is_null())
        row.push_back(fmt_drift(backend_drift(driver)));
    row.push_back(styled_error(driver));
    return row;
}

void DiagView::render_backends(UiWriter &ui) const
{
    Table attached({{"NODE", Table::Numeric}, {"TYPE", Table::Fixed}, "STATE", {"DEVICE SPEC", Table::WrapFirst},
                    {"MAXF", Table::Numeric}, {"FLAGS", Table::WrapFirst}, {"TARGET", Table::Fixed},
                    {"INFO", Table::Numeric}, "ERROR"});
    Table offline({{"NODE", Table::Numeric}, "TYPE", "STATE", {"DEVICE", Table::Fixed}, "ERROR"});
    Table detached({{"TYPE", Table::Fixed}, "STATE", "DEVICE SPEC", {"MAXF", Table::Numeric},
                    {"FLAGS", Table::Fixed}, {"TARGET", Table::Fixed}, "ERROR"});
    for (const auto &entry : nodes_)
    {
        const auto &value = *entry.second;
        const auto id = '#' + std::to_string(entry.first);
        const auto &driver = backend(entry.first);
        const auto &device = field(value, "device_status");
        if (driver.is_object())
        {
            auto row = backend_columns(value, driver);
            row.insert(row.begin(), id);
            attached.add_row(std::move(row));
        }
        else if (device.is_object())
        {
            const auto name = backend_target(value, driver);
            offline.add_row({id, text(value, "type"), styled_state(text(device, "state")),
                                    name.empty() ? "-" : name, styled_error(device)});
        }
    }
    for (const auto *driver : detached_backends_)
        detached.add_row(backend_columns(null_value, *driver));

    ui.section("Backends", section_count(attached.size()));
    attached.render(ui, 2, true, "(none)");
    if (offline.size())
    {
        ui.section("Offline Devices", section_count(offline.size()));
        offline.render(ui, 2);
    }
    if (detached.size())
    {
        ui.section("Detached Backends", section_count(detached.size()));
        detached.render(ui, 2);
    }
}

void DiagView::render_graph(UiWriter &ui) const
{
    render_plan_order(ui);
    render_connections(ui);
    render_off_plan_nodes(ui);
}

void DiagView::render_plan_order(UiWriter &ui) const
{
    const auto &engine = doc_["engine"];
    const auto &plan = doc_["plan_order"];
    ui.section("Plan Order", "(plan=#" + std::to_string(number(engine, "plan")) + ", " +
        std::to_string(plan.size()) + " nodes)");
    std::string line = "  ";
    if (plan.empty())
        line += "(empty)";
    std::string pending_removed;
    for (const auto &id_value : plan)
    {
        const auto id = number(id_value);
        const auto &value = node(id);
        const auto label = '#' + std::to_string(id);
        if (value.is_null())
            append(pending_removed, label, " ");
        const auto step = label + ' ' + text(value, "type", "(removed)");
        if (line.size() > 2)
        {
            if (line.size() + 4 + step.size() <= 90)
                line += " -> ";
            else
            {
                ui.line(line);
                line = "  -> ";
            }
        }
        line += step;
    }
    ui.line(line);
    if (!pending_removed.empty())
        ui.wrapped("  Pending remove (in plan until commit): " + pending_removed, 2);
}

void DiagView::render_connections(UiWriter &ui) const
{
    const auto &connections = doc_["connections"];
    Table table({{"CONN", Table::Numeric}, "FROM", "TO", "SPEC", "PLAN", "NOTE"});
    for (const auto &route : connections)
    {
        const auto &from = route["from"];
        const auto &to = route["to"];
        const auto &source = node(number(from[0]));
        const auto &target = node(number(to[0]));
        auto port = fmt_spec(item(field(source, "outputs"), number(from[1])), true);
        if (port == "-")
            port = fmt_spec(item(field(target, "inputs"), number(to[1])), true);
        const auto &slot = field(target, "type") == "Mixer" ? item(field(target, "slots"), number(to[1])) : null_value;
        auto note = mixer_tags(slot, false);
        if (!flag(slot, "high") && number(from[1]) == 1 && priority_outputs(text(source, "type")))
            note = note.empty() ? StyledText("HIGH", Style::Warn) : StyledText("HIGH", Style::Warn) + ", " + note;
        if (flag(source, "paused"))
            append(note, "from " + styled_node_state(source), ", ");
        if (flag(target, "paused"))
            append(note, "to " + styled_node_state(target), ", ");
        if (field(field(source, "queue"), "online") == false)
            append(note, StyledText("src OFFLINE", Style::Dim), ", ");
        const bool in_plan = flag(route, "in_plan");
        table.add_row({std::to_string(number(route, "id")), endpoint(from), endpoint(to), std::move(port),
                              in_plan ? "yes" : "no", note.empty() ? "-" : note});
    }
    ui.section("Connections", '(' + std::to_string(connections.size()) + " total, " +
        std::to_string(planned_connections_) + " in plan)");
    table.render(ui, 2);
}

void DiagView::render_off_plan_nodes(UiWriter &ui) const
{
    const auto off_plan = std::count_if(nodes_.begin(), nodes_.end(),
        [](const auto &entry) { return !flag(*entry.second, "in_plan"); });
    if (off_plan == 0)
        return;

    // Follow the draft graph from its sinks using the same reachability rule as the engine.
    std::set<std::uint64_t> reachable;
    std::vector<std::uint64_t> downstream;
    for (const auto &entry : nodes_)
        if (!flag(*entry.second, "paused") && count(field(*entry.second, "outputs")) == 0)
        {
            reachable.insert(entry.first);
            downstream.push_back(entry.first);
        }
    while (!downstream.empty())
    {
        const auto id = downstream.back();
        downstream.pop_back();
        for (const auto &entry : routes(id).inputs)
        {
            const auto upstream = number((*entry.second)["from"][0]);
            const auto &source = node(upstream);
            if (!source.is_null() && !flag(source, "paused") && reachable.insert(upstream).second)
                downstream.push_back(upstream);
        }
    }

    ui.section("Off-Plan Nodes", section_count(off_plan));
    Table off_plan_nodes({Table::Numeric, Table::Text, Table::Text, Table::Text});
    for (const auto &entry : nodes_)
    {
        const auto &value = *entry.second;
        const auto id = entry.first;
        if (flag(value, "in_plan"))
            continue;
        const auto &links = routes(id);
        const bool has_links = !links.inputs.empty() || !links.outputs.empty();
        std::string reason = "(unconnected)";
        if (flag(value, "paused"))
        {
            if (has_links)
                reason = '(' + std::to_string(links.inputs.size()) + "I, " + std::to_string(links.outputs.size()) + "O)";
        }
        else if (reachable.count(id))
            reason = "(pending commit)";
        else if (has_links)
            reason = "(no active sink)";
        off_plan_nodes.add_row({'#' + std::to_string(id), text(value, "type"), styled_node_state(value),
                                      StyledText(std::move(reason), Style::Dim)});
    }
    off_plan_nodes.render(ui, 2);
}

} // namespace aereborn
