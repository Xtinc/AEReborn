#include "diag_format.h"
#include "diag_view.h"
#include <iomanip>
#include <locale>
#include <sstream>
#include <utility>

namespace aereborn
{

struct MixerFlag
{
    const char *key;
    const char *tag;
    const char *summary;
    bool port_mute = false;

    bool enabled(const Json &slot, bool muted) const
    {
        return (port_mute && muted) || flag(slot, key);
    }
};

static constexpr MixerFlag mixer_flags[] = {
    {"high", "HIGH", "high"}, {"muted", "MUTE", "mute", true}, {"suppressed", "SUPP", "supp"}
};

StyledText mixer_tags(const Json &slot, bool bracketed, bool muted)
{
    StyledText result;
    for (const auto &entry : mixer_flags)
    {
        if (entry.enabled(slot, muted))
            append(result, bracketed ? styled_badge(entry.tag, Style::Warn) : StyledText(entry.tag, Style::Warn),
                   bracketed ? " " : ", ");
    }
    return result;
}

static std::string port_mute_summary(const Json &ports, const char *label)
{
    std::string indexes;
    for (std::size_t i = 0; i < ports.size(); ++i)
        if (flag(ports[i], "muted"))
            append(indexes, std::to_string(i), ",");
    return indexes.empty() ? std::string{} : std::string(label) + ":[" + indexes + ']';
}

static std::string mixer_summary(const Json &value, std::size_t connected)
{
    const auto &inputs = field(value, "inputs");
    const auto &slots = field(value, "slots");
    const auto count_ports = std::max(count(inputs), count(slots));
    auto result = std::to_string(connected) + '/' + std::to_string(count(inputs)) + " I";
    for (const auto &entry : mixer_flags)
    {
        std::string indexes;
        for (std::size_t i = 0; i < count_ports; ++i)
            if (entry.enabled(item(slots, i), flag(item(inputs, i), "muted")))
                append(indexes, std::to_string(i), ",");
        if (!indexes.empty())
            result += ' ' + std::string(entry.summary) + ":[" + indexes + ']';
    }
    return result;
}

static bool reserved_node_key(const std::string &key)
{
    for (const auto *reserved : {"id", "type", "name", "in_plan", "paused", "inputs", "outputs", "summary", "alerts"})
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

std::string format_node_alerts(const Json &node, bool bracketed)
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
    const auto wrap_width = std::min<std::size_t>(88, ui.width());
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
                ui.wrapped("  " + diagnostic_fields(node, true, node.size()), 2, wrap_width);
                wrote_state = true;
            }
            continue;
        }

        ui.section(diagnostic_heading(it.key()));
        if (it->is_object())
        {
            const auto fields = diagnostic_fields(*it, false, it->size());
            ui.wrapped(fields.empty() ? "  -" : "  " + fields, 2, wrap_width);
        }
        else if (!render_object_array(ui, *it))
            ui.wrapped("  " + diagnostic_value(*it), 2, wrap_width);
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
    const bool mixer = view == NodeView::Mixer && summary.empty();
    if (view == NodeView::Generic || view == NodeView::Matrix || view == NodeView::Meter)
        append(summary, StyledText(format_node_alerts(value, true), Style::Error), "  ");
    else if (mixer)
        summary = mixer_summary(value, connected_inputs);
    else if (summary.empty())
    {
        const auto &tx = field(value, "net_tx");
        const auto &rx = field(value, "net_rx");
        if (view == NodeView::Player)
            summary = player_summary(value);
        else if (tx.is_object())
            summary = tx_node_summary(tx, field(value, "queue"));
        else if (rx.is_object())
            summary = rx_node_summary(rx);
        else
            summary = endpoint_summary(value, driver);
    }

    // Mixer slot summaries already include input mute flags.
    if (!mixer)
        append(summary, StyledText(port_mute_summary(array_field(value, "inputs"), "imute"), Style::Warn), "  ");
    append(summary, StyledText(port_mute_summary(array_field(value, "outputs"), "omute"), Style::Warn), "  ");
    return summary.empty() ? "-" : summary;
}

Table make_meters_table()
{
    return Table({{"ID", Table::Numeric}, "STATE", {"SOURCE", Table::WrapFirst}, {"LEVEL", Table::Fixed},
                  {"PEAK", Table::Numeric}, {"RMS", Table::Numeric}, {"HOLD", Table::Numeric}, "ALERTS"});
}

void render_meter_table(UiWriter &ui, const Table &table)
{
    ui.section("Meters", section_count(table.size()));
    table.render(ui, 2);
}

static StyledText styled_meter_dbfs(const Json &value, const char *unit = "dB")
{
    const auto db = value.is_number() ? value.get<double>() : -60.0;
    const auto style = db >= -1.0 ? Style::Error : db >= -6.0 ? Style::Warn : Style::Plain;
    return StyledText(fmt_dbfs(value, unit), style);
}

void DiagView::append_meter(Table &table, const Glyphs &glyphs, std::uint64_t id, const Json &value) const
{
    const auto &inputs = snapshot_.routes(id).inputs;
    const auto source = inputs.empty() ? std::string{} : endpoint((*inputs.begin()->second)["from"]);
    const auto &meter = field(value, "meter");
    const bool has_meter = meter.is_object();
    const bool active = has_meter && flag(meter, "active");
    const auto alerts = format_node_alerts(value, false);

    StyledText peak_col = StyledText("-", Style::Dim);
    StyledText rms_col = StyledText("-", Style::Dim);
    StyledText hold_col = StyledText("-", Style::Dim);
    if (has_meter)
    {
        if (active)
        {
            peak_col = styled_meter_dbfs(field(meter, "peak_dbfs"));
            rms_col = fmt_dbfs(field(meter, "rms_dbfs"));
        }
        else
            peak_col = StyledText("inactive", Style::Dim);
        const auto &hold_db = field(meter, "hold_dbfs");
        if (active || hold_db.is_number())
            hold_col = styled_meter_dbfs(hold_db);
    }
    table.add_row({std::to_string(id), styled_node_state(value), source.empty() ? "-" : source,
                   styled_meter_bar(glyphs, meter), std::move(peak_col), std::move(rms_col), std::move(hold_col),
                   alerts.empty() ? StyledText("-", Style::Dim) : StyledText(alerts, Style::Error)});
}

void DiagView::render_nodes(UiWriter &ui, const std::string &type_filter) const
{
    const auto filter = lower(type_filter);
    const bool status_filter = filter == "in-plan" || filter == "inplan" || filter == "off-plan" ||
                               filter == "offplan" || filter == "paused" || filter == "alerts" || filter == "alert";
    bool exact_type = false;
    if (!filter.empty() && filter != "net" && !status_filter)
    {
        for (const auto &entry : snapshot_.nodes)
        {
            if (lower(text(*entry.second, "type")) == filter)
            {
                exact_type = true;
                break;
            }
        }
    }
    struct MatchedNode
    {
        std::uint64_t id;
        const Json *node;
        const Json *driver;
    };
    std::vector<MatchedNode> matched;
    for (const auto &entry : snapshot_.nodes)
    {
        const auto &value = *entry.second;
        const auto type = text(value, "type");
        const auto &driver = snapshot_.backend(entry.first);
        if (!filter.empty())
        {
            bool match = false;
            if (filter == "net")
                match = type == "NetTx" || type == "NetRx";
            else if (filter == "in-plan" || filter == "inplan")
                match = flag(value, "in_plan");
            else if (filter == "off-plan" || filter == "offplan")
                match = !flag(value, "in_plan");
            else if (filter == "paused")
                match = flag(value, "paused");
            else if (filter == "alerts" || filter == "alert")
                match = node_has_alert(value, driver);
            else
            {
                const auto lowered = lower(type);
                match = exact_type ? lowered == filter : lowered.compare(0, filter.size(), filter) == 0;
            }
            if (!match)
                continue;
        }
        matched.push_back({entry.first, &value, &driver});
    }
    if (matched.empty())
    {
        ui.line(StyledText("No matching nodes.", Style::Dim));
        return;
    }
    const bool has_names = std::any_of(matched.begin(), matched.end(),
        [](const MatchedNode &entry) { return !text(*entry.node, "name", "").empty(); });
    auto table = has_names
        ? Table({{"ID", Table::Numeric}, "TYPE", {"NAME", Table::WrapFirst}, "STATE", "IO", "SPEC", "SUMMARY"})
        : Table({{"ID", Table::Numeric}, "TYPE", "STATE", "IO", "SPEC", "SUMMARY"});
    for (const auto &entry : matched)
    {
        const auto &value = *entry.node;
        const auto &driver = *entry.driver;
        const auto io = std::to_string(count(field(value, "inputs"))) + "->" +
                        std::to_string(count(field(value, "outputs")));
        Table::Row row;
        row.reserve(has_names ? 7 : 6);
        row.push_back(std::to_string(entry.id));
        row.push_back(text(value, "type"));
        if (has_names)
        {
            const auto name = text(value, "name", "");
            row.push_back(name.empty() ? "-" : name);
        }
        row.push_back(styled_node_state(value));
        row.push_back(io);
        row.push_back(node_spec(value, false));
        row.push_back(node_summary(value, driver, snapshot_.routes(entry.id).inputs.size()));
        table.add_row(std::move(row));
    }
    table.render(ui);
}

void DiagView::render_meters(UiWriter &ui) const
{
    auto table = make_meters_table();
    for (const auto &entry : snapshot_.nodes)
    {
        const auto &value = *entry.second;
        if (node_view(field(value, "type")) != NodeView::Meter)
            continue;
        append_meter(table, ui.glyphs(), entry.first, value);
    }
    if (table.size() == 0)
    {
        ui.line(StyledText("No meters attached. Use meter <id>[:port] to attach one.", Style::Dim));
        return;
    }
    render_meter_table(ui, table);
}

static void render_node_header(UiWriter &ui, std::uint64_t id, const Json &value, NodeView view)
{
    const auto type = node_label(value);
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
    const auto alerts = format_node_alerts(value, false);
    if (!alerts.empty())
        ui.wrapped("  " + styled_badge("!", Style::Error) + " " + alerts, 6);
}

std::string DiagView::endpoint(const Json &address) const
{
    const auto id = number(address[0]);
    return '#' + std::to_string(id) + ':' + std::to_string(number(address[1])) + ' ' + node_label(snapshot_.node(id));
}

bool priority_outputs(const std::string &type)
{
    return type == "Player" || type == "NetRx";
}

void DiagView::render_node_routing(UiWriter &ui, std::uint64_t id, const Json &value) const
{
    const auto &links = snapshot_.routes(id);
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
                tags = mixer_tags(item(slots, i), true, flag(ports[i], "muted"));
            else
            {
                if (!input && priority_outputs(type))
                    tags = i == 0 ? "(normal)" : "(high)";
                if (flag(ports[i], "muted"))
                    append(tags, styled_badge("MUTE", Style::Warn), " ");
            }
            if (peers.first == peers.second)
            {
                auto end = i + 1;
                if (mixer && input && tags.empty())
                    while (end < ports.size() && port_routes.find(end) == port_routes.end() &&
                           mixer_tags(item(slots, end), true, flag(ports[end], "muted")).empty())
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
                 "FILE"});
    append_voice_rows(table, player, ui.glyphs());
    const auto capacity = player.capacity ? ", cap=" + std::to_string(player.capacity) + "f" : "";
    ui.section("Voices", '(' + std::to_string(table.size()) + '/' + std::to_string(player.total) +
        " active" + capacity + ')');
    table.render(ui, 2, true, "(idle)");
}

static void render_endpoint_node(UiWriter &ui, const Json &value, const Json &driver)
{
    const auto &queue = field(value, "queue");
    const auto &device = field(value, "device_status");
    if (queue.is_object())
    {
        ui.section("Queue");
        auto line = "  " + styled_queue_bar(ui.glyphs(), queue, QueueLabel::WithCapacity);
        if (const auto lost = number(queue, "underrun"))
            line += styled_error_count("  underrun=", lost, "f");
        if (const auto lost = number(queue, "overflow"))
            line += styled_error_count("  ovf=", lost, "f");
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
    Table details(2);
    const auto detail = [&](const char *label, const StyledText &content) {
        details.add_row({StyledText(label, Style::Dim), content});
    };
    auto name = driver.is_object() ? StyledText(text(driver, "type")) : StyledText("(no backend)", Style::Dim);
    const auto state_s = state_style(state);
    name += " " + (state_s == Style::Ok ? StyledText(state, state_s) : styled_badge(state, state_s));
    if (driver.is_object())
        name += "  " + std::string(backend_mode(driver));
    detail("Driver", name);

    if (has_error(device) && distinct_backend_error(device, driver))
        detail("Dev err", styled_error(device));
    if (has_error(driver))
    {
        auto error = styled_badge(text(driver, "error"), alert_error(driver) ? Style::Error : Style::Dim);
        const auto message = text(driver, "error_message", "");
        if (!message.empty())
            error += "  " + quote_terminal(message);
        detail("Error", error);
    }
    const auto native = hresult(driver);
    if (!native.empty())
        detail("Native", "op=" + text(driver, "operation") + "  hresult=" + native);

    const auto file = text(driver, "file", "");
    const auto actual = text(device, "device", "");
    const auto label = text(value, "name", "");
    if (!file.empty() && file != label)
        detail("File", quote_terminal(file));
    if (!actual.empty() && actual != label)
        detail("Device", quote_terminal(actual));
    if (driver.is_object())
    {
        auto format = fmt_spec(field(driver, "device"));
        if (const auto frames = number(driver, "max_frames"))
            format += "  max=" + std::to_string(frames) + "f";
        format += backend_features(driver, true);
        detail("Format", format);
        const auto &drift = backend_drift(driver);
        if (drift.is_number())
            detail("Drift", StyledText(fmt_drift(drift),
                hardware_drift_alert(drift, fmt_backend_family(text(driver, "type"))) ? Style::Warn : Style::Plain));
        if (const auto recoveries = number(driver, "recoveries"))
            detail("Recoveries", StyledText(std::to_string(recoveries), Style::Warn));
    }
    details.render(ui, 2);
}

static void render_meter_node(UiWriter &ui, const Json &value)
{
    const auto &meter = field(value, "meter");
    if (!meter.is_object())
        return;
    const bool active = flag(meter, "active");
    ui.section("Level");
    auto bar_line = "  " + styled_meter_bar(ui.glyphs(), meter, 24);
    if (active)
    {
        bar_line += "  peak=" + styled_meter_dbfs(field(meter, "peak_dbfs"), "dB");
        bar_line += "  rms=" + fmt_dbfs(field(meter, "rms_dbfs"), "dB");
        bar_line += "  hold=" + styled_meter_dbfs(field(meter, "hold_dbfs"), "dB");
    }
    else
    {
        bar_line += "  " + StyledText("inactive", Style::Dim);
        const auto &hold_db = field(meter, "hold_dbfs");
        if (hold_db.is_number())
            bar_line += "  hold=" + fmt_dbfs(hold_db, "dB");
    }
    ui.wrapped(bar_line, 2);

    Table details(2);
    const auto detail = [&](const char *label, const StyledText &content) {
        details.add_row({StyledText(label, Style::Dim), content});
    };
    detail("Status", active ? StyledText("active", Style::Ok) : StyledText("inactive", Style::Dim));
    std::string linear;
    if (field(meter, "peak").is_number())
        append(linear, "peak=" + decimal(meter, "peak", 4), "  ");
    if (field(meter, "rms").is_number())
        append(linear, "rms=" + decimal(meter, "rms", 4), "  ");
    if (field(meter, "hold").is_number())
        append(linear, "hold=" + decimal(meter, "hold", 4), "  ");
    if (!linear.empty())
        detail("Linear", linear);
    const auto clips = number(meter, "clip_samples");
    const auto nonfinite = number(meter, "nonfinite_samples");
    if (clips || nonfinite)
    {
        StyledText anomalies;
        if (clips)
            append(anomalies, styled_error_count("clip=", clips), "  ");
        if (nonfinite)
            append(anomalies, styled_error_count("nonfinite=", nonfinite), "  ");
        detail("Anomalies", anomalies);
    }
    details.render(ui, 2);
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
    case NodeView::Meter:
        render_meter_node(ui, value);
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
    const auto &value = snapshot_.node(id);
    if (value.is_null())
        return false;
    const auto view = node_view(field(value, "type"));
    render_node_header(ui, id, value, view);
    render_node_routing(ui, id, value);
    render_node_runtime(ui, value, view, view == NodeView::Endpoint ? snapshot_.backend(id) : null_value);
    return true;
}

} // namespace aereborn
