#include "graph_model.h"
#include "diag_format.h"
#include "diag_view.h"
#include "core/audio_primitives.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <tuple>
#include <set>
#include <sstream>

namespace graph
{
using namespace aereborn;
using std::string;
using std::to_string;

string decimal(double value, int precision, bool trim)
{
    if (!std::isfinite(value))
        throw std::runtime_error("Invalid numeric value in graph");
    // Round halfway values away from zero for SVG coordinates and gain labels.
    if (precision == 2 && std::abs(value) < 1e12)
        value = std::round(value * 100) / 100;
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::fixed << std::setprecision(precision) << value;
    auto s = out.str();
    if (trim && precision)
    {
        s.erase(s.find_last_not_of('0') + 1);
        if (s.back() == '.')
            s.pop_back();
    }
    return s == "-0" ? "0" : s;
}

// Use the same deterministic font estimate for sizing cards and testing label collisions.
double text_width(const string &label, int size)
{
    double units = 0;
    for (Index i = 0; i < label.size();)
    {
        std::uint32_t cp;
        Index len;
        if (!decode_utf8(label, i, cp, len))
            throw std::runtime_error("Invalid UTF-8 label");
        i += len;
        if (cp < 128 && std::strchr("ilI.:'| ", cp))
            units += 0.32;
        else if (cp < 128 && std::strchr("MWmw@%", cp))
            units += 0.86;
        else
            units += cp > 255 ? 1 : 0.61;
    }
    return std::ceil(units * size);
}

namespace
{
string str(const Json &obj, const char *key)
{
    const auto &v = field(obj, key);
    return v.is_string() ? v.get<string>() : "";
}

double real(const Json &v)
{
    return v.is_number() ? v.get<double>() : 0;
}

string numeric(const Json &obj, const char *key)
{
    const auto &v = field(obj, key);
    return v.is_number() ? v.dump() : "--";
}

string spec(const Json &p)
{
    if (!number(p, "channels"))
        return "None";
    return decimal(number(p, "rate") / 1000., 3) + "k/" + numeric(p, "channels") + "ch/" + str(p, "format");
}

double ribbon(const Json &p)
{
    const auto n = number(p, "channels");
    return n <= 1 ? 7 : n <= 4 ? 16 + (n - 2) * 2 : std::min(36., 16. + n);
}

bool dual(const Json &node)
{
    return field(node, "type") == "Player" || field(node, "type") == "NetRx";
}

string output_label(const Json &node, Index i)
{
    return "Out " + to_string(i) + (dual(node) ? (i ? " [High]" : " [Normal]") : "");
}

Lines backend_lines(const Json &b, const Json &node = null_value)
{
    Lines lines;
    const auto &device = field(b, "device");
    if (number(device, "channels"))
        lines.push_back("Device " + spec(device));
    string processing;
    if (flag(b, "async"))
    {
        processing = "ASRC";
        const auto &ppm = field(b, "drift_ppm");
        if (ppm.is_number())
            processing += " " + decimal(real(ppm)) + " ppm";
    }
    if (flag(b, "fir"))
        processing += processing.empty() ? "FIR" : " · FIR";
    if (!processing.empty())
        lines.push_back(processing);
    if (number(b, "max_frames"))
        lines.push_back("Max batch " + numeric(b, "max_frames") + "f");
    const auto file = str(b, "file"), state = str(b, "state"), error = str(b, "error");
    if (!file.empty() && file != str(node, "name"))
        lines.push_back(file);
    if (!state.empty() && (state != "Running" || node.is_null()))
        lines.push_back("State " + state);
    if (!error.empty() && error != "OK")
    {
        lines.push_back("Error " + error);
        const auto message = str(b, "error_message");
        if (!message.empty() && message != error)
            lines.push_back(message);
    }
    auto operation = str(b, "operation");
    if (!operation.empty())
    {
        if (field(b, "hresult").is_number_integer())
        {
            std::ostringstream hex;
            hex << " · HRESULT 0x" << std::hex << number(b, "hresult");
            operation += hex.str();
        }
        lines.push_back(operation);
    }
    return lines;
}

Lines details(const Json &node, const Json &backend, const MatrixMap &map)
{
    Lines lines;
    const auto &in = item(field(node, "inputs"), 0), &out = item(field(node, "outputs"), 0);
    const auto &gain = field(node, "gain");
    const auto type = str(node, "type");
    if (type == "Convert" && !in.is_null() && !out.is_null())
    {
        const auto src = str(in, "format"), dst = str(out, "format");
        if (number(in, "rate") != number(out, "rate"))
        {
            auto line = decimal(number(in, "rate") / 1000., 3) + "k -> " + decimal(number(out, "rate") / 1000., 3) + "k";
            if (src == dst)
                line += number(out, "channels") == 1 ? " 1ch" : " " + dst;
            lines.push_back(line);
        }
        if (src != dst)
            lines.push_back(src + " -> " + dst);
        if (lines.empty())
            lines.emplace_back("passthrough");
    }
    else if (gain.is_number() && !in.is_null() && !out.is_null())
    {
        if (number(in, "channels") != number(out, "channels"))
            lines.push_back(numeric(in, "channels") + "ch -> " + numeric(out, "channels") + "ch");
        constexpr Index per_line = 8;
        for (Index first = 0; !map.identity && first < map.rows.size(); first += per_line)
        {
            const auto end = std::min(first + per_line, map.rows.size());
            string range, labels;
            if (map.rows.size() > per_line)
            {
                range = " " + to_string(first + 1);
                if (end > first + 1)
                    range += "–" + to_string(end);
            }
            for (Index i = first; i < end; ++i)
                append(labels, map.rows[i].label, ", ");
            lines.push_back("Map" + range + " [" + labels + "]");
        }
        lines.push_back("Gain " + decimal(real(gain), 2, false) + (gain == 0 ? " [MUTE]" : ""));
    }
    else if (!in.is_null() && !out.is_null() && spec(in) != spec(out))
        lines = {spec(in), "-> " + spec(out)};
    else if (!in.is_null() || !out.is_null())
        lines.push_back(spec(out.is_null() ? in : out));
    if (type != "Matrix" && !str(node, "summary").empty())
        lines.push_back(str(node, "summary"));
    if (type == "Player")
    {
        Index i = 0;
        for (const auto &voice : array_field(field(node, "player_status"), "voices"))
        {
            if (!str(voice, "file").empty())
                lines.push_back("Voice " + to_string(i) + " · " + str(voice, "file"));
            ++i;
        }
    }
    if (!backend.is_null())
    {
        const auto extra = backend_lines(backend, node);
        lines.insert(lines.end(), extra.begin(), extra.end());
    }
    const auto error = str(field(node, "device_status"), "error");
    if (!error.empty() && error != "OK" && error != str(backend, "error"))
        lines.push_back("Device error " + error);
    return lines;
}

bool online(const Json &node, bool running)
{
    const auto &q = field(node, "queue");
    if (q.is_null())
        return true;
    if (field(node, "type") == "NetTx" && !q.contains("online"))
        return running && flag(node, "in_plan");
    return flag(q, "online");
}

std::pair<string, string> status(const Card &c, const Json &n, bool running)
{
    if (flag(n, "paused"))
        return c.active ? std::make_pair("PAUSE PENDING", "warn") : std::make_pair("PAUSED", "off");
    if (!c.active)
        return {"OFF-PLAN", "off"};
    const auto device = str(field(n, "device_status"), "state");
    if (device == "waiting")
        return {"WAITING", "warn"};
    if (device == "failed")
        return {"FAILED", "error"};
    if (field(field(n, "player_status"), "online") == false || !online(n, running))
        return {"OFFLINE", "off"};
    if (c.has_queue)
        return field(field(n, "queue"), "steady") == false ? std::make_pair("PREFILL", "warn")
                                                           : std::make_pair("ONLINE", "on");
    if (field(n, "gain") == 0)
        return {"MUTE", "off"};
    if (running && c.hub)
        return {"ACTIVE", "on"};
    if (running && (c.inputs.empty() || c.outputs.empty()))
        return {"ONLINE", "on"};
    return {};
}

void describe(Card &c, const Json &node, const Json &backend, bool running)
{
    c.name = str(node, "name");
    c.active = flag(node, "in_plan");
    c.inputs.resize(count(field(node, "inputs")));
    c.outputs.resize(count(field(node, "outputs")));
    c.hub = field(node, "slots").is_array() || c.inputs.size() > 1 || c.outputs.size() > 1;
    const auto type = str(node, "type");
    c.title = "#" + to_string(c.id) + " " + (str(backend, "type").empty() ? type : str(backend, "type"));
    if (!c.name.empty())
        c.title += " (" + c.name + ")";
    const auto &token = type == "NetTx" ? field(field(node, "net_tx"), "send_token")
                                        : field(field(node, "net_rx"), "recv_token");
    if (token.is_number_integer())
        c.title += " [token " + token.dump() + "]";
    c.rows.push_back({c.title, "node-title", 19, 12});
    double y = 32;
    const MatrixMap map(node);
    for (const auto &line : details(node, backend, map))
    {
        c.rows.push_back({line, "detail", y});
        y += 12;
    }
    bool alert = false;
    for (const auto &line : array_field(node, "alerts"))
        if (line.is_string() && line != "")
        {
            c.rows.push_back({line.get<string>(), "alert", y});
            alert = true;
            y += 12;
        }

    std::ostringstream tip;
    tip.imbue(std::locale::classic());
    tip << c.title << "\nIn execution plan: " << (c.active ? "yes" : "no")
        << "\nPaused: " << (flag(node, "paused") ? "yes" : "no") << std::boolalpha;
    for (const auto key : {"inputs", "outputs"})
    {
        const auto &ports = array_field(node, key);
        tip << (key[0] == 'i' ? "\nInputs:" : "\nOutputs:") << (ports.empty() ? " none" : "");
        for (Index i = 0; i < ports.size(); ++i)
        {
            const auto &p = ports[i];
            tip << "\n  " << i << ": " << number(p, "rate") << " Hz, " << number(p, "channels")
                << " ch, " << str(p, "format") << (flag(p, "muted") ? " [MUTE]" : "");
        }
    }
    Index i = 0;
    for (const auto &slot : array_field(node, "slots"))
    {
        tip << "\nSlot " << i << ": high=" << flag(slot, "high") << ", muted="
            << (flag(item(field(node, "inputs"), i), "muted") || flag(slot, "muted"))
            << ", suppressed=" << flag(slot, "suppressed");
        ++i;
    }
    if (field(node, "gain").is_number())
        tip << "\nGain: " << decimal(real(field(node, "gain")), 9);
    for (Index output = 0; output < map.rows.size(); ++output)
        tip << "\nOut " << output + 1 << " <- " << map.rows[output].expression;
    const auto &q = field(node, "queue");
    c.has_queue = q.is_object();
    if (c.has_queue)
    {
        const auto capacity = number(q, "capacity");
        auto line = "Queue " + numeric(q, "frames") + "/" + numeric(q, "capacity");
        if (capacity && field(q, "frames").is_number())
        {
            const auto fraction = real(field(q, "frames")) / capacity;
            c.fraction = std::max(0., std::min(1., fraction));
            line += " (" + decimal(std::round(100 * fraction), 0) + "%)";
        }
        c.queue.push_back(line);
        if (number(q, "underrun"))
            c.queue.push_back("Underrun " + numeric(q, "underrun") + "f");
        if (number(q, "overflow"))
            c.queue.push_back("Overflow " + numeric(q, "overflow") + "f");
        c.warning = c.fraction >= 0.7 || c.queue.size() > 1;
        c.target = capacity && field(q, "steady").is_boolean();
        if (field(q, "bound").is_boolean())
            tip << "\nBound: " << flag(q, "bound") << ", online: ";
        else
            tip << "\nOnline: ";
        tip << online(node, running);
        if (field(q, "steady").is_boolean())
            tip << ", steady: " << flag(q, "steady");
        for (const auto &row : c.queue)
            tip << '\n' << row;
        if (c.target)
            tip << "\nTarget: " << capacity / 2 << " frames";
    }
    c.tooltip = tip.str();
    std::tie(c.badge, c.tone) = status(c, node, running);
    const bool quiet = !c.active || !online(node, running) || field(node, "gain") == 0;
    if (quiet)
        c.fraction = 0;
    c.fill = quiet ? "#F8FAFC" : c.hub ? "#E7F0FA" : "#FFFFFF";
    c.border = alert || c.tone == "error" ? "#B91C1C" : (!quiet && c.warning) || c.tone == "warn" ? "#B45309"
               : quiet ? "#94A3B8" : c.has_queue ? "#0F766E" : c.hub ? "#536D85" : "#64748B";
}

void add_edge(Graph &g, const Snapshot &snapshot, const std::map<Id, Index> &indices, const Json &edge)
{
    Edge e;
    e.id = number(edge, "id");
    const auto &from = edge["from"], &to = edge["to"];
    const auto a = number(from[0]), b = number(to[0]);
    const auto &src = snapshot.node(a), &dst = snapshot.node(b);
    const auto &out = item(field(src, "outputs"), number(from[1]));
    const auto &in = item(field(dst, "inputs"), number(to[1]));
    if (out.is_null() || in.is_null())
        throw std::runtime_error("Invalid connection address for #" + to_string(e.id));
    e.from = indices.at(a);
    e.to = indices.at(b);
    e.output = number(from[1]);
    e.input = number(to[1]);
    auto &source = g.cards[e.from], &target = g.cards[e.to];
    const auto &slot = item(field(dst, "slots"), e.input);
    const bool running = g.state == "RUNNING";
    e.in_plan = flag(edge, "in_plan");
    if (!e.in_plan || !source.active || !target.active || !online(src, running) || !online(dst, running))
        e.style = Style::Inactive;
    else if (flag(out, "muted") || flag(in, "muted") || flag(slot, "muted") || field(src, "gain") == 0)
        e.style = Style::Muted;
    else if (flag(slot, "suppressed") && !flag(slot, "high"))
        e.style = Style::Suppressed;
    else if (target.warning)
        e.style = Style::Warm;
    else if (flag(slot, "high") || (dual(src) && e.output == 1))
        e.style = Style::Priority;
    e.width = e.ribbon() ? ribbon(out) : 1.5;
    const auto &input = item(field(src, "inputs"), 0);
    if (source.inputs.size() == 1 && number(input, "channels") != number(out, "channels"))
        e.label = numeric(input, "channels") + "ch -> " + numeric(out, "channels") + "ch";
    else if ((source.inputs.size() == 1 && spec(input) != spec(out)) || snapshot.routes(a).outputs.count(e.output) > 1)
        e.label = numeric(out, "channels") + "ch " + str(out, "format");
    source.outputs[e.output].edges.push_back(g.edges.size());
    target.inputs[e.input].edges.push_back(g.edges.size());
    g.edges.push_back(std::move(e));
}

void measure(Card &c, const Json &n, const Graph &g)
{
    const auto extra = c.rows.size() > 2 ? (c.rows.size() - 2) * 12. : 0.;
    const bool output_rows = c.hub && c.inputs.empty();
    auto &slots = output_rows ? c.outputs : c.inputs;
    double row = 17;
    double spans[2] = {}; // Centered port stacks on the input and output sides.
    for (bool output : {false, true})
    {
        auto &ports = output ? c.outputs : c.inputs;
        auto &span = spans[output];
        for (Index i = 0; i < ports.size(); ++i)
        {
            auto &port = ports[i];
            const auto &p = item(field(n, output ? "outputs" : "inputs"), i);
            const string label = output ? output_label(n, i) : "In " + to_string(i);
            const auto count = port.edges.size();
            port.title = label + ": " + spec(p) + (flag(p, "muted") ? " [MUTE]" : "") + "\n" +
                         to_string(count) + (count == 1 ? " connection" : " connections");
            if (count)
            {
                // One pixel of separation between adjacent branches.
                port.height = count - 1;
                for (const auto edge : port.edges)
                    port.height += g.edges[edge].width;
            }
            if (c.hub && output == output_rows)
                row = std::max({row, ribbon(p) + 3, port.height + (output ? 7 : 3)});
            else
            {
                if (i)
                    span += 7;
                const double height = port.marker_height();
                port.y = span + height / 2;
                span += height;
            }
        }
    }

    // Keep the entire ribbon on the straight section of the card edge.
    c.height = std::max({c.has_queue ? 74. : 42., 38 + extra, std::max(spans[0], spans[1]) + 2 * c.radius()});
    if (c.hub && !slots.empty())
    {
        const double inset = row / 2 + c.radius();
        const double first = std::max({47., 43 + extra, inset});
        for (Index i = 0; i < slots.size(); ++i)
            slots[i].y = first + i * row;
        c.height = std::max(c.height, slots.back().y + inset);
    }
    c.height = std::ceil(c.height);
    for (bool output : {false, true})
    {
        if (!spans[output])
            continue;
        const double top = (c.height - spans[output]) / 2;
        for (auto &port : output ? c.outputs : c.inputs)
            port.y += top;
    }

    for (Index i = 0; c.hub && i < slots.size(); ++i)
    {
        const auto &edges = slots[i].edges;
        const auto &slot = item(field(n, "slots"), i);
        const auto &port = item(field(n, output_rows ? "outputs" : "inputs"), i);
        const bool high = !output_rows && flag(slot, "high");
        const bool mute = flag(port, "muted") || (!output_rows && flag(slot, "muted"));
        const bool suppressed = !output_rows && !high && !mute && flag(slot, "suppressed");
        const bool active = std::any_of(edges.begin(), edges.end(), [&](Index j) { return g.edges[j].in_plan; });
        string flags;
        if (high)
            flags += " HIGH";
        if (mute)
            flags += " MUTE";
        if (suppressed)
            flags += " SUPP";
        if (!active)
            flags += edges.empty() ? " Empty" : " Off-plan";
        auto label = output_rows ? output_label(n, i) : "Slot " + to_string(i);
        if (!flags.empty())
            label += " [" + flags.substr(1) + "]";
        const string tone = mute ? "off-text" : high ? "high-text" : suppressed ? "warn-text" : active ? "" : "off-text";
        c.rows.push_back({label, "slot " + tone, slots[i].y + 3.5});
    }
    c.width = std::max(c.has_queue ? 112. : 91., tag_width(c.badge) + 14);
    for (const auto &line : c.rows)
        c.width = std::max(c.width, text_width(line.label, line.size) + 16);
    for (const auto &line : c.queue)
        c.width = std::max(c.width, text_width(line, 10) + 8);
    c.width = std::ceil(c.width);
}

void header(Graph &g, const Json &engine, Index planned)
{
    const auto period = numeric(engine, "period_ms"), cost = numeric(engine, "tick_us");
    const auto plan = numeric(engine, "plan"), tick = numeric(engine, "tick");
    const auto active = std::count_if(g.cards.begin(), g.cards.end(), [](const Card &c) { return c.active; });
    g.dirty = flag(engine, "dirty");
    g.missed = number(engine, "missed_periods");
    g.metrics = "Plan #" + plan + " · Tick #" + tick + " · Period " + period + " ms · Cost " + cost + " µs";
    if (real(field(engine, "period_ms")) > 0)
        g.metrics += " (" + decimal(real(field(engine, "tick_us")) / (10 * real(field(engine, "period_ms"))), 1, false) + "%)";
    g.counts = "Nodes in plan " + to_string(active) + "/" + to_string(g.cards.size()) +
               " · Routes in plan " + to_string(planned) + "/" + to_string(g.edges.size());
    g.tooltip = "Engine: " + g.state + "\nPeriod: " + period + " ms\nPlan: " + plan + "\nTick: " + tick +
                "\nTick time: " + cost + " us\nDirty: " + (g.dirty ? "true" : "false") +
                "\nMissed periods: " + to_string(g.missed);
}
} // namespace

static Graph read_graph(const Snapshot &snapshot)
{
    const auto &doc = snapshot.doc;
    const auto &engine = doc["engine"];
    if (!field(engine, "state").is_string())
        throw std::runtime_error("Invalid diagnostics snapshot: missing engine state");
    Graph g;
    g.state = str(engine, "state");
    for (auto &ch : g.state)
        if (ch >= 'a' && ch <= 'z')
            ch -= 'a' - 'A';
    std::map<Id, Index> indices;
    for (const auto &n : doc["nodes"])
    {
        Card c;
        c.id = number(n, "id");
        if (!field(n, "inputs").is_array() || !field(n, "outputs").is_array())
            throw std::runtime_error("Invalid port layout for node #" + to_string(c.id));
        if (!field(n, "name").is_null() && !n["name"].is_string())
            throw std::runtime_error("Invalid diagnostics snapshot: invalid node name");
        describe(c, n, snapshot.backend(c.id), g.state == "RUNNING");
        indices.emplace(c.id, g.cards.size());
        g.cards.push_back(std::move(c));
    }
    std::set<Id> ids;
    for (const auto &edge : doc["connections"])
    {
        const auto id = number(edge, "id");
        if (!id || !ids.insert(id).second)
            throw std::runtime_error("Invalid diagnostics snapshot: missing or duplicate connection ID");
        add_edge(g, snapshot, indices, edge);
    }
    for (auto &c : g.cards)
        measure(c, snapshot.node(c.id), g);
    for (const auto b : snapshot.detached_backends)
    {
        Backend backend{str(*b, "type"), backend_lines(*b)};
        backend.width = text_width(backend.type, 10);
        for (const auto &s : backend.details)
            backend.width = std::max(backend.width, text_width(s, 10));
        g.detached.push_back(std::move(backend));
    }
    header(g, engine, snapshot.planned_connections);
    return g;
}
} // namespace graph

std::string aereborn::DiagView::graph_svg() const
{
    auto model = graph::read_graph(snapshot_);
    graph::arrange(model);
    graph::route(model);
    return graph::draw(model);
}
