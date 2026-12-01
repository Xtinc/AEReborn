#include "diag_view.h"

#include "audio_types.h"
#include <algorithm>
#include <iomanip>
#include <initializer_list>
#include <locale>
#include <set>
#include <sstream>
#include <utility>

namespace aereborn
{

using Json = nlohmann::json;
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

static const char *boolean(bool value)
{
    return value ? "true" : "false";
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

static std::string spec(const Json &value)
{
    if (number(value, "rate") == 0)
        return "-";
    return rate_name(number(value, "rate")) + '/' + std::to_string(number(value, "channels")) +
           "ch " + text(value, "format");
}

static int queue_percent(const Json &frames, std::uint64_t capacity)
{
    if (!frames.is_number_unsigned() || capacity == 0)
        return -1;
    return static_cast<int>(100.0 * (static_cast<double>(std::min(number(frames), capacity)) /
                                    static_cast<double>(capacity)) + 0.5);
}

static std::string queue_bar(const Json &frames, std::uint64_t capacity, bool show_frames = false)
{
    const auto percent = queue_percent(frames, capacity);
    const auto filled = percent < 0 ? 0 : (percent + 5) / 10;
    auto result = '[' + std::string(filled, '#') + std::string(10 - filled, '-') + "] ";
    if (show_frames)
        return result + (frames.is_number_unsigned() ? std::to_string(number(frames)) : "-") + '/' +
               std::to_string(capacity);
    const auto percent_text = percent < 0 ? std::string("-") : std::to_string(percent);
    return result + (percent_text.size() == 1 ? " " : "") + percent_text + '%';
}

static std::string loss(const Json &queue)
{
    std::string result;
    if (const auto underrun = number(queue, "underrun"))
        result = "u:" + std::to_string(underrun) + 'f';
    if (const auto overflow = number(queue, "overflow"))
    {
        if (!result.empty())
            result += ' ';
        result += "o:" + std::to_string(overflow) + 'f';
    }
    return result.empty() ? "-" : result;
}

static std::string mixer_tags(const Json &slot, bool bracketed = false)
{
    std::string result;
    for (const auto &tag : {std::make_pair("high", "HIGH"), {"muted", "MUTE"}, {"suppressed", "SUPP"}})
        if (flag(slot, tag.first))
        {
            if (!result.empty())
                result += ' ';
            result += bracketed ? '[' + std::string(tag.second) + ']' : tag.second;
        }
    return result;
}

static std::string mixer_summary(const Json &slots)
{
    auto result = "slots:" + std::to_string(count(slots));
    for (const auto &tag : {std::make_pair("high", "high"), {"muted", "muted"}, {"suppressed", "supp"}})
    {
        std::string indexes;
        for (std::size_t i = 0; i < count(slots); ++i)
            if (flag(slots[i], tag.first))
            {
                if (!indexes.empty())
                    indexes += ',';
                indexes += std::to_string(i);
            }
        if (!indexes.empty())
            result += " | " + std::string(tag.second) + ":[" + indexes + ']';
    }
    return result;
}

static bool active_voice(const Json &voice)
{
    const auto &phase = field(voice, "phase");
    return phase.is_string() && phase != "idle";
}

static std::size_t active_voices(const Json &voices)
{
    return voices.is_array() ? std::count_if(voices.begin(), voices.end(), active_voice) : 0;
}

static std::string backend_detail(const Json &backend)
{
    std::string result;
    if (field(backend, "file").is_string())
        result = "file=" + text(backend, "file");
    if (field(backend, "drift_ppm").is_number())
        result += (result.empty() ? "drift=" : " drift=") + decimal(backend, "drift_ppm", 1, true) + "ppm";
    if (field(backend, "operation").is_string())
        result += (result.empty() ? "operation=" : " operation=") + text(backend, "operation");
    if (field(backend, "hresult").is_number_unsigned())
    {
        std::ostringstream out;
        out.imbue(std::locale::classic());
        out << "hresult=0x" << std::hex << std::uppercase << std::setw(8) << std::setfill('0')
            << number(backend, "hresult");
        result += (result.empty() ? "" : " ") + out.str();
    }
    return result.empty() ? "-" : result;
}

static const char *backend_mode(const Json &backend)
{
    if (!flag(backend, "active"))
        return "passive";
    return flag(backend, "async") ? "async" : "sync";
}

static const char *backend_flags(const Json &backend)
{
    const bool mapped = flag(backend, "channel_map");
    if (flag(backend, "fir"))
        return mapped ? "FIR,MAP" : "FIR";
    return mapped ? "MAP" : "-";
}

static std::string device_summary(const Json &device, const Json &backend)
{
    std::string result;
    if (device.is_object())
    {
        result = text(device, "state");
        if (field(device, "device").is_string())
            result += ' ' + text(device, "device");
        if (field(device, "error") != "OK")
            result += " ERR:" + text(device, "error");
    }
    if (backend.is_object())
    {
        if (!result.empty())
            result += " | ";
        result += text(backend, "type") + '(' + text(backend, "state") + ')';
        const auto detail = backend_detail(backend);
        if (detail != "-")
            result += ' ' + detail;
    }
    else if (device.is_object())
        result += " (no backend)";
    return result.empty() ? "-" : result;
}

struct DiagView::Table
{
    Table(std::initializer_list<std::string> headings, std::initializer_list<std::size_t> right = {})
        : rows{headings}, numeric(headings.size(), false)
    {
        for (const auto index : right)
            numeric[index] = true;
    }

    void render(std::ostream &out, const char *indent = "") const
    {
        std::vector<std::size_t> widths(numeric.size(), 0);
        for (const auto &row : rows)
            for (std::size_t i = 0; i < widths.size(); ++i)
                widths[i] = std::max(widths[i], row[i].size());
        for (const auto &row : rows)
        {
            out << indent;
            for (std::size_t i = 0; i < widths.size(); ++i)
            {
                if (i)
                    out << "  ";
                const auto pad = widths[i] - row[i].size();
                if (numeric[i])
                    out << std::string(pad, ' ');
                out << row[i];
                if (!numeric[i] && i + 1 < widths.size())
                    out << std::string(pad, ' ');
            }
            out << '\n';
        }
    }

    std::vector<std::vector<std::string>> rows;
    std::vector<bool> numeric;
};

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
        if (const auto id = number(value, "node"))
            backends_.emplace(id, &value);
    for (const auto &value : doc_["connections"])
        if (!route_address(field(value, "from")) || !route_address(field(value, "to")))
            throw Error(RetCode::INVFMT, "Invalid diagnostics snapshot: invalid connection address");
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

void DiagView::render_summary(std::ostream &out) const
{
    const auto &engine = doc_["engine"];
    auto state = text(engine, "state");
    for (auto &ch : state)
        if (ch >= 'a' && ch <= 'z')
            ch = static_cast<char>(ch - ('a' - 'A'));
    out << "Engine  [" << state << "]  period=" << number(engine, "period_ms") << "ms  plan=#"
        << number(engine, "plan") << "  tick=" << number(engine, "tick") << "  tick_us="
        << number(engine, "tick_us") << "us";
    if (const auto period = number(engine, "period_ms"))
        out << " (" << fixed(static_cast<double>(number(engine, "tick_us")) / (10.0 * period), 1) << "%)";
    out << "  missed=" << number(engine, "missed_periods");
    if (flag(engine, "dirty"))
        out << "  [DIRTY]";
    out << '\n';
}

void DiagView::render_status(std::ostream &out) const
{
    render_summary(out);
    const auto &engine = doc_["engine"];
    const auto &connections = doc_["connections"];
    std::vector<std::string> alerts;
    if (flag(engine, "dirty"))
        alerts.push_back("engine: draft has uncommitted changes (dirty=true)");
    if (const auto missed = number(engine, "missed_periods"))
        alerts.push_back("engine: missed periods=" + std::to_string(missed));
    Table endpoints({"ID", "TYPE", "PLAN", "QUEUE", "LOSS", "DEVICE / BACKEND"}, {0});
    std::size_t planned_nodes = 0, paused_nodes = 0;
    for (const auto &entry : nodes_)
    {
        const auto &value = *entry.second;
        planned_nodes += flag(value, "in_plan");
        paused_nodes += flag(value, "paused");
        const auto &queue = field(value, "queue");
        const auto &device = field(value, "device_status");
        const auto &driver = backend(entry.first);
        if (!queue.is_object() && !device.is_object() && driver.is_null())
            continue;
        const auto id = std::to_string(entry.first);
        const auto type = text(value, "type");
        const auto state = text(device, "state");
        const bool unavailable = state == "waiting" || state == "failed";
        const auto lost = loss(queue);
        if (unavailable || lost != "-")
        {
            auto alert = '#' + id + ' ' + type;
            if (unavailable)
            {
                alert += " device " + state + " (" + text(device, "error") + ')';
                if (field(device, "device").is_string())
                    alert += " dev=" + text(device, "device");
            }
            if (lost != "-")
                alert += " queue loss " + lost;
            alerts.push_back(std::move(alert));
        }
        endpoints.rows.push_back({id, type, node_state(value), queue_bar(field(queue, "frames"), number(queue, "capacity")),
                                  lost, device_summary(device, driver)});
    }
    for (const auto &driver : doc_["backends"])
        if (field(driver, "error").is_string() && field(driver, "error") != "OK")
        {
            const auto id = number(driver, "node");
            alerts.push_back((id ? '#' + std::to_string(id) + ' ' : "detached ") + text(driver, "type") +
                             " backend error " + text(driver, "error"));
        }
    out << "Graph   nodes=" << nodes_.size() << " (" << planned_nodes << " in plan, " << paused_nodes
        << " paused)  connections=" << connections.size() << " ("
        << std::count_if(connections.begin(), connections.end(), [](const Json &route) { return flag(route, "in_plan"); })
        << " in plan)  backends=" << doc_["backends"].size() << '\n';
    if (!alerts.empty())
    {
        out << "\nAlerts (" << alerts.size() << ")\n";
        for (const auto &alert : alerts)
            out << "  [!] " << alert << '\n';
    }
    out << "\nEndpoints & Devices\n";
    if (endpoints.rows.size() == 1)
        out << "  (none)\n";
    else
        endpoints.render(out, "  ");
    for (const auto &entry : nodes_)
        if (field(*entry.second, "type") == "Player")
            render_player(out, entry.first, *entry.second, false);
}

static std::string port_summary(const Json &value)
{
    const auto &inputs = field(value, "inputs");
    const auto &outputs = field(value, "outputs");
    const auto &input = item(inputs, 0);
    const auto &output = item(outputs, 0);
    const auto from = spec(input);
    const auto to = spec(output);
    if (field(value, "type") == "Convert")
        return from + " -> " + to;
    auto result = std::to_string(count(inputs)) + "in -> " + std::to_string(count(outputs)) + "out";
    if (from != "-" && to != "-" && from != to && field(value, "type") == "Matrix")
        result += " (" + std::to_string(number(input, "channels")) + "ch -> " +
                  std::to_string(number(output, "channels")) + "ch " + rate_name(number(output, "rate")) + ')';
    else if (from != "-" || to != "-")
        result += " (" + (from == "-" ? to : to == "-" || from == to ? from : from + " -> " + to) + ')';
    return result;
}

static std::string node_summary(const Json &value, const Json &backend)
{
    const auto type = text(value, "type");
    if (type == "Mixer")
        return mixer_summary(field(value, "slots"));
    if (type == "Matrix")
        return "gain=" + decimal(value, "gain", 2);
    if (type == "Convert")
    {
        const auto &input = item(field(value, "inputs"), 0);
        const auto &output = item(field(value, "outputs"), 0);
        const bool rate = field(input, "rate") != field(output, "rate");
        const bool format = field(input, "format") != field(output, "format");
        return rate ? (format ? "rate+fmt" : "rate") : (format ? "fmt" : "-");
    }
    if (type == "Player")
    {
        const auto &status = field(value, "player_status");
        const auto &voices = field(status, "voices");
        auto result = std::string(flag(status, "online") ? "online" : "offline") + " | gain=" +
                      decimal(status, "gain", 2) + " | voices:" + std::to_string(active_voices(voices)) + '/' +
                      std::to_string(count(field(field(value, "player"), "slots")));
        if (voices.is_array())
            for (const auto &voice : voices)
                if (active_voice(voice) && field(voice, "file").is_string())
                {
                    result += " (" + text(voice, "file") + ')';
                    break;
                }
        return result;
    }
    const auto &queue = field(value, "queue");
    const auto &device = field(value, "device_status");
    const auto description = device_summary(device, backend);
    if (!queue.is_object())
        return description;
    const auto &frames = field(queue, "frames");
    const auto capacity = number(queue, "capacity");
    const auto percent = queue_percent(frames, capacity);
    auto result = "q:" + (frames.is_number_unsigned() ? std::to_string(number(frames)) : "-") + '/' +
                  std::to_string(capacity) + " (" + (percent < 0 ? "-" : std::to_string(percent)) + "%)";
    const auto lost = loss(queue);
    if (lost != "-")
        result += ' ' + lost;
    if (description != "-")
        result += " | " + description;
    return result;
}

void DiagView::render_nodes(std::ostream &out, const std::string &type_filter) const
{
    Table table({"ID", "TYPE", "STATE", "PORTS", "SUMMARY"}, {0});
    const auto filter = lower(type_filter);
    for (const auto &entry : nodes_)
    {
        const auto &value = *entry.second;
        const auto &type_value = field(value, "type");
        if (!filter.empty() && (!type_value.is_string() || lower(type_value.get_ref<const std::string &>()) != filter))
            continue;
        table.rows.push_back({std::to_string(entry.first), text(value, "type"), node_state(value),
                              port_summary(value), node_summary(value, backend(entry.first))});
    }
    table.render(out);
    if (table.rows.size() == 1)
        out << "No matching nodes.\n";
}

void DiagView::render_player(std::ostream &out, std::uint64_t id, const Json &value, bool detailed) const
{
    const auto &player = field(value, "player");
    const auto &status = field(value, "player_status");
    const auto &slots = field(player, "slots");
    const auto &voices = field(status, "voices");
    const auto total = std::max(count(slots), count(voices));
    const auto active = active_voices(voices);
    const auto capacity = number(player, "capacity");
    const auto online = flag(status, "online");
    const auto gain = decimal(status, "gain", 2);
    if (detailed)
    {
        out << "\nPlayer State\n  online=" << boolean(online) << "  default_gain=" << gain
            << "  slot_capacity=" << capacity << "f\n\nVoices (" << total << " slots, " << active << " active)\n";
    }
    else if (active)
        out << "\nActive Player Voices (#" << id << " Player, gain=" << gain << ", " << active << '/' << total << " active)\n";
    else
    {
        out << "\nPlayer (#" << id << "): " << (online ? "online" : "offline") << ", gain=" << gain
            << ", 0/" << total << " active\n";
        return;
    }

    Table table(detailed ? std::initializer_list<std::string>{"SLOT", "PHASE", "GATE", "PRIO", "GAIN", "QUEUE", "FILE"} :
                           std::initializer_list<std::string>{"SLOT", "PHASE", "PRIO", "GAIN", "QUEUE", "FILE"},
                detailed ? std::initializer_list<std::size_t>{0, 4} : std::initializer_list<std::size_t>{0, 3});
    for (std::size_t i = 0; i < total; ++i)
    {
        const auto &slot = item(slots, i);
        const auto &voice = item(voices, i);
        const bool running = active_voice(voice);
        if ((!detailed || total > 8) && !running)
            continue;
        std::vector<std::string> row{std::to_string(i), text(voice, "phase", "idle")};
        if (detailed)
            row.emplace_back(flag(slot, "online") ? "online" : "offline");
        row.emplace_back(running ? (flag(voice, "high") || flag(slot, "high") ? "HIGH" : "normal") : "-");
        row.push_back(decimal(voice, "gain", 2));
        row.push_back(queue_bar(field(slot, "frames"), capacity, detailed));
        row.push_back(text(voice, "file"));
        table.rows.push_back(std::move(row));
    }
    table.render(out, "  ");
    if (detailed && total > 8 && total > active)
        out << "  " << total - active << " idle slots omitted\n";
}

std::string DiagView::endpoint(const Json &address) const
{
    const auto id = number(address[0]);
    return '#' + std::to_string(id) + ':' + std::to_string(number(address[1])) + ' ' + text(node(id), "type", "(removed)");
}

void DiagView::render_ports(std::ostream &out, const Json &value, const PortRoutes &routes, bool input) const
{
    const auto &ports = field(value, input ? "inputs" : "outputs");
    if (count(ports) == 0)
        return;
    const auto type = text(value, "type");
    out << (input ? "Inputs (" : "Outputs (") << ports.size() << ")\n";
    for (std::size_t i = 0; i < ports.size(); ++i)
    {
        out << "  " << (input ? "in[" : "out[") << i << "] " << spec(ports[i]);
        const auto peers = routes.equal_range(i);
        if (peers.first == peers.second)
            out << "  (unconnected)";
        for (auto peer = peers.first; peer != peers.second; ++peer)
            out << (input ? "  <- " : "  -> ") << endpoint(*peer->second);
        if (type == "Mixer" && input)
        {
            const auto tags = mixer_tags(item(field(value, "slots"), i), true);
            if (!tags.empty())
                out << "  " << tags;
        }
        if (type == "Player" && !input)
            out << (i == 0 ? "  (normal)" : "  (high priority)");
        out << '\n';
    }
}

bool DiagView::render_node(std::ostream &out, std::uint64_t id) const
{
    const auto &value = node(id);
    if (value.is_null())
        return false;
    const auto type = text(value, "type");
    out << "Node #" << id << "  " << type << "  [" << node_state(value) << "]  (in_plan="
        << boolean(flag(value, "in_plan")) << ", paused=" << boolean(flag(value, "paused")) << ")\n"
        << std::string(72, '-') << '\n';
    PortRoutes inputs, outputs;
    for (const auto &route : doc_["connections"])
    {
        const auto &from = route["from"];
        const auto &to = route["to"];
        if (number(to[0]) == id)
            inputs.emplace(number(to[1]), &from);
        if (number(from[0]) == id)
            outputs.emplace(number(from[1]), &to);
    }
    render_ports(out, value, inputs, true);
    render_ports(out, value, outputs, false);
    if (type == "Player")
        render_player(out, id, value, true);
    else if (type == "Matrix" || type == "Mixer" || type == "Convert")
        out << '\n' << type << " State\n  " << node_summary(value, null_value) << '\n';
    const auto &queue = field(value, "queue");
    if (queue.is_object())
    {
        out << "\nQueue\n  " << queue_bar(field(queue, "frames"), number(queue, "capacity"), true)
            << "  bound=" << boolean(flag(queue, "bound")) << "  online=" << boolean(flag(queue, "online"))
            << "  steady=" << boolean(flag(queue, "steady"));
        for (const auto *key : {"underrun", "overflow"})
            if (field(queue, key).is_number_unsigned())
                out << "  " << key << '=' << number(queue, key) << 'f';
        out << '\n';
    }
    const auto &device = field(value, "device_status");
    if (device.is_object())
        out << "\nDevice Status\n  state=" << text(device, "state") << "  error=" << text(device, "error")
            << "  device=" << text(device, "device") << '\n';
    const auto &driver = backend(id);
    if (driver.is_object())
        out << "\nBackend\n  " << text(driver, "type") << "  " << text(driver, "state") << "  "
            << backend_mode(driver) << "  " << spec(field(driver, "device")) << "  max_frames="
            << number(driver, "max_frames") << "  flags=" << backend_flags(driver) << "  "
            << backend_detail(driver) << "  error=" << text(driver, "error") << " ("
            << text(driver, "error_message") << ")\n";
    return true;
}

void DiagView::render_backends(std::ostream &out) const
{
    Table table({"NODE", "TYPE", "STATE", "MODE", "DEVICE SPEC", "MAXF", "FLAGS", "DETAIL", "ERROR"}, {0, 5});
    const auto add = [&](std::string id, const Json &driver, bool detached) {
        auto detail = backend_detail(driver);
        if (detached)
            detail = detail == "-" ? "(det.)" : detail + " (det.)";
        table.rows.push_back({std::move(id), text(driver, "type"), text(driver, "state"), backend_mode(driver),
                              spec(field(driver, "device")), std::to_string(number(driver, "max_frames")),
                              backend_flags(driver), std::move(detail), text(driver, "error")});
    };
    for (const auto &entry : backends_)
        add('#' + std::to_string(entry.first), *entry.second, false);
    for (const auto &driver : doc_["backends"])
        if (!number(driver, "node"))
            add("-", driver, true);
    table.render(out);
}

void DiagView::render_graph(std::ostream &out) const
{
    const auto &engine = doc_["engine"];
    const auto &plan = doc_["plan_order"];
    const auto &connections = doc_["connections"];
    out << "Plan Order (plan=#" << number(engine, "plan") << ", " << plan.size() << " nodes)\n  ";
    if (plan.empty())
        out << "(empty)";
    std::vector<std::uint64_t> pending_removed;
    for (std::size_t i = 0; i < plan.size(); ++i)
    {
        const auto id = number(plan[i]);
        const auto &value = node(id);
        if (value.is_null())
            pending_removed.push_back(id);
        if (i)
            out << " -> ";
        out << '#' << id << ' ' << text(value, "type", "(removed)");
    }
    out << '\n';
    if (!pending_removed.empty())
    {
        out << "  Pending remove (in plan until commit):";
        for (const auto id : pending_removed)
            out << " #" << id;
        out << '\n';
    }
    Table table({"CONN", "FROM", "TO", "SPEC", "PLAN", "NOTE"}, {0});
    std::set<std::uint64_t> connected;
    std::size_t planned_connections = 0;
    for (const auto &route : connections)
    {
        const auto &from = route["from"];
        const auto &to = route["to"];
        const auto &source = node(number(from[0]));
        const auto &target = node(number(to[0]));
        if (!flag(source, "in_plan"))
            connected.insert(number(from[0]));
        if (!flag(target, "in_plan"))
            connected.insert(number(to[0]));
        auto port = spec(item(field(source, "outputs"), number(from[1])));
        if (port == "-")
            port = spec(item(field(target, "inputs"), number(to[1])));
        auto note = field(target, "type") == "Mixer" ? mixer_tags(item(field(target, "slots"), number(to[1]))) : "";
        if (flag(source, "paused"))
            note += (note.empty() ? "" : " ") + std::string("from ") + node_state(source);
        if (flag(target, "paused"))
            note += (note.empty() ? "" : " ") + std::string("to ") + node_state(target);
        const bool in_plan = flag(route, "in_plan");
        planned_connections += in_plan;
        table.rows.push_back({std::to_string(number(route, "id")), endpoint(from), endpoint(to), std::move(port),
                              in_plan ? "yes" : "no", note.empty() ? "-" : note});
    }
    out << "\nConnections (" << connections.size() << " total, " << planned_connections << " in plan)\n";
    table.render(out, "  ");
    const auto off_plan = std::count_if(nodes_.begin(), nodes_.end(),
        [](const auto &entry) { return !flag(*entry.second, "in_plan"); });
    if (off_plan == 0)
        return;
    out << "\nOff-Plan Nodes (" << off_plan << ")\n";
    for (const auto &entry : nodes_)
    {
        const auto &value = *entry.second;
        const auto id = entry.first;
        if (!flag(value, "in_plan"))
            out << "  #" << id << "  " << text(value, "type") << "  " << node_state(value) << "  "
                << (connected.count(id) ? port_summary(value) : "(unconnected)") << '\n';
    }
}

} // namespace aereborn
