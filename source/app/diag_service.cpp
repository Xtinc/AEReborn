#include "diag_service.h"
#include "audio_center.h"

#include "diag/diag_commands.h"
#include "diag/graph_diagnostics.h"
#include "diag/diag_transport.h"
#include "graph_service.h"
#include "net_service.h"
#include "player_service.h"
#include "plugins/dsp_nodes.h"
#include <asio/read.hpp>
#include <asio/steady_timer.hpp>
#include <asio/write.hpp>
#include <array>
#include <cassert>
#include <chrono>
#include <exception>
#include <iterator>
#include <locale>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <utility>

using namespace aereborn;
namespace meter = aereborn::meter_command;
namespace control = aereborn::control_command;

constexpr std::size_t max_sessions = 8;
constexpr auto accept_retry_delay = std::chrono::milliseconds(100);

struct DiagService::Session : std::enable_shared_from_this<Session>
{
    Session(DiagService &server, asio::ip::tcp::socket socket)
        : server_(server), socket_(std::move(socket)), timer_(server.io_)
    {
        asio::error_code ignored;
        socket_.set_option(asio::socket_base::keep_alive(true), ignored);
        ++server_.session_count_;
    }

    ~Session() { --server_.session_count_; }

    // Each pending read or write owns its session. Ending the chain closes the socket.
    auto on_transfer(void (Session::*next)())
    {
        return [self = shared_from_this(), next](const asio::error_code &error, std::size_t) {
            if (!error && self->socket_.is_open())
                ((*self).*next)();
        };
    }

    void cancel_deadline() noexcept
    {
        // An expired wait already queued for dispatch can no longer be cancelled.
        ++deadline_;
        timer_.cancel();
    }

    void start_deadline()
    {
        timer_.expires_after(diag_io_timeout);
        std::weak_ptr<Session> session = shared_from_this();
        timer_.async_wait([session, deadline = deadline_](const asio::error_code &error) {
            if (error)
                return;
            const auto self = session.lock();
            if (self && self->deadline_ == deadline)
            {
                asio::error_code ignored;
                self->socket_.close(ignored);
            }
        });
    }

    // Interactive clients may be idle indefinitely. Only time out partial frames and blocked writes.
    void read_first_byte()
    {
        socket_.async_read_some(asio::buffer(header_.data(), 1), on_transfer(&Session::read_header));
    }

    void read_header()
    {
        if (header_[0] != 'A')
            return;
        start_deadline();
        asio::async_read(socket_, asio::buffer(header_.data() + 1, diag_header_size - 1),
                         on_transfer(&Session::read_payload));
    }

    void read_payload()
    {
        if (!decode_diag_header(header_.data(), request_) || request_.payload_len > diag_request_limit(request_.opcode))
            return;
        if (!request_.payload_len)
            return process_request();
        body_.resize(request_.payload_len);
        asio::async_read(socket_, asio::buffer(body_), on_transfer(&Session::process_request));
    }

    void process_request()
    {
        cancel_deadline();
        std::string reply;
        try
        {
            switch (request_.opcode)
            {
            case DiagOpcode::REQ_DUMP:
                if (request_.payload_len)
                    return respond(DiagOpcode::RESP_ERR, "EPARAM REQ_DUMP expects empty payload");
                reply = server_.center_.commands.sync([this] { return server_.center_.dump_json(); });
                break;
            case DiagOpcode::REQ_EXEC:
                reply = server_.center_.commands.sync([this] { return server_.execute_control(body_); });
                break;
            case DiagOpcode::REQ_EXEC_NAMED:
                reply = server_.center_.commands.sync([this] { return server_.execute_named_control(body_); });
                break;
            default:
                return respond(DiagOpcode::RESP_ERR, "EPARAM unknown opcode");
            }
        }
        catch (const Error &error)
        {
            return respond(DiagOpcode::RESP_ERR, std::string(ret_code_name(error.code())) + " " + error.what());
        }
        catch (...)
        {
            return respond(DiagOpcode::RESP_ERR, request_.opcode == DiagOpcode::REQ_DUMP ?
                           "FAILED dump failed" : "FAILED control command failed");
        }
        respond(DiagOpcode::RESP_OK, std::move(reply));
    }

    void respond(DiagOpcode opcode, std::string response)
    {
        if (response.size() > diag_max_response_bytes)
        {
            response = opcode == DiagOpcode::RESP_OK ? "TOOLARGE snapshot exceeds protocol limit" :
                                                       "TOOLARGE response exceeds protocol limit";
            opcode = DiagOpcode::RESP_ERR;
        }
        body_ = std::move(response);
        encode_diag_header(header_.data(), opcode, static_cast<std::uint32_t>(body_.size()));
        start_deadline();
        const std::array<asio::const_buffer, 2> buffers{{asio::buffer(header_), asio::buffer(body_)}};
        asio::async_write(socket_, buffers, on_transfer(&Session::finish_response));
    }

    void finish_response()
    {
        cancel_deadline();
        std::string{}.swap(body_); // Release large snapshots before an indefinite idle wait.
        read_first_byte();
    }

    DiagService &server_;
    asio::ip::tcp::socket socket_;
    asio::steady_timer timer_;
    std::array<std::uint8_t, diag_header_size> header_{};
    DiagHeader request_;
    std::string body_;
    std::uint64_t deadline_ = 0;
};

static asio::ip::address_v4 parse_bind_address(const std::string &ip)
{
    if (ip == "0.0.0.0")
        return asio::ip::address_v4::any();
    asio::ip::address_v4 address;
    if (!parse_diag_target(ip, address))
        throw Error(RetCode::EPARAM);
    return address;
}

DiagService::DiagService(AudioCenter &center, const std::string &bind_ip, std::uint16_t port)
try
    : center_(center), meters_(*center.graph), io_(1),
      acceptor_(io_, asio::ip::tcp::endpoint(parse_bind_address(bind_ip), port), diag_reuse_address),
      accept_retry_timer_(io_), port_(acceptor_.local_endpoint().port())
{
    start_accept();
    worker_ = std::thread(&DiagService::run, this);
}
catch (const asio::system_error &error)
{
    throw Error(RetCode::IOFAILED, error.what());
}

DiagService::~DiagService() noexcept
{
    assert(!center_.commands.on_thread() && worker_.get_id() != std::this_thread::get_id());
    io_.stop();
    worker_.join();
    // The io_context destructor releases pending handlers and their session references.
}

void DiagService::run() noexcept
{
    while (!io_.stopped())
    {
        try
        {
            io_.run();
        }
        catch (const std::exception &error)
        {
            center_.journal.record(JournalLevel::Error, "diag", {}, RetCode::FAILED, "handler: %s", error.what());
        }
    }
}

void DiagService::start_accept()
{
    acceptor_.async_accept([this](const asio::error_code &error, asio::ip::tcp::socket socket) {
        if (error == asio::error::operation_aborted || !acceptor_.is_open())
            return;
        if (!error || error == asio::error::connection_aborted || error == asio::error::try_again ||
            error == asio::error::would_block || error == asio::error::interrupted)
        {
            if (!error)
                accept_failed_ = false;
            // Keep accepting even if the new session fails to allocate.
            start_accept();
            if (!error && session_count_ < max_sessions)
                std::make_shared<Session>(*this, std::move(socket))->read_first_byte();
            return;
        }
        if (error == asio::error::bad_descriptor || error == asio::error::invalid_argument ||
            error == asio::error::not_socket)
        {
            center_.journal.record(JournalLevel::Error, "diag", {}, RetCode::IOFAILED, "accept stopped: %d", error.value());
            return;
        }
        if (!accept_failed_)
            center_.journal.record(JournalLevel::Error, "diag", {}, RetCode::IOFAILED, "accept failed: %d", error.value());
        accept_failed_ = true;
        accept_retry_timer_.expires_after(accept_retry_delay);
        accept_retry_timer_.async_wait([this](const asio::error_code &timer_error) {
            if (!timer_error && acceptor_.is_open())
                start_accept();
        });
    });
}

std::string DiagService::execute_named_control(const std::string &payload)
{
    if (payload.size() < 2)
        throw Error(RetCode::EPARAM, "missing name length");
    const auto *bytes = reinterpret_cast<const std::uint8_t *>(payload.data());
    const std::size_t offset = 2 + (static_cast<std::size_t>(bytes[0]) << 8) + bytes[1];
    if (offset >= payload.size())
        throw Error(RetCode::EPARAM, "missing name or command");
    const auto id = center_.graph->lookup(payload.substr(2, offset - 2));
    return execute_control(payload.substr(offset), id);
}

namespace
{

NodeId parse_target_id(const std::string &text)
{
    const auto id = parse_diag_node_id(text);
    if (!id)
        throw Error(RetCode::EPARAM, "invalid node ID");
    return id;
}

void require_clean_draft(const GraphService &graph)
{
    if (graph.dirty())
        throw Error(RetCode::ESTATE, "draft has uncommitted changes");
}

struct ControlParser
{
    explicit ControlParser(const std::string &command) : input(command)
    {
        input.imbue(std::locale::classic());
    }

    bool read_token(std::string &out) { return static_cast<bool>(input >> out); }

    std::string next_token()
    {
        std::string token;
        if (!(input >> token))
            throw Error(RetCode::EPARAM, "invalid control command arguments");
        return token;
    }

    void require_end()
    {
        std::string extra;
        if (input >> extra)
            throw Error(RetCode::EPARAM, "invalid control command arguments");
    }

    NodeId target(NodeId named)
    {
        return named ? named : parse_target_id(next_token());
    }

    NodeId port(bool is_input, NodeId named = {})
    {
        const auto id = target(named);
        std::size_t index;
        const auto result = parse_diag_port(next_token(), index);
        if (result == RetCode::EPARAM)
            throw Error(result, is_input ? "invalid input port" : "invalid output port");
        if (!result)
            throw Error(result);
        return id[index];
    }

    bool switch_state(const char *error)
    {
        bool enabled;
        if (!control::parse_switch(next_token(), enabled))
            throw Error(RetCode::EPARAM, error);
        return enabled;
    }

    std::string rest_path()
    {
        // Consume exactly one separator. All remaining bytes belong to the path, except NUL is invalid.
        std::string path;
        if (!input.eof() && (input.get() != ' ' || !std::getline(input, path, '\0') || !input.eof()))
            throw Error(RetCode::EPARAM, "invalid path");
        return path;
    }

    std::istringstream input;
};

// One REQ_EXEC carries the base plan and all edits. Parsing, version checks and
// publication run in a single control-queue task, with no per-session server draft.
std::string execute_commit(GraphService &graph, ControlParser &parser)
{
    std::uint64_t plan;
    if (!parse_diag_decimal(parser.next_token(), plan))
        throw Error(RetCode::EPARAM, "invalid base plan");
    require_clean_draft(graph);
    const auto current = graph.plan_generation();
    if (current != plan)
        throw Error(RetCode::ESTATE, "plan changed to " + std::to_string(current) +
                                         ". Review diff, discard and edit again.");

    std::set<NodeId> removals;
    std::map<NodeId, NodeId> links;
    std::map<NodeId, bool> pauses;
    std::string op;
    while (parser.read_token(op))
    {
        if (op == control::unlink)
        {
            if (!removals.insert(parser.port(true)).second)
                throw Error(RetCode::EPARAM, "duplicate unlink");
        }
        else if (op == control::link)
        {
            const auto from = parser.port(false);
            if (!links.emplace(parser.port(true), from).second)
                throw Error(RetCode::EPARAM, "duplicate link input");
        }
        else if (op == control::pause)
        {
            const auto node = parse_target_id(parser.next_token());
            const bool paused = parser.switch_state("invalid pause state");
            if (!pauses.emplace(node, paused).second)
                throw Error(RetCode::EPARAM, "duplicate pause");
        }
        else
            throw Error(RetCode::EPARAM, "unknown graph edit");
    }
    if (removals.empty() && links.empty() && pauses.empty())
        throw Error(RetCode::EPARAM, "empty commit");

    graph.edit_nodes([&] {
        // Only unlink explicitly selected inputs in the draft. Applying those
        // removals first avoids transient cycles when swapping routes.
        for (auto to : removals)
            graph.disconnect(to);
        for (const auto &link : links)
            graph.connect(link.second, link.first);
        for (const auto &pause : pauses)
            graph.set_paused(pause.first, pause.second);
    });
    return control::plan_prefix + std::to_string(graph.plan_generation());
}

std::string execute_net_control(GraphService &graph, const std::string &verb, ControlParser &parser, NodeId named)
{
    const auto id = parser.target(named);
    if (verb == control::net_clear)
    {
        parser.require_end();
        NetService::clear_destinations(graph, id);
        return control::ok;
    }

    const auto ip = parser.next_token();
    const auto port_text = parser.next_token();
    const auto token_text = parser.next_token();
    parser.require_end();
    std::uint16_t port = 0;
    if (!parse_diag_u16_port(port_text, port))
        throw Error(RetCode::EPARAM, "invalid destination port");
    std::uint8_t token = 0;
    if (!parse_diag_token(token_text, token))
        throw Error(RetCode::EPARAM, "invalid receive token");
    if (ip.find('\0') != std::string::npos)
        throw Error(RetCode::EPARAM, "invalid destination address");
    const ae_net_destination destination{ip.c_str(), port, token};
    if (verb == control::net_add)
        NetService::add_destination(graph, id, destination);
    else
        NetService::remove_destination(graph, id, destination);
    return control::ok;
}

std::string execute_play_control(GraphService &graph, bool play, ControlParser &parser, NodeId named)
{
    const auto id = parser.target(named);
    if (play)
    {
        int repeat = 0;
        bool high_priority = false;
        float gain = 1.0f;
        const auto repeat_text = parser.next_token();
        const auto high_text = parser.next_token();
        const auto gain_text = parser.next_token();
        if (!parse_diag_int(repeat_text, repeat) || !control::parse_switch(high_text, high_priority) ||
            !parse_diag_float(gain_text, gain))
            throw Error(RetCode::EPARAM, "invalid playback arguments");
        PlayerService::play(graph, id, parser.rest_path(), repeat, high_priority, gain);
    }
    else
        PlayerService::stop_play(graph, id, parser.rest_path());
    return control::ok;
}

} // namespace

std::string DiagService::execute_control(const std::string &command, NodeId named)
{
    auto &graph = *center_.graph;
    // Everything after the first separator is part of the exact name.
    constexpr auto prefix_size = sizeof(control::find_prefix) - 1;
    if (!named && command.compare(0, prefix_size, control::find_prefix) == 0)
        return id_reply(graph.lookup(command.substr(prefix_size)));

    ControlParser parser(command);
    std::string verb;
    if (!parser.read_token(verb))
        throw Error(RetCode::EPARAM, "unknown control command");

    if (!named && verb == control::commit)
        return execute_commit(graph, parser);
    if (!named && (verb == control::log || verb == control::log_clear))
    {
        std::string token, extra;
        std::uint64_t since = 0;
        if (parser.read_token(token) &&
            (verb == control::log_clear || !parse_diag_decimal(token, since) || parser.read_token(extra)))
            throw Error(RetCode::EPARAM, "expected log [since_seq] or log-clear");
        if (verb == control::log)
            return journal_json(center_.journal, since);
        center_.journal.clear();
        return control::ok;
    }

    if (verb == meter::detach)
    {
        if (!named)
        {
            const auto token = parser.next_token();
            parser.require_end();
            if (token == meter::all)
                return meters_.detach_all();
            return meters_.detach(parse_target_id(token));
        }
        parser.require_end();
        return meters_.detach(named);
    }
    if (verb == meter::reset)
    {
        const auto id = parser.target(named);
        parser.require_end();
        graph.node<Meter>(id).reset_hold();
        return meter::ok;
    }
    if (verb == meter::attach)
    {
        const auto from = parser.port(false, named);
        parser.require_end();
        return meters_.attach(from);
    }
    if (verb == control::gain)
    {
        const auto id = parser.target(named);
        const auto value_text = parser.next_token();
        parser.require_end();
        float gain = 0.0f;
        if (!parse_diag_float(value_text, gain))
            throw Error(RetCode::EPARAM, "invalid gain value");
        graph.set_gain(id, gain);
        return control::ok;
    }
    if (verb == control::imute || verb == control::omute)
    {
        const bool is_input = verb == control::imute;
        const auto port = parser.port(is_input, named);
        const bool muted = parser.switch_state("invalid mute state");
        parser.require_end();
        if (is_input)
            graph.set_imute(port, muted);
        else
            graph.set_omute(port, muted);
        return control::ok;
    }
    if (verb == control::net_add || verb == control::net_remove || verb == control::net_clear)
        return execute_net_control(graph, verb, parser, named);
    if (verb == control::play || verb == control::stop_play)
        return execute_play_control(graph, verb == control::play, parser, named);

    throw Error(RetCode::EPARAM, "unknown control command");
}

constexpr std::size_t max_diag_meters = 16;

DiagMeters::MeterSet::iterator DiagMeters::prune_meters(MeterSet::iterator first, MeterSet::iterator last)
{
    auto live = last;
    for (auto it = first; it != last;)
    {
        if (!graph_.find_node<Meter>(*it))
            it = diag_meters_.erase(it);
        else
        {
            if (live == last)
                live = it;
            ++it;
        }
    }
    return live;
}

std::string DiagMeters::attach(NodeId from)
{
    require_clean_draft(graph_);
    const auto spec = graph_.output_spec(from);
    if (!graph_.in_plan(from))
        throw Error(RetCode::ESTATE, "source node is not in the current plan");
    if (spec.format != SampleFormat::F32P)
        throw Error(RetCode::INVFMT, "meter requires an F32P output");
    if (diag_meters_.size() >= max_diag_meters)
    {
        prune_meters(diag_meters_.begin(), diag_meters_.end());
        if (diag_meters_.size() >= max_diag_meters)
            throw Error(RetCode::TOOLARGE,
                        "at most " + std::to_string(max_diag_meters) + " diagnostic meters can be attached");
    }

    NodeId id;
    std::string reply;
    auto rollback = make_scope_exit([&]() noexcept { diag_meters_.erase(id); });
    graph_.edit_nodes([&] {
        id = graph_.add_node(std::make_unique<Meter>(spec.bandwidth, spec.channels));
        diag_meters_.insert(id);
        reply = id_reply(id);
        graph_.connect(from, id);
    });
    rollback.dismiss();
    return reply;
}

std::string DiagMeters::detach(NodeId id)
{
    require_clean_draft(graph_);
    const auto first = diag_meters_.find(id);
    if (first == diag_meters_.end())
        throw Error(RetCode::EPARAM, "node is not a diagnostic meter");
    return remove_meters(first, std::next(first));
}

std::string DiagMeters::detach_all()
{
    require_clean_draft(graph_);
    return remove_meters(diag_meters_.begin(), diag_meters_.end());
}

std::string DiagMeters::remove_meters(MeterSet::iterator first, MeterSet::iterator last)
{
    first = prune_meters(first, last);
    const auto count = std::distance(first, last);
    auto reply = meter::count_prefix + std::to_string(count);
    if (!count)
        return reply;

    graph_.edit_nodes([&] {
        for (auto it = first; it != last; ++it)
            graph_.remove(*it);
    });
    diag_meters_.erase(first, last);
    return reply;
}
