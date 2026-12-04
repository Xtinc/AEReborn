#include "diag_view.h"

#include "audio_plugins.h"
#include <algorithm>
#include <cmath>
#include <iomanip>
#include <initializer_list>
#include <locale>
#include <set>
#include <sstream>
#include <utility>

namespace aereborn
{

using Json = nlohmann::ordered_json;
static const Json null_value;

std::string terminal_text(const std::string &text)
{
    constexpr char hex[] = "0123456789ABCDEF";
    std::string result;
    for (const unsigned char ch : text)
    {
        if (ch >= 0x20 && ch <= 0x7e)
            result += static_cast<char>(ch);
        else
        {
            result += "\\x";
            result += hex[ch >> 4];
            result += hex[ch & 0xf];
        }
    }
    return result;
}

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

static const char *node_state(const Json &node)
{
    if (flag(node, "paused"))
        return flag(node, "in_plan") ? "PAUSE*" : "PAUSED";
    return flag(node, "in_plan") ? "RUN" : "OFF-PLAN";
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

static std::string zero_as_dash(std::uint64_t value)
{
    return value ? std::to_string(value) : "-";
}

static void append(std::string &result, const std::string &value, const char *separator)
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

static std::string queue_bar(const Json &frames, std::uint64_t capacity, QueueLabel label = QueueLabel::Percent)
{
    const auto percent = queue_percent(frames, capacity);
    const auto filled = percent < 0 ? 0 : (percent + 5) / 10;
    auto result = '[' + std::string(filled, '#') + std::string(10 - filled, '-') + "] " + fmt_pct(percent);
    if (label != QueueLabel::Percent)
    {
        result += " (" + (frames.is_number_unsigned() ? std::to_string(number(frames)) : "-");
        if (label == QueueLabel::WithCapacity)
            result += '/' + std::to_string(capacity);
        result += ')';
    }
    return result;
}

static std::string queue_bar(const Json &queue, QueueLabel label = QueueLabel::Percent)
{
    return queue_bar(field(queue, "frames"), number(queue, "capacity"), label);
}

static std::string queue_xruns(std::uint64_t underrun, std::uint64_t overflow)
{
    std::string result;
    if (underrun)
        result = "u:" + std::to_string(underrun) + 'f';
    if (overflow)
        append(result, "o:" + std::to_string(overflow) + 'f', " ");
    return result.empty() ? "-" : result;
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

static std::string mixer_tags(const Json &slot, bool bracketed)
{
    std::string result;
    for (const auto &entry : mixer_flags)
        if (flag(slot, entry.key))
            append(result, bracketed ? '[' + std::string(entry.tag) + ']' : entry.tag, bracketed ? " " : ", ");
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

static std::string error_tag(const Json &status)
{
    return has_error(status) ? '[' + text(status, "error") + ']' : "";
}

static void append_endpoint_errors(std::string &result, const Json &device, const Json &driver)
{
    append(result, error_tag(device), " ");
    if (field(driver, "error") != field(device, "error"))
        append(result, error_tag(driver), " ");
}

static double loss_pct(std::uint64_t received, std::uint64_t lost)
{
    const auto total = static_cast<double>(received) + lost;
    return total ? 100.0 * lost / total : 0.0;
}

static bool active_phase(const Json &phase)
{
    return phase == "priming" || phase == "playing";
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

static std::string tx_summary(const Json &tx, const char *spacing)
{
    return token_text(tx, "send_token") + spacing + std::to_string(number(tx, "packet_period_ms")) +
           "ms  dst=" + std::to_string(count(field(tx, "destinations"))) + spacing +
           "sent=" + std::to_string(number(tx, "packets_sent"));
}

static std::string fmt_source_addr(const Json &source, const char *spacing)
{
    const auto session = text(source, "session_ip");
    const auto gateway = text(source, "gateway_ip");
    return session == gateway ? "from=" + session : "session=" + session + spacing + "gw=" + gateway;
}

static std::string network_heading(const NetworkView &net)
{
    auto result = "Network  " + net.udp();
    if (!net.session_ip.empty())
        result += "  session=" + net.session_ip;
    return result;
}

static constexpr std::size_t terminal_width = 105;

// Keep individual fields intact in prose, even when an identifier alone exceeds the line budget.
static void write_wrapped(std::ostream &out, const std::string &line, std::size_t continuation = 6,
                          std::size_t width = terminal_width)
{
    std::size_t start = 0;
    std::size_t indent = 0;
    while (line.size() - start > width - indent)
    {
        const auto limit = start + width - indent;
        const auto first = line.find_first_not_of(' ', start);
        auto end = std::string::npos;
        bool quoted = false;
        for (auto i = first; i < line.size(); ++i)
        {
            if (quoted && line[i] == '\\' && i + 1 < line.size())
                ++i;
            else if (line[i] == '"')
                quoted = !quoted;
            else if (!quoted && line[i] == ' ')
            {
                if (i > limit)
                {
                    if (end == std::string::npos)
                        end = i;
                    break;
                }
                end = i;
            }
        }
        if (end == std::string::npos)
            break;
        const auto last = line.find_last_not_of(' ', end);
        out << std::string(indent, ' ') << line.substr(start, last + 1 - start) << '\n';
        start = line.find_first_not_of(' ', end);
        if (start == std::string::npos)
            return;
        indent = continuation;
    }
    out << std::string(indent, ' ') << line.substr(start) << '\n';
}

namespace
{

struct Table
{
    enum class Column { Text, Numeric, Unwrapped };

    Table(std::initializer_list<std::string> headings, std::initializer_list<std::size_t> right = {},
          std::initializer_list<std::size_t> unwrapped = {})
        : Table(headings.size(), right, unwrapped)
    {
        set_header(headings);
    }

    explicit Table(std::size_t columns, std::initializer_list<std::size_t> right = {},
                   std::initializer_list<std::size_t> unwrapped = {})
        : layout(columns, Column::Text)
    {
        for (const auto index : unwrapped)
            layout[index] = Column::Unwrapped;
        for (const auto index : right)
            right_align(index);
    }

    void set_header(std::vector<std::string> headings)
    {
        rows.push_back(std::move(headings));
        has_header = true;
    }

    void right_align(std::size_t index) { layout[index] = Column::Numeric; }

    std::size_t size() const { return rows.size() - has_header; }

    void render(std::ostream &out, const std::string &indent = "", bool limit_width = true,
                std::initializer_list<std::size_t> wrap_columns = {}) const
    {
        const auto columns = layout.size();
        std::vector<std::size_t> widths(columns, 0);
        for (const auto &row : rows)
            for (std::size_t i = 0; i < columns; ++i)
                widths[i] = std::max(widths[i], row[i].size());

        if (limit_width)
        {
            std::size_t total = indent.size() + 2 * (columns - 1);
            for (const auto width : widths)
                total += width;
            const auto heading_width = [&](std::size_t column) {
                return has_header ? rows.front()[column].size() : 0;
            };
            const auto can_wrap = [&](std::size_t column) {
                return layout[column] == Column::Text;
            };
            const auto shrink = [&](std::size_t column, std::size_t minimum) {
                minimum = std::max(minimum, heading_width(column));
                if (total > terminal_width && widths[column] > minimum && can_wrap(column))
                {
                    const auto reduction = std::min(total - terminal_width, widths[column] - minimum);
                    widths[column] -= reduction;
                    total -= reduction;
                }
            };
            shrink(columns - 1, 12);
            for (const auto column : wrap_columns)
                shrink(column, has_header ? 11 : 12);

            if (total > terminal_width)
            {
                std::vector<std::pair<std::size_t, std::size_t>> flexible;
                for (std::size_t i = 0; i < columns; ++i)
                {
                    const auto heading = heading_width(i);
                    if (can_wrap(i) && widths[i] > std::max<std::size_t>(12, heading))
                        flexible.emplace_back(widths[i] - heading, i);
                }
                // After a column reaches its minimum, it cannot contribute to the remaining space.
                std::stable_sort(flexible.begin(), flexible.end(),
                    [](const auto &first, const auto &second) { return first.first > second.first; });
                for (const auto &entry : flexible)
                    shrink(entry.second, 12);
            }
        }

        std::vector<std::size_t> starts(columns);
        for (const auto &row : rows)
        {
            std::fill(starts.begin(), starts.end(), 0);
            bool remaining;
            do
            {
                auto line = indent;
                remaining = false;
                for (std::size_t i = 0; i < columns; ++i)
                {
                    if (i)
                        line += "  ";
                    const auto &cell = row[i];
                    const auto start = starts[i];
                    auto end = cell.size();
                    if (end - start > widths[i])
                    {
                        end = cell.rfind(' ', start + widths[i]);
                        if (end == std::string::npos || end <= start)
                        {
                            const auto comma = cell.rfind(',', start + widths[i] - 1);
                            end = comma != std::string::npos && comma >= start ? comma + 1 : start + widths[i];
                        }
                    }
                    const auto pad = widths[i] - (end - start);
                    const bool numeric = layout[i] == Column::Numeric;
                    if (numeric)
                        line.append(pad, ' ');
                    line.append(cell, start, end - start);
                    if (!numeric && i + 1 < columns)
                        line.append(pad, ' ');
                    const auto next = cell.find_first_not_of(' ', end);
                    starts[i] = next == std::string::npos ? cell.size() : next;
                    remaining |= starts[i] < cell.size();
                }
                const auto end = line.find_last_not_of(' ');
                out << line.substr(0, end == std::string::npos ? 0 : end + 1) << '\n';
            } while (remaining);
        }
    }

    std::vector<std::vector<std::string>> rows;

  private:
    std::vector<Column> layout;
    bool has_header = false;
};

} // namespace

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

static bool render_object_array(std::ostream &out, const Json &array)
{
    if (array.empty() || !array.front().is_object() || array.front().empty())
        return false;

    std::vector<std::string> keys, headings;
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
        std::vector<std::string> row;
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
        table.rows.push_back(std::move(row));
    }
    for (std::size_t i = 0; i < keys.size(); ++i)
        if (kinds[i] == CellKind::Number)
            table.right_align(i);
    table.render(out, "  ");
    return true;
}

static void render_generic_node(std::ostream &out, const Json &node)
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
                out << "State\n";
                write_wrapped(out, "  " + diagnostic_fields(node, true, node.size()), 2, 88);
                wrote_state = true;
            }
            continue;
        }

        out << diagnostic_heading(it.key()) << '\n';
        if (it->is_object())
        {
            const auto fields = diagnostic_fields(*it, false, it->size());
            write_wrapped(out, fields.empty() ? "  -" : "  " + fields, 2, 88);
        }
        else if (!render_object_array(out, *it))
            write_wrapped(out, "  " + diagnostic_value(*it), 2, 88);
    }
}

void render_devices(std::ostream &out, const std::vector<DeviceInfo> &devices)
{
    Table table({"DIRECTION", "DEVICE", "SELECTOR"});
    for (const auto &device : devices)
    {
        const auto *direction = device.capture && device.playback ? "Capture / Playback"
                              : device.capture ? "Capture" : "Playback";
        table.rows.push_back({direction, device.description.empty() ? "-" : terminal_text(device.description),
                              terminal_text(device.name)});
    }
    table.render(out, "", false);
    if (devices.empty())
        out << "No hardware audio devices found.\n";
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

static std::string endpoint_info(std::string info, const Json &device, const Json &driver)
{
    if (field(driver, "state").is_string() && field(driver, "state") != "Running")
        append(info, '[' + text(driver, "state") + ']', " ");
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

static void append_voice_rows(Table &table, const PlayerView &player, const std::string &node_prefix = "")
{
    const bool detailed = node_prefix.empty();
    const auto label = detailed ? QueueLabel::WithFrames : QueueLabel::Percent;
    for (std::size_t i = 0; i < player.voices.size(); ++i)
    {
        const auto &voice = player.voices[i];
        if (!active_voice(voice))
            continue;
        const auto &slot = item(player.slots, i);
        auto phase = text(voice, "phase");
        if (detailed && phase == "playing" && field(slot, "online") == false)
            phase += " !gate";
        auto file = text(voice, "file");
        table.rows.push_back({node_prefix + std::to_string(i), std::move(phase),
            flag(voice, "high") ? "HIGH" : "-", decimal(voice, "gain", 2),
            queue_bar(field(slot, "frames"), player.capacity, label), detailed ? std::move(file) : fmt_target(file)});
    }
}

void DiagView::render_summary(std::ostream &out) const
{
    const auto &engine = doc_["engine"];
    auto state = text(engine, "state");
    for (auto &ch : state)
        if (ch >= 'a' && ch <= 'z')
            ch = static_cast<char>(ch - ('a' - 'A'));
    const auto period = number(engine, "period_ms");
    const auto cost = number(engine, "tick_us");
    auto line = "Engine  [" + state + "]  " + std::to_string(period) + "ms  plan=#" +
        std::to_string(number(engine, "plan")) + "  tick=#" + std::to_string(number(engine, "tick")) +
        "  cost=" + std::to_string(cost) + "us";
    if (period)
        line += " (" + fixed(static_cast<double>(cost) / (10.0 * period), 1) + "%)";
    if (const auto missed = number(engine, "missed_periods"))
        line += "  [MISSED=" + std::to_string(missed) + ']';
    if (flag(engine, "dirty"))
        line += "  [DIRTY]";
    write_wrapped(out, line);
}

static std::string source_identity(const Json &source, const char *address_spacing = "  ")
{
    return token_text(source, "send_token") + "  " + fmt_source_addr(source, address_spacing) + "  " +
        text(source, "phase") + "  " + fmt_spec(source, true) + source_flags(source);
}

static std::string source_metrics(const Json &source, bool detailed)
{
    const auto received = number(source, "rx_packets");
    const auto lost = number(source, "lost_packets");
    auto line = "buf=" + decimal(source, "buffered_ms", 1) + '/' + decimal(source, "target_ms", 1) + "ms";
    if (detailed)
        line += " (jb=" + decimal(source, "jitter_buffer_ms", 1) +
                " po=" + decimal(source, "playout_buffer_ms", 1) + ')';
    line += "  drift=" + fmt_drift(field(source, "drift_ppm"), "-ppm") +
        "  loss=" + fixed(loss_pct(received, lost), 2) + "%  jit=" +
        decimal(source, "jitter_avg_ms", 1) + '/' + decimal(source, "jitter_max_ms", 1) + "ms";
    if (!detailed)
        line += "  pkts=" + std::to_string(received) + '/' + std::to_string(lost) +
                '/' + std::to_string(number(source, "dropped_packets"));
    return line;
}

void DiagView::render_net(std::ostream &out) const
{
    NetworkView net;
    for (const auto &entry : nodes_)
        net.add(entry.first, *entry.second);
    if (net.empty())
    {
        out << "Network not configured (no NetTx/NetRx nodes).\n";
        return;
    }
    out << network_heading(net);
    if (net.receive_errors)
        out << "  rx_err=" << net.receive_errors << " [!]";
    out << '\n';

    if (!net.senders.empty())
    {
        out << "\nSenders (" << net.senders.size() << ")\n";
        Table table({"ID", "STATE", "TOK", "SPEC", "PKT", "DST", "QUEUE", "OVF", "SENT", "ERR", "FLAGS"},
                    {0, 2, 4, 5, 7, 8, 9}, {6});
        for (const auto &sender : net.senders)
        {
            const auto &tx = sender.data;
            const auto &queue = field(sender.node, "queue");
            const auto overflow = number(queue, "overflow");
            table.rows.push_back({std::to_string(sender.id), node_state(sender.node),
                std::to_string(number(tx, "send_token")), node_spec(sender.node, false),
                std::to_string(number(tx, "packet_period_ms")) + "ms", std::to_string(count(field(tx, "destinations"))),
                queue_bar(queue), overflow ? std::to_string(overflow) + 'f' : "-",
                std::to_string(number(tx, "packets_sent")), zero_as_dash(number(tx, "send_errors")),
                flag(tx, "high_priority") ? "HIGH" : "-"});
        }
        table.render(out, "  ");
    }

    std::vector<std::pair<std::uint64_t, const Json *>> active_sources;
    if (!net.receivers.empty())
    {
        out << "\nReceivers (" << net.receivers.size() << ")\n";
        Table table({"ID", "STATE", "TOK", "SPEC", "SRC", "MUTES", "DROP(codec/inv/src)"}, {0, 2, 4, 5, 6});
        for (const auto &receiver : net.receivers)
        {
            const auto &rx = receiver.data;
            const auto &sources = array_field(rx, "sources");
            const ReceiveDrops drops(rx);
            table.rows.push_back({std::to_string(receiver.id), node_state(receiver.node),
                std::to_string(number(rx, "recv_token")), node_spec(receiver.node, false), std::to_string(sources.size()),
                std::to_string(count(field(rx, "mute_rules"))), drops.any() ? drops.counts() : "-"});
            for (const auto &source : sources)
                if (active_phase(field(source, "phase")))
                    active_sources.emplace_back(receiver.id, &source);
        }
        table.render(out, "  ");
    }

    if (!active_sources.empty())
    {
        out << "\nActive Sources (" << active_sources.size() << ")  [pkts: rx/lost/drop]\n";
        for (const auto &entry : active_sources)
        {
            write_wrapped(out, "  #" + std::to_string(entry.first) + "  " + source_identity(*entry.second, " "));
            write_wrapped(out, "       " + source_metrics(*entry.second, false), 7);
        }
    }
}

static void render_network_status(std::ostream &out, const NetworkView &net, std::vector<std::string> &alerts)
{
    if (net.empty())
        return;
    out << '\n' << network_heading(net) << '\n';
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
        auto line = "  TX  #" + id + "  " + tx_summary(tx, "  ");
        if (errors)
            line += "  err=" + std::to_string(errors);
        write_wrapped(out, line);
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
        double worst_loss = 0, worst_jitter = 0;
        for (const auto &source : sources)
        {
            const auto lost = number(source, "lost_packets");
            const auto loss = loss_pct(number(source, "rx_packets"), lost);
            worst_loss = std::max(worst_loss, loss);
            const auto &jitter = field(source, "jitter_max_ms");
            if (jitter.is_number())
                worst_jitter = std::max(worst_jitter, jitter.get<double>());
            const auto dropped = number(source, "dropped_packets");
            const auto &drift = field(source, "drift_ppm");
            const bool drifting = large_drift(drift);
            if (!lost && !dropped && !drifting)
                continue;
            auto alert = label + token_text(source, "send_token") + "  " + fmt_source_addr(source, "  ");
            if (lost || dropped)
                alert += "  loss=" + fixed(loss, 2) + "% (lost=" + std::to_string(lost) +
                         ", drop=" + std::to_string(dropped) + ')';
            if (drifting)
                alert += "  drift=" + fmt_drift(drift);
            alerts.push_back(std::move(alert));
        }
        auto line = "  RX  #" + id + "  " + token_text(rx, "recv_token") +
            "  src=" + std::to_string(sources.size());
        if (worst_loss > 0)
            line += "  loss=" + fixed(worst_loss, 2) + '%';
        if (!sources.empty())
            line += "  jit_max=" + fixed(worst_jitter, 1) + "ms";
        write_wrapped(out, line);
    }
}

void DiagView::render_status(std::ostream &out) const
{
    render_summary(out);
    const auto &engine = doc_["engine"];
    NetworkView net;
    std::vector<std::string> alerts;
    if (const auto missed = number(engine, "missed_periods"))
        alerts.push_back("engine: missed periods=" + std::to_string(missed));
    Table endpoints({"ID", "TYPE", "STATE", "QUEUE", "XRUN", "BACKEND", "TARGET", "INFO"},
                    {0}, {3, 5, 6});
    Table players({"NODE", "PHASE", "PRIO", "GAIN", "QUEUE", "FILE"}, {0, 3}, {4, 5});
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
            append_voice_rows(players, player, '#' + id + ':');
            continue;
        }

        const auto &queue = field(value, "queue");
        const auto &device = field(value, "device_status");
        const auto &driver = backend(entry.first);
        if (view != NodeView::Endpoint && !queue.is_object() &&
            !device.is_object() && driver.is_null())
            continue;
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
            if (backend_alert && field(driver, "error") != field(device, "error"))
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
        endpoints.rows.push_back({id, label, node_state(value),
            queue.is_object() ? queue_bar(queue) : "-", queue_xruns(underrun, overflow),
            std::move(family), target.empty() ? "-" : std::move(target),
            endpoint_info(std::move(drift_info), device, driver)});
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

    std::ostringstream network_summary;
    render_network_status(network_summary, net, alerts);
    write_wrapped(out, "Graph   " + std::to_string(nodes_.size()) + " nodes (" + std::to_string(planned_nodes) +
        " in plan, " + std::to_string(paused_nodes) + " paused)  " + std::to_string(doc_["connections"].size()) + " conns (" +
        std::to_string(planned_connections_) + " in plan)  " + std::to_string(doc_["backends"].size()) + " backends");
    if (!alerts.empty())
    {
        out << "\nAlerts (" << alerts.size() << ")\n";
        for (const auto &alert : alerts)
            write_wrapped(out, "  [!] " + alert);
    }
    const auto endpoint_count = endpoints.size();
    if (endpoint_count)
    {
        out << "\nEndpoints & Devices (" << endpoint_count << ")\n";
        endpoints.render(out, "  ");
    }
    else
        out << "\nEndpoints & Devices\n  (none)\n";
    if (players.size())
    {
        out << "\nPlayers (" << players.size() << " active / " << player_slots << " slots)\n";
        players.render(out, "  ");
    }
    else if (has_players)
        out << "\nPlayers  0 active / " << player_slots << " slots\n";
    out << network_summary.str();
}

static std::string node_summary(const Json &value, const Json &driver, std::size_t connected_inputs)
{
    const auto view = node_view(field(value, "type"));
    auto summary = node_metadata_summary(value, view);
    if (view == NodeView::Generic || view == NodeView::Matrix)
    {
        append(summary, format_node_alerts(value, true), "  ");
        return summary.empty() ? "-" : summary;
    }
    if (!summary.empty())
        return summary;
    if (view == NodeView::Mixer)
        return mixer_summary(value, connected_inputs);
    if (view == NodeView::Player)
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
        auto result = std::to_string(active) + '/' + std::to_string(player.total) + " active";
        if (first_file)
        {
            result += " (" + fmt_target(text(*first_file, "file"));
            if (active > 1)
                result += " +" + std::to_string(active - 1);
            result += ')';
        }
        if (player.offline)
            result += " [OFFLINE]";
        return result;
    }
    const auto &queue = field(value, "queue");
    const auto &tx = field(value, "net_tx");
    if (tx.is_object())
    {
        auto result = compact_queue(queue) + "  " + tx_summary(tx, " ");
        if (const auto errors = number(tx, "send_errors"))
            result += " err=" + std::to_string(errors);
        if (const auto overflow = number(queue, "overflow"))
            result += " o:" + std::to_string(overflow) + 'f';
        return result;
    }
    const auto &rx = field(value, "net_rx");
    if (rx.is_object())
    {
        const auto &sources = array_field(rx, "sources");
        std::size_t playing = 0, priming = 0, muted = 0;
        double worst_loss = 0;
        for (const auto &source : sources)
        {
            worst_loss = std::max(worst_loss, loss_pct(number(source, "rx_packets"), number(source, "lost_packets")));
            const auto &phase = field(source, "phase");
            if (!active_phase(phase))
                continue;
            if (flag(source, "muted"))
                ++muted;
            else if (phase == "playing")
                ++playing;
            else
                ++priming;
        }
        auto result = token_text(rx, "recv_token") + "  src=" + std::to_string(sources.size());
        std::string phases;
        if (playing)
            append(phases, std::to_string(playing) + " playing", ", ");
        if (priming)
            append(phases, std::to_string(priming) + " priming", ", ");
        if (muted)
            append(phases, std::to_string(muted) + " muted", ", ");
        if (!phases.empty())
            result += " (" + phases + ')';
        if (worst_loss > 0)
            result += " loss=" + fixed(worst_loss, 2) + '%';
        return result;
    }

    std::string result;
    if (queue.is_object())
        result = compact_queue(queue);
    const auto &device = field(value, "device_status");
    const auto description = endpoint_backend(driver, unavailable_device_state(device), true);
    if (description != "-")
        append(result, description, "  ");
    append(result, backend_target(value, driver), "  ");
    append_endpoint_errors(result, device, driver);
    const auto lost = queue_xruns(number(queue, "underrun"), number(queue, "overflow"));
    if (lost != "-")
        append(result, lost, " ");
    return result.empty() ? "-" : result;
}

void DiagView::render_nodes(std::ostream &out, const std::string &type_filter) const
{
    Table table({"ID", "TYPE", "STATE", "IO", "SPEC", "SUMMARY"}, {0});
    const auto filter = lower(type_filter);
    for (const auto &entry : nodes_)
    {
        const auto &value = *entry.second;
        const auto type = text(value, "type");
        if (!filter.empty() && !(filter == "net" && (type == "NetTx" || type == "NetRx")) && lower(type) != filter)
            continue;
        const auto io = std::to_string(count(field(value, "inputs"))) + "->" +
                        std::to_string(count(field(value, "outputs")));
        table.rows.push_back({std::to_string(entry.first), type, node_state(value), io, node_spec(value, false),
                              node_summary(value, backend(entry.first), routes(entry.first).inputs.size())});
    }
    table.render(out);
    if (table.size() == 0)
        out << "No matching nodes.\n";
}

static void render_node_header(std::ostream &out, std::uint64_t id, const Json &value, NodeView view)
{
    const auto type = text(value, "type");
    auto line = "Node #" + std::to_string(id) + "  " + type + "  [" + node_state(value) + ']';
    const auto spec = node_spec(value, true);
    if (spec != "-")
        line += "  " + spec;
    const auto &tx = field(value, "net_tx");
    const auto &rx = field(value, "net_rx");
    if (view == NodeView::Player && field(field(value, "player_status"), "online") == false)
        line += "  [OFFLINE]";
    else if (view != NodeView::Generic && tx.is_object())
        line += "  " + token_text(tx, "send_token") + "  " + std::to_string(number(tx, "packet_period_ms")) + "ms" +
                (flag(tx, "high_priority") ? "  [HIGH]" : "");
    else if (view != NodeView::Generic && rx.is_object())
        line += "  " + token_text(rx, "recv_token");
    append(line, node_metadata_summary(value, view), "  ");
    write_wrapped(out, line, 2);
    out << std::string(72, '-') << '\n';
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

void DiagView::render_node_routing(std::ostream &out, std::uint64_t id, const Json &value) const
{
    const auto &links = routes(id);
    const auto type = text(value, "type");
    const auto &slots = field(value, "slots");
    const bool mixer = type == "Mixer";
    const bool show_spec = type == "Matrix" || type == "Convert";
    out << "Routing";
    if (mixer)
        out << " (" << links.inputs.size() << '/' << count(field(value, "inputs")) << " I connected)";
    out << '\n';
    Table table(show_spec ? 5u : 4u);
    const auto add = [&](const std::string &port, const Json &spec, bool input,
                         const std::string &peers, const std::string &tags) {
        std::vector<std::string> row{port};
        if (show_spec)
            row.push_back(fmt_spec(spec));
        row.emplace_back(input ? "<-" : "->");
        row.push_back(peers);
        row.push_back(tags);
        table.rows.push_back(std::move(row));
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
            std::string tags;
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
                    add(port, null_value, input, '(' + std::to_string(end - i) + " unconnected)", "");
                    i = end - 1;
                }
                else
                    add(port, ports[i], input, "(unconnected)", tags);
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
                append(tags, "[off-plan]", "  ");
                add(planned.empty() ? port : "", ports[i], input, draft, tags);
            }
        }
    }
    if (table.rows.empty())
        out << "  (unconnected)\n";
    else
        table.render(out, "  ", true, {show_spec ? 3u : 2u});
}

static void render_player_node(std::ostream &out, const Json &value)
{
    const PlayerView player(value);
    Table table({"SLOT", "PHASE", "PRIO", "GAIN", "QUEUE", "FILE"}, {0, 3}, {4, 5});
    append_voice_rows(table, player);
    out << "Voices (" << table.size() << '/' << player.total << " active, cap=" << player.capacity << "f)\n";
    if (table.size())
        table.render(out, "  ");
    else
        out << "  (idle)\n";
}

static void render_tx_node(std::ostream &out, const Json &tx, const Json &queue)
{
    out << "Tx\n";
    write_wrapped(out, "  " + queue_bar(queue, QueueLabel::WithCapacity) +
        "  ovf=" + std::to_string(number(queue, "overflow")) + "  sent=" + std::to_string(number(tx, "packets_sent")) +
        "  err=" + std::to_string(number(tx, "send_errors")));
    const auto &destinations = array_field(tx, "destinations");
    out << "Destinations (" << destinations.size() << ")\n";
    if (destinations.empty())
        return;
    Table table({"#", "IP", "PORT", "RECV_TOK"}, {0, 2, 3});
    for (std::size_t i = 0; i < destinations.size(); ++i)
    {
        const auto &destination = destinations[i];
        table.rows.push_back({std::to_string(i), text(destination, "ip"),
            std::to_string(number(destination, "port")), std::to_string(number(destination, "recv_token"))});
    }
    table.render(out, "  ");
}

static void render_rx_node(std::ostream &out, const Json &rx)
{
    const ReceiveDrops drops(rx);
    if (drops.any())
        out << "Drops  codec=" << drops.codec << "  invalid=" << drops.invalid << "  sources=" << drops.sources << '\n';
    const auto &rules = array_field(rx, "mute_rules");
    if (!rules.empty())
    {
        out << "Mute Rules (" << rules.size() << ")\n";
        Table table({"#", "SESSION_IP", "GATEWAY_IP", "SEND_TOK"}, {0, 3});
        for (std::size_t i = 0; i < rules.size(); ++i)
        {
            const auto &rule = rules[i];
            const auto session = text(rule, "session_ip", "");
            const auto gateway = text(rule, "gateway_ip", "");
            table.rows.push_back({std::to_string(i), session.empty() ? "*" : session,
                gateway.empty() ? "*" : gateway, std::to_string(number(rule, "send_token"))});
        }
        table.render(out, "  ");
    }
    const auto &sources = array_field(rx, "sources");
    out << "Sources (" << sources.size() << ")\n";
    for (std::size_t i = 0; i < sources.size(); ++i)
    {
        const auto &source = sources[i];
        const auto label = std::to_string(i);
        const auto indent = 5 + label.size();
        const std::string prefix(indent, ' ');
        write_wrapped(out, "  [" + label + "] " + source_identity(source), indent);
        write_wrapped(out, prefix + source_metrics(source, true), indent);
        write_wrapped(out, prefix + "pkts: rx=" + std::to_string(number(source, "rx_packets")) +
            "  lost=" + std::to_string(number(source, "lost_packets")) +
            "  ooo=" + std::to_string(number(source, "ooo_packets")) +
            "  late=" + std::to_string(number(source, "late_packets")) +
            "  dup=" + std::to_string(number(source, "duplicate_packets")) +
            "  drop=" + std::to_string(number(source, "dropped_packets")), indent);
    }
}

static void render_endpoint_node(std::ostream &out, const Json &value, const Json &driver)
{
    const auto &queue = field(value, "queue");
    const auto &device = field(value, "device_status");
    if (queue.is_object())
    {
        out << "Queue\n";
        auto line = "  " + queue_bar(queue, QueueLabel::WithCapacity);
        for (const auto *key : {"underrun", "overflow"})
        {
            const auto &frames = field(queue, key);
            if (frames.is_number_unsigned())
            {
                const auto lost = number(frames);
                line += "  " + std::string(key) + '=' + std::to_string(lost) + (lost ? "f" : "");
            }
        }
        if (field(queue, "bound") == false)
            line += "  [UNBOUND]";
        else if (field(queue, "online") == false)
            line += "  [OFFLINE]";
        else if (field(queue, "steady") == false)
            line += "  [PREFILL]";
        write_wrapped(out, line);
    }
    if (!driver.is_object() && !device.is_object())
        return;
    out << "Backend\n";
    auto line = driver.is_object() ? "  " + text(driver, "type") + " [" + text(driver, "state") + "]  " + backend_mode(driver)
                                   : "  (no backend) [" + text(device, "state") + ']';
    const auto file = text(driver, "file", "");
    const auto actual = text(device, "device", "");
    const auto configured = text(value, "name", "");
    if (!file.empty())
        line += "  file=" + quote_terminal(file);
    if (!actual.empty())
        line += "  dev=" + quote_terminal(actual);
    if (!configured.empty() && field(value, "name") != field(device, "device"))
        line += " (cfg=" + quote_terminal(configured) + ')';
    write_wrapped(out, line, 2);
    if (driver.is_object())
    {
        line = "  " + fmt_spec(field(driver, "device")) + "  max=" + std::to_string(number(driver, "max_frames")) + 'f';
        line += backend_features(driver, true);
        const auto drift = fmt_drift(backend_drift(driver), "");
        if (!drift.empty())
            line += "  drift=" + drift;
        write_wrapped(out, line, 2);
    }
    const bool device_failed = has_error(device);
    const bool backend_failed = has_error(driver);
    if (device_failed || backend_failed)
    {
        line = "  error=" + text(device_failed ? device : driver, "error");
        if (backend_failed)
        {
            if (device_failed && field(device, "error") != field(driver, "error"))
                line += "  backend_error=" + text(driver, "error");
            const auto message = text(driver, "error_message", "");
            if (!message.empty())
                line += " (" + quote_terminal(message) + ')';
        }
        write_wrapped(out, line, 2);
    }
    const auto native = hresult(driver);
    if (!native.empty())
        write_wrapped(out, "  native: op=" + text(driver, "operation") + " hresult=" + native, 2);
}

static void render_node_runtime(std::ostream &out, const Json &value, NodeView view, const Json &driver)
{
    switch (view)
    {
    case NodeView::Player:
        render_player_node(out, value);
        break;
    case NodeView::NetTx:
        render_tx_node(out, field(value, "net_tx"), field(value, "queue"));
        break;
    case NodeView::NetRx:
        render_rx_node(out, field(value, "net_rx"));
        break;
    case NodeView::Endpoint:
        render_endpoint_node(out, value, driver);
        break;
    case NodeView::Generic:
        render_generic_node(out, value);
        break;
    case NodeView::Matrix:
    case NodeView::Mixer:
        break;
    }
}

bool DiagView::render_node(std::ostream &out, std::uint64_t id) const
{
    const auto &value = node(id);
    if (value.is_null())
        return false;
    const auto view = node_view(field(value, "type"));
    render_node_header(out, id, value, view);
    render_node_routing(out, id, value);
    render_node_runtime(out, value, view, view == NodeView::Endpoint ? backend(id) : null_value);
    return true;
}

static std::vector<std::string> backend_columns(const Json &value, const Json &driver)
{
    auto target = backend_target(value, driver);
    std::vector<std::string> row{text(driver, "type"), text(driver, "state"), fmt_spec(field(driver, "device")),
                                 std::to_string(number(driver, "max_frames")), backend_mode(driver) + backend_features(driver, false),
                                 target.empty() ? "-" : std::move(target)};
    if (!value.is_null())
        row.push_back(fmt_drift(backend_drift(driver)));
    row.push_back(backend_error(driver));
    return row;
}

void DiagView::render_backends(std::ostream &out) const
{
    Table attached({"NODE", "TYPE", "STATE", "DEVICE SPEC", "MAXF", "FLAGS", "TARGET", "INFO", "ERROR"},
                   {0, 4, 7}, {1, 6});
    Table offline({"NODE", "TYPE", "STATE", "DEVICE", "ERROR"}, {0}, {3});
    Table detached({"TYPE", "STATE", "DEVICE SPEC", "MAXF", "FLAGS", "TARGET", "ERROR"}, {3}, {0, 4, 5});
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
            attached.rows.push_back(std::move(row));
        }
        else if (device.is_object())
        {
            const auto name = backend_target(value, driver);
            offline.rows.push_back({id, text(value, "type"), text(device, "state"), name.empty() ? "-" : name,
                                    has_error(device) ? text(device, "error") : "-"});
        }
    }
    for (const auto *driver : detached_backends_)
        detached.rows.push_back(backend_columns(null_value, *driver));

    attached.render(out, "", true, {3, 5});
    if (offline.size())
    {
        out << "\nOffline Devices (" << offline.size() << ")\n";
        offline.render(out, "  ");
    }
    if (detached.size())
    {
        out << "\nDetached Backends (" << detached.size() << ")\n";
        detached.render(out, "  ");
    }
}

void DiagView::render_graph(std::ostream &out) const
{
    const auto &engine = doc_["engine"];
    const auto &plan = doc_["plan_order"];
    const auto &connections = doc_["connections"];
    out << "Plan Order (plan=#" << number(engine, "plan") << ", " << plan.size() << " nodes)\n";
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
                out << line << '\n';
                line = "  -> ";
            }
        }
        line += step;
    }
    out << line << '\n';
    if (!pending_removed.empty())
        write_wrapped(out, "  Pending remove (in plan until commit): " + pending_removed, 2);

    Table table({"CONN", "FROM", "TO", "SPEC", "PLAN", "NOTE"}, {0});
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
            note = note.empty() ? "HIGH" : "HIGH, " + note;
        if (flag(source, "paused"))
            append(note, "from " + std::string(node_state(source)), ", ");
        if (flag(target, "paused"))
            append(note, "to " + std::string(node_state(target)), ", ");
        if (field(field(source, "queue"), "online") == false)
            append(note, "src OFFLINE", ", ");
        const bool in_plan = flag(route, "in_plan");
        table.rows.push_back({std::to_string(number(route, "id")), endpoint(from), endpoint(to), std::move(port),
                              in_plan ? "yes" : "no", note.empty() ? "-" : note});
    }
    out << "\nConnections (" << connections.size() << " total, " << planned_connections_ << " in plan)\n";
    table.render(out, "  ");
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

    out << "\nOff-Plan Nodes (" << off_plan << ")\n";
    Table off_plan_nodes(4, {0});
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
        off_plan_nodes.rows.push_back({'#' + std::to_string(id), text(value, "type"), node_state(value), std::move(reason)});
    }
    off_plan_nodes.render(out, "  ");
}

} // namespace aereborn
