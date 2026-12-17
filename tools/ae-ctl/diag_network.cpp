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

static void add_count(std::string &line, const char *label, std::uint64_t count)
{
    if (count)
        append(line, label + fmt_count(count), "  ");
}

struct ReceiveDrops
{
    explicit ReceiveDrops(const Json &rx)
        : codec(number(rx, "dropped_unsupported_codec")), invalid(number(rx, "dropped_invalid_packets")),
          sources(number(rx, "dropped_sources"))
    {
    }

    bool any() const { return codec || invalid || sources; }
    std::string counts() const
    {
        return fmt_count(codec) + '/' + fmt_count(invalid) + '/' + fmt_count(sources);
    }

    std::string details() const
    {
        std::string drops;
        add_count(drops, "codec=", codec);
        add_count(drops, "inv=", invalid);
        add_count(drops, "src=", sources);
        return drops;
    }

    std::uint64_t codec;
    std::uint64_t invalid;
    std::uint64_t sources;
};

static std::uint64_t playout_rate(const Json &node)
{
    // PlaybackSlot counts frames after resampling to the receiver output.
    return number(item(field(node, "outputs"), 0), "rate");
}

static std::string source_losses(const Json &source, std::uint64_t rate)
{
    std::string losses;
    add_count(losses, "rebuf=", number(source, "rebuffer_count"));
    if (const auto lost = number(source, "underrun_frames"))
        append(losses, "underrun=" + fmt_loss(lost, rate), "  ");
    add_count(losses, "ovf=", number(source, "overflow_drops"));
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
    return "tok=" + std::to_string(number(endpoint, key));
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
           "  dst=" + std::to_string(count(field(tx, "destinations"))) + spacing +
           "sent=" + fmt_count(number(tx, "packets_sent"));
}

static std::string source_address(const Json &source, const char *spacing = "  ")
{
    const auto session = text(source, "session_ip");
    const auto gateway = text(source, "gateway_ip", "");
    return gateway.empty() || session == gateway ? "from=" + session : "session=" + session + spacing + "gw=" + gateway;
}

static std::string network_details(const NetworkView &net)
{
    std::string result;
    if (net.listen_port)
        result = "udp=:" + std::to_string(net.listen_port);
    if (!net.session_ip.empty())
        append(result, "session=" + net.session_ip, "  ");
    return result;
}

static std::string paired_ms(const Json &first, const Json &second, const char *both_label,
                             const char *first_label, const char *second_label)
{
    if (first.is_number())
    {
        const auto value = fixed(first.get<double>(), 1);
        if (second.is_number())
            return both_label + value + '/' + fixed(second.get<double>(), 1) + "ms";
        return first_label + value + "ms";
    }
    return second.is_number() ? second_label + fixed(second.get<double>(), 1) + "ms" : "";
}

static void render_source(UiWriter &ui, const std::string &label, const Json &source, bool detailed,
                          std::uint64_t rate = 0)
{
    const auto bar = StyledText("  ") + StyledText(ui.glyphs().bar_hold, Style::Dim);
    const std::size_t continuation = label.size() + 6;
    auto heading = bar + " " + StyledText(label, Style::Accent) + "  " + token_text(source, "send_token") +
        "  " + styled_state(text(source, "phase")) + StyledText(source_flags(source), Style::Warn) +
        "  " + fmt_spec(source, true);
    append(heading, text(source, "codec", ""), " ");
    ui.wrapped(heading + "  " + source_address(source, detailed ? "  " : " "), continuation);

    auto buffer = paired_ms(field(source, "buffered_ms"), field(source, "target_ms"), "buf=", "buf=", "tgt=");
    if (detailed)
    {
        std::string parts;
        const auto &jb_ms = field(source, "jitter_buffer_ms");
        const auto &po_ms = field(source, "playout_buffer_ms");
        if (jb_ms.is_number())
            append(parts, "jb=" + fixed(jb_ms.get<double>(), 1), " ");
        if (po_ms.is_number())
            append(parts, "po=" + fixed(po_ms.get<double>(), 1), " ");
        if (!parts.empty())
            append(buffer, '(' + parts + ')', " ");
    }

    auto jitter = paired_ms(field(source, "jitter_avg_ms"), field(source, "jitter_max_ms"),
                            "jit(p50/p99)=", "jit_p50=", "jit_p99=");

    const auto &clock = field(source, "clock_ppm");
    StyledText clk;
    if (clock.is_number())
        clk = StyledText("clk=" + fmt_drift(clock), large_drift(clock) ? Style::Warn : Style::Plain);

    const auto prefix = bar + std::string(label.size() + 3, ' ');
    const auto show = [&](const StyledText &line) {
        if (!line.empty())
            ui.wrapped(prefix + line, continuation);
    };
    if (!detailed)
    {
        auto line = StyledText(buffer);
        append(line, StyledText(jitter), "  ");
        append(line, clk, "  ");
        show(line);
        return;
    }

    StyledText primary(buffer);
    append(primary, clk, "  ");
    const auto &drift = field(source, "drift_ppm");
    if (drift.is_number())
        append(primary, StyledText("drift=" + fmt_drift(drift)), "  ");
    show(primary);

    const auto expand = number(source, "wsola_expansions");
    const auto compress = number(source, "wsola_compressions");
    if (expand || compress)
        append(jitter, "wsola(exp/cmp)=" + fmt_count(expand) + '/' + fmt_count(compress), "  ");
    show(jitter);

    auto losses = source_losses(source, rate);
    add_count(losses, "conceal=", number(source, "concealed_packets"));
    show(StyledText(losses, Style::Warn));
}

static std::string tx_alert(const Json &node)
{
    std::string alert;
    add_count(alert, "send_err=", number(field(node, "net_tx"), "send_errors"));
    append(alert, fmt_xruns(node), "  ");
    return alert;
}

static std::string source_alert(const Json &source, std::uint64_t rate)
{
    auto alert = source_losses(source, rate);
    const auto &clock = field(source, "clock_ppm");
    if (large_drift(clock))
        append(alert, "clk=" + fmt_drift(clock), "  ");
    return alert;
}

bool network_node_has_alert(const Json &node)
{
    const auto &tx = field(node, "net_tx");
    if (tx.is_object())
        return !tx_alert(node).empty();
    const auto &rx = field(node, "net_rx");
    if (ReceiveDrops(rx).any())
        return true;
    const auto &sources = array_field(rx, "sources");
    return std::any_of(sources.begin(), sources.end(), [rate = playout_rate(node)](const Json &source) {
        return !source_alert(source, rate).empty();
    });
}

void append_network_alerts(Table &alerts, const NetworkView &net)
{
    if (net.receive_errors)
        add_alert(alerts, "Network", "rx_err=" + fmt_count(net.receive_errors));
    for (const auto &sender : net.senders)
    {
        const auto alert = tx_alert(sender.node);
        if (!alert.empty())
            add_alert(alerts, '#' + std::to_string(sender.id) + " NetTx", alert);
    }
    for (const auto &receiver : net.receivers)
    {
        const auto label = '#' + std::to_string(receiver.id) + " NetRx";
        const ReceiveDrops drops(receiver.data);
        if (drops.any())
            add_alert(alerts, label, "drop(codec/inv/src)=" + drops.counts());
        const auto rate = playout_rate(receiver.node);
        for (const auto &source : array_field(receiver.data, "sources"))
        {
            const auto alert = source_alert(source, rate);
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
        const bool has_names = std::any_of(net.senders.begin(), net.senders.end(),
            [](const NetworkEndpoint &ep) { return !text(ep.node, "name", "").empty(); });
        auto table = has_names
            ? Table({{"ID", Table::Numeric}, {"NAME", Table::WrapFirst}, "STATE", {"TOK", Table::Numeric}, "SPEC", "PKT",
                     {"DST", Table::Numeric}, {"QUEUE", Table::Fixed}, {"SENT", Table::Numeric}, "PRIO"})
            : Table({{"ID", Table::Numeric}, "STATE", {"TOK", Table::Numeric}, "SPEC", "PKT",
                     {"DST", Table::Numeric}, {"QUEUE", Table::Fixed}, {"SENT", Table::Numeric}, "PRIO"});
        for (const auto &sender : net.senders)
        {
            const auto &tx = sender.data;
            Table::Row row;
            row.reserve(has_names ? 10 : 9);
            row.push_back(std::to_string(sender.id));
            if (has_names)
            {
                const auto name = text(sender.node, "name", "");
                row.push_back(name.empty() ? "-" : name);
            }
            row.push_back(styled_node_state(sender.node));
            row.push_back(std::to_string(number(tx, "send_token")));
            row.push_back(node_spec(sender.node, false));
            row.push_back(tx_packet_spec(tx, "/"));
            row.push_back(std::to_string(count(field(tx, "destinations"))));
            row.push_back(styled_queue_bar(ui.glyphs(), field(sender.node, "queue")));
            row.push_back(fmt_count(number(tx, "packets_sent")));
            row.push_back(flag(tx, "high_priority") ? StyledText("HIGH", Style::Warn) : StyledText("-"));
            table.add_row(std::move(row));
        }
        table.render(ui, 2);
    }

    std::vector<std::pair<std::uint64_t, const Json *>> active_sources;
    if (!net.receivers.empty())
    {
        ui.section("Receivers", section_count(net.receivers.size()));
        const bool has_names = std::any_of(net.receivers.begin(), net.receivers.end(),
            [](const NetworkEndpoint &ep) { return !text(ep.node, "name", "").empty(); });
        auto table = has_names
            ? Table({{"ID", Table::Numeric}, {"NAME", Table::WrapFirst}, "STATE", {"TOK", Table::Numeric}, "SPEC",
                     {"SRC", Table::Numeric}, {"MUTES", Table::Numeric}})
            : Table({{"ID", Table::Numeric}, "STATE", {"TOK", Table::Numeric}, "SPEC",
                     {"SRC", Table::Numeric}, {"MUTES", Table::Numeric}});
        for (const auto &receiver : net.receivers)
        {
            const auto &rx = receiver.data;
            const auto &sources = array_field(rx, "sources");
            Table::Row row;
            row.reserve(has_names ? 7 : 6);
            row.push_back(std::to_string(receiver.id));
            if (has_names)
            {
                const auto name = text(receiver.node, "name", "");
                row.push_back(name.empty() ? "-" : name);
            }
            row.push_back(styled_node_state(receiver.node));
            row.push_back(std::to_string(number(rx, "recv_token")));
            row.push_back(node_spec(receiver.node, false));
            row.push_back(std::to_string(sources.size()));
            row.push_back(std::to_string(count(field(rx, "mute_rules"))));
            table.add_row(std::move(row));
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
        ui.wrapped("  TX  #" + std::to_string(sender.id) + name_suffix(sender.node) + "  " + tx_summary(sender.data, "  "));
    for (const auto &receiver : net.receivers)
    {
        const auto &sources = array_field(receiver.data, "sources");
        auto line = "  RX  #" + std::to_string(receiver.id) + name_suffix(receiver.node) + "  " + token_text(receiver.data, "recv_token") +
            "  src=" + std::to_string(sources.size());
        double worst = -1;
        for (const auto &source : sources)
        {
            const auto &jitter = field(source, "jitter_max_ms");
            if (jitter.is_number())
                worst = std::max(worst, jitter.get<double>());
        }
        if (worst >= 0)
            line += "  jit_p99=" + fixed(worst, 1) + "ms";
        ui.wrapped(line);
    }
}

StyledText tx_node_summary(const Json &node)
{
    const auto &tx = field(node, "net_tx");
    const auto &queue = field(node, "queue");
    auto result = StyledText(compact_queue(queue) + "  " + tx_summary(tx, " "));
    if (const auto errors = number(tx, "send_errors"))
        result += styled_error_count("  err=", errors);
    append(result, StyledText(fmt_xruns(node, true), Style::Error), " ");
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

void render_tx_node(UiWriter &ui, const Json &node)
{
    const auto &tx = field(node, "net_tx");
    const auto &queue = field(node, "queue");
    ui.section("Tx");
    auto line = "  " + styled_queue_bar(ui.glyphs(), queue, QueueLabel::WithCapacity) +
        "  sent=" + fmt_count(number(tx, "packets_sent"));
    append(line, StyledText(fmt_xruns(node), Style::Error), "  ");
    if (const auto errors = number(tx, "send_errors"))
        line += styled_error_count("  err=", errors);
    ui.wrapped(line);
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

void render_rx_node(UiWriter &ui, const Json &node)
{
    const auto &rx = field(node, "net_rx");
    const auto drops = ReceiveDrops(rx).details();
    if (!drops.empty())
    {
        ui.section("Drops");
        ui.wrapped("  " + StyledText(drops, Style::Error), 2);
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
    const auto rate = playout_rate(node);
    ui.section("Sources", section_count(sources.size()));
    if (sources.empty())
        ui.line(StyledText("  (none)", Style::Dim));
    for (std::size_t i = 0; i < sources.size(); ++i)
    {
        if (i)
            ui.blank();
        render_source(ui, '[' + std::to_string(i) + ']', sources[i], true, rate);
    }
}

} // namespace aereborn
