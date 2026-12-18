#include "diag_format.h"
#include "diag_view.h"
#include <algorithm>
#include <set>
#include <utility>

namespace aereborn
{

static StyledText styled_engine_state(UiMode mode, std::string state)
{
    for (auto &ch : state)
        if (ch >= 'a' && ch <= 'z')
            ch = static_cast<char>(ch - ('a' - 'A'));
    const auto style = state_style(state);
    if (style == Style::Warn || style == Style::Error)
        return styled_badge(state, style);
    return StyledText(mode == UiMode::Rich ? u8"\u25cf " + state : state, style);
}

void DiagView::render_summary(UiWriter &ui) const
{
    const auto &engine = snapshot_.doc["engine"];
    const auto period = number(engine, "period_ms");
    const auto tick = number(engine, "tick");
    const auto cost = number(engine, "tick_us");
    auto line = StyledText("Engine  ", Style::Bold) + styled_engine_state(ui.mode(), text(engine, "state")) +
        "  " + std::to_string(period) + "ms  plan=#" + std::to_string(number(engine, "plan")) +
        "  up " + fmt_duration(tick / 1000 * period + tick % 1000 * period / 1000) +
        "  cost=" + std::to_string(cost) + "us";
    if (period)
    {
        const double pct = static_cast<double>(cost) / (10.0 * period);
        const Style cost_style = pct >= 100.0 ? Style::Error : pct >= 80.0 ? Style::Warn : Style::Plain;
        line += " " + StyledText("(" + fixed(pct, 1) + "%)", cost_style);
    }
    if (const auto missed = number(engine, "missed_periods"))
        line += "  " + styled_badge("MISSED=" + fmt_count(missed), Style::Error);
    if (flag(engine, "dirty"))
        line += "  " + styled_badge("DIRTY", Style::Warn);
    ui.wrapped(line, 8);
}

static std::string endpoint_alert(const Json &value, const Json &driver)
{
    const auto &device = field(value, "device_status");
    auto alert = unavailable_device_state(device);
    if (alert_error(device))
        append(alert, '(' + text(device, "error") + ')', " ");
    if (alert_error(driver) && distinct_backend_error(device, driver))
        append(alert, "backend_err=" + backend_error(driver), "  ");
    append(alert, fmt_xruns(value), "  ");
    const auto &drift = backend_drift(driver);
    if (drift.is_number() && hardware_drift_alert(drift, fmt_backend_family(text(driver, "type"))))
        append(alert, "drift=" + fmt_drift(drift), "  ");
    return alert;
}

bool node_has_alert(const Json &value, const Json &driver)
{
    if (!format_node_alerts(value, false).empty())
        return true;
    if (field(value, "net_tx").is_object() || field(value, "net_rx").is_object())
        return network_node_has_alert(value);
    const auto view = node_view(field(value, "type"));
    return view != NodeView::Player && view != NodeView::Meter && !endpoint_alert(value, driver).empty();
}

static void append_endpoint_status(Table &endpoints, const Glyphs &glyphs, const std::string &id,
                                   const Json &value, const Json &driver, std::string target, bool has_names)
{
    const auto &queue = field(value, "queue");
    const auto &device = field(value, "device_status");
    const auto unavailable = unavailable_device_state(device);
    auto family = endpoint_backend(driver, unavailable, false);
    const auto &drift = backend_drift(driver);
    const auto drift_info = fmt_drift(drift, "");
    const bool drifting = hardware_drift_alert(drift, family);
    StyledText info(drift_info, drifting ? Style::Warn : Style::Plain);
    if (field(driver, "state").is_string() && field(driver, "state") != "Running")
    {
        const auto state = text(driver, "state");
        append(info, styled_badge(state, state_style(state)), " ");
    }
    Table::Row row;
    row.reserve(has_names ? 8 : 7);
    row.push_back(id);
    row.push_back(text(value, "type"));
    if (has_names)
    {
        const auto name = text(value, "name", "");
        row.push_back(name.empty() ? "-" : name);
    }
    row.push_back(styled_node_state(value));
    row.push_back(styled_queue_bar(glyphs, queue));
    row.push_back(StyledText(std::move(family), state_style(unavailable)));
    row.push_back(target.empty() ? "-" : std::move(target));
    row.push_back(info.empty() ? "-" : info);
    endpoints.add_row(std::move(row));
}

void DiagView::render_status(UiWriter &ui, bool detailed) const
{
    render_summary(ui);
    NetworkView net;
    Table alerts(2);
    struct EndpointEntry
    {
        std::string id;
        const Json *node;
        const Json *driver;
        std::string target;
    };
    std::vector<EndpointEntry> endpoint_entries;
    Table players({{"NODE", Table::Numeric}, "PHASE", "PRIO", {"GAIN", Table::Numeric}, {"QUEUE", Table::Fixed},
                   {"FILE", Table::Fixed}});
    Table meters = make_meters_table();
    std::size_t planned_nodes = 0, paused_nodes = 0, player_slots = 0;
    bool has_players = false;
    for (const auto &entry : snapshot_.nodes)
    {
        const auto &value = *entry.second;
        planned_nodes += flag(value, "in_plan");
        paused_nodes += flag(value, "paused");
        const auto id = std::to_string(entry.first);
        const auto node_alerts = format_node_alerts(value, false);
        if (!node_alerts.empty())
            add_alert(alerts, '#' + id + ' ' + text(value, "type"), node_alerts);
        if (net.add(entry.first, value))
            continue;
        const auto view = node_view(field(value, "type"));
        if (view == NodeView::Player)
        {
            if (detailed)
            {
                has_players = true;
                const PlayerView player(value);
                player_slots += player.total;
                append_voice_rows(players, player, ui.glyphs(), '#' + id + ':');
            }
            continue;
        }
        if (view == NodeView::Meter)
        {
            if (detailed)
                append_meter(meters, ui.glyphs(), entry.first, value);
            continue;
        }

        const auto &driver = snapshot_.backend(entry.first);
        if (view != NodeView::Endpoint && !field(value, "queue").is_object() &&
            !field(value, "device_status").is_object() && driver.is_null())
            continue;
        auto alert = endpoint_alert(value, driver);
        auto target = detailed ? backend_target(value, driver) : std::string{};
        if (!alert.empty())
        {
            if (!target.empty())
                append(alert, (field(driver, "file").is_string() ? "file=" : "dev=") + quote_terminal(target), "  ");
            add_alert(alerts, '#' + id + ' ' + text(value, "type"), alert);
        }
        if (detailed)
            endpoint_entries.push_back({id, &value, &driver, std::move(target)});
    }
    for (const auto *driver : snapshot_.detached_backends)
    {
        const auto type = text(*driver, "type");
        const auto &drift = backend_drift(*driver);
        const bool drifting = hardware_drift_alert(drift, fmt_backend_family(type));
        const bool failed = alert_error(*driver);
        if (!drifting && !failed)
            continue;
        std::string alert;
        if (failed)
            alert = backend_error(*driver);
        if (drifting)
            append(alert, "drift=" + fmt_drift(drift), "  ");
        add_alert(alerts, type + " (detached)", alert);
    }

    append_network_alerts(alerts, net);
    if (const auto errors = number(snapshot_.doc["engine"], "journal_errors"))
        add_alert(alerts, "journal",
                  fmt_count(errors) + (errors == 1 ? " error recorded (run 'log err' to inspect)"
                                                        : " errors recorded (run 'log err' to inspect)"));
    if (!detailed)
    {
        if (alerts.size())
            ui.line(StyledText("Alerts  ", Style::Bold) +
                    styled_badge(std::to_string(alerts.size()) + " ACTIVE", Style::Error) +
                    "  Run status to inspect");
        return;
    }

    auto graph = StyledText("Graph   ", Style::Bold) + "nodes=" + std::to_string(planned_nodes) + "/" +
        std::to_string(snapshot_.nodes.size()) + "  conns=" + std::to_string(snapshot_.planned_connections) +
        "/" + std::to_string(snapshot_.doc["connections"].size());
    if (paused_nodes)
        graph += "  paused=" + std::to_string(paused_nodes);
    if (!snapshot_.doc["backends"].empty())
        graph += "  backends=" + std::to_string(snapshot_.backends.size()) + " bound";
    if (!snapshot_.detached_backends.empty())
        graph += ", " + std::to_string(snapshot_.detached_backends.size()) + " detached";
    ui.wrapped(graph, 8);

    render_alerts(ui, alerts);
    if (!endpoint_entries.empty())
    {
        const bool has_names = std::any_of(endpoint_entries.begin(), endpoint_entries.end(),
            [](const EndpointEntry &ep) { return !text(*ep.node, "name", "").empty(); });
        auto endpoints = has_names
            ? Table({{"ID", Table::Numeric}, "TYPE", {"NAME", Table::WrapFirst}, "STATE", {"QUEUE", Table::Fixed},
                     {"BACKEND", Table::Fixed}, {"TARGET", Table::Fixed}, "INFO"})
            : Table({{"ID", Table::Numeric}, "TYPE", "STATE", {"QUEUE", Table::Fixed},
                     {"BACKEND", Table::Fixed}, {"TARGET", Table::Fixed}, "INFO"});
        for (auto &ep : endpoint_entries)
            append_endpoint_status(endpoints, ui.glyphs(), ep.id, *ep.node, *ep.driver, std::move(ep.target), has_names);
        ui.section("Endpoints & Devices", section_count(endpoints.size()));
        endpoints.render(ui, 2);
    }
    if (has_players)
    {
        ui.section("Players", players.size() ? '(' + std::to_string(players.size()) + " active / " +
            std::to_string(player_slots) + (player_slots == 1 ? " slot)" : " slots)") : "");
        if (players.size())
            players.render(ui, 2);
        else
            ui.line(StyledText("  0 active / " + std::to_string(player_slots) + " slots", Style::Dim));
    }
    if (!net.empty())
        render_network_summary(ui, net);
    if (meters.size())
        render_meter_table(ui, meters);
}

static std::vector<StyledText> backend_columns(const Json &value, const Json &driver)
{
    auto target = backend_target(value, driver);
    std::vector<StyledText> row{text(driver, "type"), styled_state(text(driver, "state")), fmt_spec(field(driver, "device")),
                                 field(driver, "max_frames").is_number() ? std::to_string(number(driver, "max_frames")) : "-",
                                 backend_mode(driver) + backend_features(driver, false),
                                 target.empty() ? "-" : std::move(target)};
    if (!value.is_null())
        row.push_back(fmt_drift(backend_drift(driver)));
    row.push_back(styled_error(driver));
    return row;
}

void DiagView::render_backends(UiWriter &ui) const
{
    Table attached({{"ID", Table::Numeric}, {"TYPE", Table::Fixed}, "STATE", {"DEVICE SPEC", Table::WrapFirst},
                    {"MAXF", Table::Numeric}, {"FLAGS", Table::WrapFirst}, {"TARGET", Table::Fixed},
                    {"INFO", Table::Numeric}, "ERROR"});
    Table offline({{"ID", Table::Numeric}, "TYPE", "STATE", {"DEVICE", Table::Fixed}, "ERROR"});
    Table detached({{"TYPE", Table::Fixed}, "STATE", "DEVICE SPEC", {"MAXF", Table::Numeric},
                    {"FLAGS", Table::Fixed}, {"TARGET", Table::Fixed}, "ERROR"});
    for (const auto &entry : snapshot_.nodes)
    {
        const auto &value = *entry.second;
        const auto id = std::to_string(entry.first);
        const auto &driver = snapshot_.backend(entry.first);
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
    for (const auto *driver : snapshot_.detached_backends)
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

void DiagView::render_plan(UiWriter &ui) const
{
    const auto &engine = field(snapshot_.doc, "engine");
    const auto &plan = field(snapshot_.doc, "render_plan");
    ui.section("Render Plan", "#" + std::to_string(number(engine, "plan")));
    if (!plan.is_object())
    {
        ui.line("  No published plan");
        return;
    }
    if (flag(engine, "dirty"))
        ui.line(StyledText("  Draft changes pending. Showing the published plan.", Style::Warn));
    const auto &steps = array_field(plan, "steps");
    ui.line("  " + std::to_string(steps.size()) + " steps, " + std::to_string(number(engine, "period_ms")) +
            " ms period, compiled in " + fixed(number(plan, "compile_ns") / 1000.0, 2) + " us");
    ui.line("  " + std::to_string(number(plan, "buffers")) + " buffers, " +
            std::to_string(number(plan, "audio_bytes")) + " bytes including " +
            std::to_string(number(plan, "silence_bytes")) + " bytes of shared silence");
    const auto buffers = [](const Json &step, const char *key) {
        std::string labels;
        for (const auto &value : array_field(step, key))
        {
            const auto slot = number(value);
            append(labels, slot ? "B" + std::to_string(slot) : "silence", " ");
        }
        return labels.empty() ? "-" : labels;
    };
    Table table({{"STEP", Table::Numeric}, "NODE", "OPERATION", "INPUTS", "OUTPUTS"});
    for (std::size_t i = 0; i < steps.size(); ++i)
    {
        const auto &step = steps[i];
        table.add_row({std::to_string(i), "#" + std::to_string(number(step, "node")), text(step, "operation"),
                       buffers(step, "inputs"), buffers(step, "outputs")});
    }
    table.render(ui, 2, true, "(empty)");
    render_off_plan_nodes(ui);
}

void DiagView::render_plan_order(UiWriter &ui) const
{
    const auto &engine = snapshot_.doc["engine"];
    if (!snapshot_.doc.contains("render_plan"))
        return;
    const auto &plan = snapshot_.doc["render_plan"]["steps"];
    ui.section("Plan Order", "(plan=#" + std::to_string(number(engine, "plan")) + ", " +
        std::to_string(plan.size()) + " nodes)");
    StyledText line("  ");
    if (plan.empty())
        line += StyledText("(empty)", Style::Dim);
    std::string pending_removed;
    const auto plan_width = std::min<std::size_t>(90, ui.width());
    for (const auto &operation : plan)
    {
        const auto id = number(operation, "node");
        const auto &value = snapshot_.node(id);
        const auto label = '#' + std::to_string(id);
        const bool removed = value.is_null();
        if (removed)
            append(pending_removed, label, " ");
        auto step = StyledText(label, removed ? Style::Error : Style::Accent) + " " +
                    StyledText(node_label(value), removed ? Style::Error : Style::Plain);
        if (line.width() > 2)
        {
            if (line.width() + 4 + step.width() <= plan_width)
                line += StyledText(" -> ", Style::Dim);
            else
            {
                ui.line(line);
                line = StyledText("  ") + StyledText("-> ", Style::Dim);
            }
        }
        line += step;
    }
    ui.line(line);
    if (!pending_removed.empty())
        ui.wrapped(StyledText("  Pending remove (in plan until commit): ", Style::Warn) +
                       StyledText(pending_removed, Style::Error),
                   2);
}

void DiagView::render_connections(UiWriter &ui) const
{
    const auto &connections = snapshot_.doc["connections"];
    Table table({{"CONN", Table::Numeric}, "FROM", "TO", "SPEC", "PLAN", "NOTE"});
    for (const auto &route : connections)
    {
        const auto &from = route["from"];
        const auto &to = route["to"];
        const auto &source = snapshot_.node(number(from[0]));
        const auto &target = snapshot_.node(number(to[0]));
        const auto &from_port = item(field(source, "outputs"), number(from[1]));
        const auto &to_port = item(field(target, "inputs"), number(to[1]));
        auto port = fmt_spec(from_port, true);
        if (port == "-")
            port = fmt_spec(to_port, true);
        const auto &slot = field(target, "type") == "Mixer" ? item(field(target, "slots"), number(to[1])) : null_value;
        auto note = mixer_tags(slot, false, flag(from_port, "muted") || flag(to_port, "muted"));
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
                              in_plan ? StyledText("yes", Style::Ok) : StyledText("no", Style::Dim),
                              note.empty() ? "-" : note});
    }
    ui.section("Connections", '(' + std::to_string(connections.size()) + " total, " +
        std::to_string(snapshot_.planned_connections) + " in plan)");
    table.render(ui, 2);
}

void DiagView::render_off_plan_nodes(UiWriter &ui) const
{
    const auto off_plan = std::count_if(snapshot_.nodes.begin(), snapshot_.nodes.end(),
        [](const auto &entry) { return !flag(*entry.second, "in_plan"); });
    if (off_plan == 0)
        return;

    // Follow the draft graph from its sinks using the same reachability rule as the engine.
    std::set<std::uint64_t> reachable;
    std::vector<std::uint64_t> downstream;
    for (const auto &entry : snapshot_.nodes)
        if (!flag(*entry.second, "paused") && count(field(*entry.second, "outputs")) == 0)
        {
            reachable.insert(entry.first);
            downstream.push_back(entry.first);
        }
    while (!downstream.empty())
    {
        const auto id = downstream.back();
        downstream.pop_back();
        for (const auto &entry : snapshot_.routes(id).inputs)
        {
            const auto upstream = number((*entry.second)["from"][0]);
            const auto &source = snapshot_.node(upstream);
            if (!source.is_null() && !flag(source, "paused") && reachable.insert(upstream).second)
                downstream.push_back(upstream);
        }
    }

    ui.section("Off-Plan Nodes", section_count(off_plan));
    Table off_plan_nodes({Table::Numeric, Table::Text, Table::Text, Table::Text});
    for (const auto &entry : snapshot_.nodes)
    {
        const auto &value = *entry.second;
        const auto id = entry.first;
        if (flag(value, "in_plan"))
            continue;
        const auto &links = snapshot_.routes(id);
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
        off_plan_nodes.add_row({std::to_string(id), node_label(value), styled_node_state(value),
                                      StyledText(std::move(reason), Style::Dim)});
    }
    off_plan_nodes.render(ui, 2);
}

} // namespace aereborn
