#include "diag_format.h"
#include "diag_view.h"
#include <algorithm>
#include <utility>

namespace aereborn
{

static bool active_phase(const Json &phase)
{
    return phase == "priming" || phase == "playing" || phase == "draining";
}

static void add_count(std::string &line, const char *label, std::uint64_t count, const char *unit = "")
{
    if (count)
        append(line, label + std::to_string(count) + unit, "  ");
}

static std::string receive_drops(const Json &rx)
{
    std::string drops;
    add_count(drops, "Unsupported codec ", number(rx, "dropped_unsupported_codec"));
    add_count(drops, "Invalid packets ", number(rx, "dropped_invalid_packets"));
    add_count(drops, "Dropped sources ", number(rx, "dropped_sources"));
    return drops;
}

static std::string source_losses(const Json &source)
{
    std::string losses;
    add_count(losses, "Rebuffers ", number(source, "rebuffer_count"));
    add_count(losses, "Underrun ", number(source, "underrun_frames"), " frames");
    add_count(losses, "Overflow drops ", number(source, "overflow_drops"));
    return losses;
}

static std::string source_flags(const Json &source)
{
    const bool high = flag(source, "high");
    const bool muted = flag(source, "muted");
    if (high && muted)
        return " [HIGH, MUTE]";
    return high ? " [HIGH]" : muted ? " [MUTE]" : "";
}

std::string token_text(const Json &endpoint, const char *key)
{
    return "Token " + std::to_string(number(endpoint, key));
}

static std::string tx_packet_spec(const Json &tx, const char *separator)
{
    const auto codec = text(tx, "codec", "");
    const auto period = std::to_string(number(tx, "packet_period_ms")) + "ms";
    return codec.empty() ? period : codec + separator + period;
}

std::string tx_identity(const Json &tx, const char *spacing)
{
    return token_text(tx, "send_token") + spacing + tx_packet_spec(tx, spacing);
}

static std::string tx_summary(const Json &tx, const char *spacing)
{
    return tx_identity(tx, spacing) +
           "  Destinations " + std::to_string(count(field(tx, "destinations"))) + spacing +
           "Sent " + std::to_string(number(tx, "packets_sent"));
}

static std::string source_address(const Json &source)
{
    const auto session = text(source, "session_ip");
    const auto gateway = text(source, "gateway_ip", "");
    return gateway.empty() || session == gateway ? session : session + " via " + gateway;
}

static std::string network_details(const NetworkView &net)
{
    std::string result;
    if (net.listen_port)
        result = "UDP port " + std::to_string(net.listen_port);
    if (!net.session_ip.empty())
        append(result, "Session " + net.session_ip, "  ");
    return result;
}

static void render_source(UiWriter &ui, const std::string &label, const Json &source, bool detailed)
{
    const std::string indent(label.size() + 4, ' ');
    auto heading = "  " + StyledText(label, Style::Accent) + "  " + token_text(source, "send_token") +
        "  " + styled_state(text(source, "phase")) + StyledText(source_flags(source), Style::Warn) +
        "  " + fmt_spec(source, true);
    append(heading, text(source, "codec", ""), " ");
    ui.wrapped(heading + "  " + source_address(source), indent.size());

    const auto ms = [&](const char *key, const char *prefix, const char *suffix = "") {
        const auto &reading = field(source, key);
        return reading.is_number() ? prefix + fixed(reading.get<double>(), 1) + " ms" + suffix : std::string{};
    };
    auto buffer = ms("buffered_ms", "Buffer ");
    append(buffer, ms("target_ms", "Target "), "  ");
    if (detailed)
    {
        append(buffer, ms("jitter_buffer_ms", "Jitter buffer "), "  ");
        append(buffer, ms("playout_buffer_ms", "Playout "), "  ");
    }

    auto jitter = ms("jitter_avg_ms", "", " P50");
    append(jitter, ms("jitter_max_ms", "", " P99"), " / ");
    StyledText metrics;
    if (!jitter.empty())
        metrics += "Jitter " + jitter;
    const auto &clock = field(source, "clock_ppm");
    if (clock.is_number())
        append(metrics, StyledText("Clock " + fmt_drift(clock), large_drift(clock) ? Style::Warn : Style::Plain), "  ");
    const auto show = [&](const StyledText &line) {
        if (!line.empty())
            ui.wrapped(indent + line, indent.size());
    };
    if (!detailed)
    {
        auto line = StyledText(buffer);
        append(line, metrics, "  ");
        show(line);
        return;
    }
    show(buffer);
    const auto &drift = field(source, "drift_ppm");
    if (drift.is_number())
        append(metrics, "Drift " + fmt_drift(drift), "  ");
    show(metrics);
    std::string scaling;
    add_count(scaling, "Expand ", number(source, "wsola_expansions"));
    add_count(scaling, "Compress ", number(source, "wsola_compressions"));
    if (!scaling.empty())
        show("WSOLA " + scaling);
    auto losses = source_losses(source);
    add_count(losses, "Concealed ", number(source, "concealed_packets"), " packets");
    show(StyledText(losses, Style::Warn));
}

static std::string tx_alert(const Json &tx, const Json &queue)
{
    std::string alert;
    add_count(alert, "Send errors ", number(tx, "send_errors"));
    add_count(alert, "Overflow ", number(queue, "overflow"), " frames");
    return alert;
}

static std::string source_alert(const Json &source)
{
    auto alert = source_losses(source);
    const auto &clock = field(source, "clock_ppm");
    if (large_drift(clock))
        append(alert, "Clock " + fmt_drift(clock), "  ");
    return alert;
}

bool network_node_has_alert(const Json &node)
{
    const auto &tx = field(node, "net_tx");
    if (tx.is_object())
        return !tx_alert(tx, field(node, "queue")).empty();
    const auto &rx = field(node, "net_rx");
    if (!receive_drops(rx).empty())
        return true;
    const auto &sources = array_field(rx, "sources");
    return std::any_of(sources.begin(), sources.end(), [](const Json &source) {
        return !source_alert(source).empty();
    });
}

void append_network_alerts(Table &alerts, const NetworkView &net)
{
    if (net.receive_errors)
        add_alert(alerts, "Network", "Socket receive errors " + std::to_string(net.receive_errors));
    for (const auto &sender : net.senders)
    {
        const auto alert = tx_alert(sender.data, field(sender.node, "queue"));
        if (!alert.empty())
            add_alert(alerts, '#' + std::to_string(sender.id) + " NetTx", alert);
    }
    for (const auto &receiver : net.receivers)
    {
        const auto label = '#' + std::to_string(receiver.id) + " NetRx";
        const auto drops = receive_drops(receiver.data);
        if (!drops.empty())
            add_alert(alerts, label, drops);
        for (const auto &source : array_field(receiver.data, "sources"))
        {
            const auto alert = source_alert(source);
            if (!alert.empty())
                add_alert(alerts, label, token_text(source, "send_token") + "  " + source_address(source) + "  " + alert);
        }
    }
}

void DiagView::render_net(UiWriter &ui) const
{
    NetworkView net;
    for (const auto &entry : snapshot_.nodes)
        net.add(entry.first, *entry.second);
    if (net.empty())
    {
        ui.line("Network not configured (no NetTx/NetRx nodes).");
        return;
    }
    ui.section("Network", network_details(net));
    Table alerts(2);
    append_network_alerts(alerts, net);
    render_alerts(ui, alerts);

    if (!net.senders.empty())
    {
        ui.section("Senders", section_count(net.senders.size()));
        Table table({{"ID", Table::Numeric}, "STATE", {"TOKEN", Table::Numeric}, "SPEC", "PACKET",
                     {"DEST", Table::Numeric}, {"QUEUE", Table::Fixed}, {"SENT", Table::Numeric}, "PRIORITY"});
        for (const auto &sender : net.senders)
        {
            const auto &tx = sender.data;
            table.add_row({std::to_string(sender.id), styled_node_state(sender.node),
                std::to_string(number(tx, "send_token")), node_spec(sender.node, false),
                tx_packet_spec(tx, "/"), std::to_string(count(field(tx, "destinations"))),
                styled_queue_bar(ui.glyphs(), field(sender.node, "queue")), std::to_string(number(tx, "packets_sent")),
                flag(tx, "high_priority") ? StyledText("HIGH", Style::Warn) : StyledText("-")});
        }
        table.render(ui, 2);
    }

    std::vector<std::pair<std::uint64_t, const Json *>> active_sources;
    if (!net.receivers.empty())
    {
        ui.section("Receivers", section_count(net.receivers.size()));
        Table table({{"ID", Table::Numeric}, "STATE", {"TOKEN", Table::Numeric}, "SPEC",
                     {"SOURCES", Table::Numeric}, {"MUTE RULES", Table::Numeric}});
        for (const auto &receiver : net.receivers)
        {
            const auto &rx = receiver.data;
            const auto &sources = array_field(rx, "sources");
            table.add_row({std::to_string(receiver.id), styled_node_state(receiver.node),
                std::to_string(number(rx, "recv_token")), node_spec(receiver.node, false), std::to_string(sources.size()),
                std::to_string(count(field(rx, "mute_rules")))});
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
            render_source(ui, '#' + std::to_string(entry.first), *entry.second, false);
        }
    }
}

void render_network_summary(UiWriter &ui, const NetworkView &net)
{
    ui.section("Network", network_details(net));
    for (const auto &sender : net.senders)
        ui.wrapped("  TX  #" + std::to_string(sender.id) + "  " + tx_summary(sender.data, "  "));
    for (const auto &receiver : net.receivers)
    {
        const auto &sources = array_field(receiver.data, "sources");
        auto line = "  RX  #" + std::to_string(receiver.id) + "  " + token_text(receiver.data, "recv_token") +
            "  Sources " + std::to_string(sources.size());
        double worst = -1;
        for (const auto &source : sources)
        {
            const auto &jitter = field(source, "jitter_max_ms");
            if (jitter.is_number())
                worst = std::max(worst, jitter.get<double>());
        }
        if (worst >= 0)
            line += "  Max jitter " + fixed(worst, 1) + " ms";
        ui.wrapped(line);
    }
}

StyledText tx_node_summary(const Json &tx, const Json &queue)
{
    auto result = StyledText(compact_queue(queue) + "  " + tx_summary(tx, " "));
    if (const auto errors = number(tx, "send_errors"))
        result += styled_error_count("  Errors ", errors);
    if (const auto overflow = number(queue, "overflow"))
        append(result, styled_xruns(0, overflow), " ");
    return result;
}

StyledText rx_node_summary(const Json &rx)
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
    auto result = StyledText(token_text(rx, "recv_token") + "  Sources " + std::to_string(sources.size()));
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

void render_tx_node(UiWriter &ui, const Json &tx, const Json &queue)
{
    ui.section("Transmit");
    auto line = "  " + styled_queue_bar(ui.glyphs(), queue, QueueLabel::WithCapacity) +
        "  Sent " + std::to_string(number(tx, "packets_sent"));
    if (const auto overflow = number(queue, "overflow"))
        line += styled_error_count("  Overflow ", overflow, " frames");
    if (const auto errors = number(tx, "send_errors"))
        line += styled_error_count("  Errors ", errors);
    ui.wrapped(line);
    const auto &destinations = array_field(tx, "destinations");
    ui.section("Destinations", section_count(destinations.size()));
    Table table({{"#", Table::Numeric}, "IP", {"PORT", Table::Numeric}, {"RECEIVE TOKEN", Table::Numeric}});
    for (std::size_t i = 0; i < destinations.size(); ++i)
    {
        const auto &destination = destinations[i];
        table.add_row({std::to_string(i), text(destination, "ip"),
            std::to_string(number(destination, "port")), std::to_string(number(destination, "recv_token"))});
    }
    table.render(ui, 2, true, "(none)");
}

void render_rx_node(UiWriter &ui, const Json &rx)
{
    const auto drops = receive_drops(rx);
    if (!drops.empty())
    {
        ui.section("Drops");
        ui.wrapped("  " + StyledText(drops, Style::Error), 2);
    }
    const auto &rules = array_field(rx, "mute_rules");
    if (!rules.empty())
    {
        ui.section("Mute Rules", section_count(rules.size()));
        Table table({{"#", Table::Numeric}, "SESSION IP", "GATEWAY IP", {"SEND TOKEN", Table::Numeric}});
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
        render_source(ui, '[' + std::to_string(i) + ']', sources[i], true);
    }
}

} // namespace aereborn
