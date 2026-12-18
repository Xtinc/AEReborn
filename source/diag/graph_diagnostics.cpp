#include "graph_diagnostics.h"
#include "diag_protocol.h"

#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <map>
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

// Read only immutable layout metadata. The clock may be updating the block views.
void write_render_plan(JsonDiagWriter &out, const RenderPlan &plan)
{
    out.begin_object("render_plan");
    out.field_uint("compile_ns", plan.compile_ns());
    out.field_uint("audio_bytes", plan.audio_bytes());
    out.field_uint("silence_bytes", plan.silence_bytes());
    out.field_uint("buffers", plan.buffer_count());
    out.begin_array("steps");
    for (std::size_t i = 0; i < plan.size(); ++i)
    {
        const auto &entry = plan.entry_at(i);
        out.begin_object();
        out.field_uint("node", entry.id.node());
        out.field_string("operation", entry.node->type_name());
        out.begin_array("inputs");
        for (std::size_t port = 0; port < entry.inputs.size(); ++port)
            out.field_uint(nullptr, plan.input_buffer(i, port));
        out.end_array();
        out.begin_array("outputs");
        for (std::size_t port = 0; port < entry.outputs.size(); ++port)
            out.field_uint(nullptr, plan.output_buffer(i, port));
        out.end_array();
        out.end_object();
    }
    out.end_array();
    out.end_object();
}

void write_spec_fields(JsonDiagWriter &out, PortSpec spec)
{
    out.field_uint("rate", static_cast<std::uint32_t>(spec.bandwidth));
    out.field_uint("channels", spec.channels);
    out.field_string("format", sample_format_name(spec.format));
}

void write_json_ports(JsonDiagWriter &out, const char *key, View<const PortSpec> ports, PortMask muted)
{
    out.begin_array(key);
    for (std::size_t i = 0; i < ports.size(); ++i)
    {
        out.begin_object();
        write_spec_fields(out, ports[i]);
        out.field_bool("muted", muted[i]);
        out.end_object();
    }
    out.end_array();
}

void write_json_node(JsonDiagWriter &out, const NodeEntry &entry, bool in_plan, bool paused,
                     NodeInspectHook inspect_node, void *context)
{
    const auto &node = *entry.node;
    out.begin_object();
    out.field_uint("id", entry.id.node());
    out.field_string("type", node.type_name());
    out.field_bool("in_plan", in_plan);
    out.field_bool("paused", paused);
    out.field_string("name", entry.name.c_str());
    write_json_ports(out, "inputs", entry.inputs, entry.input_mutes.snapshot());
    write_json_ports(out, "outputs", entry.outputs, entry.output_mutes.snapshot());
    node.inspect(out);
    if (inspect_node)
        inspect_node(entry.id, out, context);
    out.end_object();
}

void write_json_backend(JsonDiagWriter &out, const Backend &backend, NodeId endpoint)
{
    const auto async = backend.is_async();
    const auto error = backend.last_error();
    out.begin_object();
    out.field_string("type", backend.type_name());
    if (endpoint)
        out.field_uint("node", endpoint.node());
    else
        out.field_null("node");
    out.field_string("state", backend.state_name());
    out.field_string("error", ret_code_name(error.code()));
    out.field_string("error_message", error.what());
    out.begin_object("device");
    write_spec_fields(out, backend.device_spec());
    out.end_object();
    out.field_uint("max_frames", backend.device_max_frames());
    out.field_bool("fir", backend.uses_resampler());
    out.field_bool("async", async);
    out.field_bool("active", backend.is_active());
    out.field_bool("channel_map", backend.uses_channel_map());
    if (async)
    {
        const auto drift = backend.drift_ppm();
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

std::string aereborn::journal_json(const DiagJournal &journal, std::uint64_t since)
{
    std::ostringstream out;
    out.imbue(std::locale::classic());
    JsonDiagWriter writer(out);
    journal.dump_json(writer, since);
    return out.str();
}

std::string aereborn::dump_json(const Graph &graph, const Engine &engine, View<const Backend *const> backends,
                               DiagScope scope, NodeInspectHook inspect_node, void *context,
                               DiagJournal::Summary journal)
{
    const bool draft = scope == DiagScope::Draft;
    const auto *plan = engine.current_plan();
    const auto committed_connections = plan ? plan->routes() : View<const Connection>{};
    const auto draft_connections = draft ? graph.draft_connections() : std::vector<Connection>{};
    const auto connections = draft ? View<const Connection>{draft_connections.data(), draft_connections.size()}
                                   : committed_connections;

    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::boolalpha << std::setprecision(std::numeric_limits<float>::max_digits10);
    JsonDiagWriter writer(out);
    writer.begin_object();
    writer.field_uint("version", diag_snapshot_version);
    writer.begin_object("engine");
    writer.field_string("state", state_name(engine.state()));
    writer.field_uint("period_ms", static_cast<std::uint32_t>(engine.block_period()));
    writer.field_uint("plan", engine.plan_generation());
    writer.field_uint("tick", engine.tick_position());
    writer.field_uint("tick_us", engine.last_tick_us());
    writer.field_uint("missed_periods", engine.missed_periods());
    writer.field_bool("dirty", graph.dirty());
    writer.field_uint("journal_seq", journal.seq);
    writer.field_uint("journal_errors", journal.errors);
    writer.end_object();

    writer.begin_array("nodes");
    std::map<const Node *, NodeId> endpoint_ids;
    const auto draft_ids = draft ? graph.draft_nodes() : std::vector<NodeId>{};
    const auto node_count = draft ? draft_ids.size() : (plan ? plan->size() : 0);
    for (std::size_t i = 0; i < node_count; ++i)
    {
        const auto &entry = draft ? graph.entry(draft_ids[i]) : plan->entry_at(i);
        const auto id = entry.id;
        if (!backends.empty())
            endpoint_ids.emplace(entry.node.get(), id);
        write_json_node(writer, entry, !draft || (plan && plan->find(id) == &entry),
                        draft && graph.paused(id), inspect_node, context);
    }
    writer.end_array();

    writer.begin_array("connections");
    // Both route lists are ordered by connection ID.
    std::size_t committed = 0;
    for (const auto &connection : connections)
    {
        while (committed < committed_connections.size() && committed_connections[committed].id < connection.id)
            ++committed;
        writer.begin_object();
        writer.field_uint("id", connection.id.value);
        write_json_port(writer, "from", connection.from);
        write_json_port(writer, "to", connection.to);
        writer.field_bool("in_plan", committed < committed_connections.size() &&
                                         committed_connections[committed].id == connection.id);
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
    if (plan)
        write_render_plan(writer, *plan);
    writer.end_object();
    out << '\n';
    return out.str();
}
