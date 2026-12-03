#include "graph_diagnostics.h"

#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <map>
#include <set>
#include <sstream>

using namespace aereborn;

namespace
{

const char *state_name(Engine::State state)
{
    switch (state)
    {
    case Engine::State::Unprepared: return "Unprepared";
    case Engine::State::Ready: return "Ready";
    case Engine::State::Running: return "Running";
    }
    return "?";
}

const char *state_name(ActiveBackend::State state)
{
    switch (state)
    {
    case ActiveBackend::State::Stopped: return "Stopped";
    case ActiveBackend::State::Running: return "Running";
    case ActiveBackend::State::Stopping: return "Stopping";
    }
    return "?";
}

const char *format_name(SampleFormat format)
{
    switch (format)
    {
    case SampleFormat::F32P: return "F32P";
    case SampleFormat::S16LE: return "S16LE";
    case SampleFormat::S24_3LE: return "S24_3LE";
    case SampleFormat::S24LE: return "S24LE";
    case SampleFormat::S32LE: return "S32LE";
    case SampleFormat::F32LE: return "F32LE";
    }
    return "?";
}

void write_json_string(std::ostream &out, const char *text)
{
    const char hex[] = "0123456789abcdef";
    out << '"';
    for (; *text; ++text)
    {
        const auto ch = static_cast<unsigned char>(*text);
        if (ch == '"' || ch == '\\')
            out << '\\' << static_cast<char>(ch);
        else if (ch < 0x20)
            out << "\\u00" << hex[ch >> 4] << hex[ch & 0x0f];
        else
            out << static_cast<char>(ch);
    }
    out << '"';
}

class JsonDiagWriter final : public DiagWriter
{
  public:
    explicit JsonDiagWriter(std::ostream &out) : out_(out) {}

    void field_bool(const char *key, bool value) override { prefix(key); out_ << value; }
    void field_int(const char *key, std::int64_t value) override { prefix(key); out_ << value; }
    void field_uint(const char *key, std::uint64_t value) override { prefix(key); out_ << value; }
    void field_double(const char *key, double value) override
    {
        prefix(key);
        if (std::isfinite(value))
            out_ << value;
        else
            out_ << "null";
    }
    void field_string(const char *key, const char *value) override
    {
        prefix(key);
        if (value)
            write_json_string(out_, value);
        else
            out_ << "null";
    }
    void field_null(const char *key) override { prefix(key); out_ << "null"; }

    void begin_object(const char *key = nullptr) override { begin(key, '{'); }
    void end_object() override { end('}'); }
    void begin_array(const char *key) override { begin(key, '['); }
    void end_array() override { end(']'); }

  private:
    void prefix(const char *key)
    {
        if (!first_)
            out_ << ',';
        first_ = false;
        if (key)
        {
            write_json_string(out_, key);
            out_ << ':';
        }
    }

    void begin(const char *key, char delimiter)
    {
        prefix(key);
        out_ << delimiter;
        first_ = true;
    }

    void end(char delimiter)
    {
        // The closed value already occupies an entry in the enclosing container.
        first_ = false;
        out_ << delimiter;
    }

    std::ostream &out_;
    bool first_ = true;
};

void write_json_spec(JsonDiagWriter &out, const char *key, PortSpec spec)
{
    out.begin_object(key);
    out.field_uint("rate", static_cast<std::uint32_t>(spec.bandwidth));
    out.field_uint("channels", spec.channels);
    out.field_string("format", format_name(spec.format));
    out.end_object();
}

void write_json_ports(JsonDiagWriter &out, const char *key, View<const PortSpec> ports)
{
    out.begin_array(key);
    for (std::size_t i = 0; i < ports.size(); ++i)
        write_json_spec(out, nullptr, ports[i]);
    out.end_array();
}

void write_json_node(JsonDiagWriter &out, NodeId id, const Node &node, bool in_plan, bool paused,
                     NodeInspectHook inspect_node, void *context)
{
    out.begin_object();
    out.field_uint("id", id.node());
    out.field_string("type", node.type_name());
    out.field_bool("in_plan", in_plan);
    out.field_bool("paused", paused);
    write_json_ports(out, "inputs", node.inputs());
    write_json_ports(out, "outputs", node.outputs());
    node.inspect(out);
    if (inspect_node)
        inspect_node(id, out, context);
    out.end_object();
}

void write_json_backend(JsonDiagWriter &out, const Backend &backend, NodeId endpoint)
{
    const auto *active = dynamic_cast<const ActiveBackend *>(&backend);
    using State = ActiveBackend::State;
    const auto state = active ? active->state() : (backend.running() ? State::Running : State::Stopped);
    const auto draining = active && state == State::Stopping && active->drains_on_stop();
    const auto async = active && active->is_async();
    const auto error = backend.last_error();
    out.begin_object();
    out.field_string("type", backend.type_name());
    if (endpoint)
        out.field_uint("node", endpoint.node());
    else
        out.field_null("node");
    out.field_string("state", draining ? "Draining" : state_name(state));
    out.field_string("error", ret_code_name(error.code()));
    out.field_string("error_message", error.what());
    write_json_spec(out, "device", backend.device_spec());
    out.field_uint("max_frames", backend.device_max_frames());
    out.field_bool("fir", backend.uses_resampler());
    out.field_bool("async", async);
    out.field_bool("active", active != nullptr);
    out.field_bool("channel_map", backend.uses_channel_map());
    if (async)
    {
        const auto drift = active->drift_ppm();
        if (std::isfinite(drift))
            out.field_double("drift_ppm", drift);
    }
    backend.inspect(out);
    out.end_object();
}

void write_json_port(JsonDiagWriter &out, const char *key, NodeId port)
{
    out.begin_array(key);
    out.field_uint(nullptr, port.node());
    out.field_uint(nullptr, port.port());
    out.end_array();
}

} // namespace

std::string aereborn::dump_json(const Engine &engine, View<const Backend *const> backends,
                               DiagScope scope, NodeInspectHook inspect_node, void *context)
{
    const bool draft = scope == DiagScope::Draft;
    const auto plan = engine.plan_nodes();
    const auto committed_connections = engine.plan_connections();
    const auto draft_connections = draft ? engine.draft_connections() : std::vector<Connection>{};
    const auto connections = draft ? View<const Connection>{draft_connections.data(), draft_connections.size()}
                                   : committed_connections;
    std::set<const Node *> plan_nodes;
    std::set<ConnId> plan_connections;
    if (draft)
        for (const auto &connection : committed_connections)
            plan_connections.insert(connection.id);

    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::boolalpha << std::setprecision(std::numeric_limits<float>::max_digits10);
    JsonDiagWriter writer(out);
    writer.begin_object();
    writer.field_uint("version", 1);
    writer.begin_object("engine");
    writer.field_string("state", state_name(engine.state()));
    writer.field_uint("period_ms", static_cast<std::uint32_t>(engine.block_period()));
    writer.field_uint("plan", engine.plan_generation());
    writer.field_uint("tick", engine.tick_position());
    writer.field_uint("tick_us", engine.last_tick_us());
    writer.field_uint("missed_periods", engine.missed_periods());
    writer.field_bool("dirty", engine.dirty());
    writer.end_object();

    writer.begin_array("plan_order");
    for (std::size_t i = 0; i < plan.size(); ++i)
    {
        if (draft)
            plan_nodes.insert(&engine.plan_node_at(i));
        writer.field_uint(nullptr, plan[i].node());
    }
    writer.end_array();

    writer.begin_array("nodes");
    std::map<const Node *, NodeId> endpoint_ids;
    const auto draft_ids = draft ? engine.draft_nodes() : std::vector<NodeId>{};
    const auto node_count = draft ? draft_ids.size() : plan.size();
    for (std::size_t i = 0; i < node_count; ++i)
    {
        const auto id = draft ? draft_ids[i] : plan[i];
        const auto *node = draft ? engine.node(id) : &engine.plan_node_at(i);
        if (!backends.empty())
            endpoint_ids.emplace(node, id);
        write_json_node(writer, id, *node, !draft || plan_nodes.count(node) != 0,
                        draft && engine.paused(id), inspect_node, context);
    }
    writer.end_array();

    writer.begin_array("connections");
    for (const auto &connection : connections)
    {
        writer.begin_object();
        writer.field_uint("id", connection.id.value);
        write_json_port(writer, "from", connection.from);
        write_json_port(writer, "to", connection.to);
        writer.field_bool("in_plan", !draft || plan_connections.count(connection.id) != 0);
        writer.end_object();
    }
    writer.end_array();

    writer.begin_array("backends");
    for (const auto *backend : backends)
    {
        if (!backend)
            continue;
        const auto found = endpoint_ids.find(backend->endpoint_node());
        write_json_backend(writer, *backend, found == endpoint_ids.end() ? NodeId{} : found->second);
    }
    writer.end_array();
    writer.end_object();
    out << '\n';
    return out.str();
}
