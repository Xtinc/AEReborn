#include "diag_service.h"

#include "diag_command_args.h"
#include "core/audio_message.h"
#include "core/command_queue.h"
#include "diag/diag_protocol.h"
#include "graph_service.h"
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
#include <sstream>
#include <string>
#include <utility>

using namespace aereborn;

constexpr std::size_t max_sessions = 8;
constexpr std::size_t max_diag_meters = 16;
constexpr auto io_timeout = std::chrono::seconds(5);

struct DiagService::Session : std::enable_shared_from_this<Session>
{
    Session(DiagService &server, asio::ip::tcp::socket socket)
        : server_(server), socket_(std::move(socket)), timer_(server.io_)
    {
    }

    auto on_transfer(void (Session::*next)())
    {
        return [self = shared_from_this(), next](const asio::error_code &error, std::size_t) {
            // A completion queued before close() may still report success.
            if (!self->socket_.is_open())
                return;
            if (error)
                self->finish();
            else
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
        timer_.expires_after(io_timeout);
        timer_.async_wait([self = shared_from_this(), deadline = deadline_](const asio::error_code &error) {
            if (!error && self->deadline_ == deadline)
                self->finish();
        });
    }

    void close() noexcept
    {
        cancel_deadline();
        asio::error_code ignored;
        socket_.close(ignored);
    }

    void finish() noexcept
    {
        close();
        server_.sessions_.erase(shared_from_this());
    }

    void read_first_byte()
    {
        socket_.async_read_some(asio::buffer(req_header_.data(), 1), on_transfer(&Session::read_header));
    }

    void read_header()
    {
        if (req_header_[0] != 'A')
            return finish();
        start_deadline();
        asio::async_read(socket_, asio::buffer(req_header_.data() + 1, diag_header_size - 1),
                         on_transfer(&Session::read_payload));
    }

    void read_payload()
    {
        if (!decode_diag_header(req_header_.data(), request_) || request_.payload_len > payload_.size())
            return finish();
        if (request_.payload_len == 0)
            return process_request();
        asio::async_read(socket_, asio::buffer(payload_.data(), request_.payload_len),
                         on_transfer(&Session::process_request));
    }

    void process_request()
    {
        cancel_deadline();
        switch (request_.opcode)
        {
        case DiagOpcode::REQ_DUMP:
            if (request_.payload_len != 0)
                return respond(DiagOpcode::RESP_ERR, "EPARAM REQ_DUMP expects empty payload");
            return run_request([this] { return server_.graph_.dump_json(); }, "FAILED dump failed");
        case DiagOpcode::REQ_EXEC:
            return run_request([this] {
                return server_.execute(std::string(payload_.data(), request_.payload_len));
            }, "FAILED control command failed");
        default:
            return respond(DiagOpcode::RESP_ERR, "EPARAM unknown opcode");
        }
    }

    template <class Run> void run_request(Run run, const char *failure)
    {
        std::string reply;
        try
        {
            reply = server_.commands_.sync(std::move(run));
        }
        catch (const Error &error)
        {
            return respond(DiagOpcode::RESP_ERR, std::string(ret_code_name(error.code())) + " " + error.what());
        }
        catch (...)
        {
            return respond(DiagOpcode::RESP_ERR, failure);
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
        response_ = std::move(response);
        encode_diag_header(resp_header_.data(), opcode, static_cast<std::uint32_t>(response_.size()));
        start_deadline();
        const std::array<asio::const_buffer, 2> buffers{{asio::buffer(resp_header_), asio::buffer(response_)}};
        asio::async_write(socket_, buffers, on_transfer(&Session::finish_response));
    }

    void finish_response()
    {
        cancel_deadline();
        response_ = std::string{};
        read_first_byte();
    }

    DiagService &server_;
    asio::ip::tcp::socket socket_;
    asio::steady_timer timer_;
    std::array<std::uint8_t, diag_header_size> req_header_{};
    std::array<std::uint8_t, diag_header_size> resp_header_{};
    DiagHeader request_;
    std::array<char, diag_max_request_bytes> payload_;
    std::string response_;
    std::uint64_t deadline_ = 0;
};

std::string DiagService::execute(const std::string &command)
{
    assert(commands_.on_thread());
    std::istringstream input(command);
    input.imbue(std::locale::classic());
    std::string verb, target, port, extra;
    input >> verb >> target >> port >> extra;
    const bool attaching = verb == "meter", detaching = verb == "unmeter";
    if (!attaching && !detaching && verb != "meter-reset")
        throw Error(RetCode::EPARAM, "unknown control command");
    if (target.empty() || !extra.empty() || (attaching ? port.empty() : !port.empty()))
        throw Error(RetCode::EPARAM, "invalid control command arguments");
    if (detaching && target == "all")
        return detach_all_meters();

    const auto id = parse_diag_node_id(target);
    if (!id)
        throw Error(RetCode::EPARAM, "invalid node ID");
    if (attaching)
    {
        std::size_t index = 0;
        const auto result = parse_diag_output_port(port, index);
        if (!result)
            throw Error(result, result == RetCode::EPARAM ? "invalid output port" : result.what());
        return attach_meter(id[index]);
    }
    if (detaching)
        return detach_meter(id);

    graph_.node<Meter>(id).reset_hold();
    return "ok";
}

void DiagService::require_clean_draft() const
{
    if (graph_.dirty())
        throw Error(RetCode::ESTATE, "draft has uncommitted changes");
}

DiagService::MeterSet::iterator DiagService::prune_meters(MeterSet::iterator first, MeterSet::iterator last)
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

std::string DiagService::attach_meter(NodeId from)
{
    require_clean_draft();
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

    const auto id = graph_.add_node(std::make_unique<Meter>(spec.bandwidth, spec.channels));
    auto rollback = make_scope_exit([&]() noexcept {
        diag_meters_.erase(id);
        graph_.remove(id);
    });
    // Reserve ownership and the reply before publishing the new node.
    diag_meters_.insert(id);
    auto reply = "id=" + std::to_string(id.node());
    graph_.connect(from, id);
    graph_.commit();
    rollback.dismiss();
    return reply;
}

std::string DiagService::detach_meter(NodeId id)
{
    require_clean_draft();
    const auto first = diag_meters_.find(id);
    if (first == diag_meters_.end())
        throw Error(RetCode::EPARAM, "node is not a diagnostic meter");
    return remove_meters(first, std::next(first));
}

std::string DiagService::detach_all_meters()
{
    require_clean_draft();
    return remove_meters(diag_meters_.begin(), diag_meters_.end());
}

std::string DiagService::remove_meters(MeterSet::iterator first, MeterSet::iterator last)
{
    first = prune_meters(first, last);
    const auto count = std::distance(first, last);
    auto reply = "removed=" + std::to_string(count);
    if (!count)
        return reply;

    for (auto it = first; it != last; ++it)
        graph_.remove(*it);
    graph_.commit();
    diag_meters_.erase(first, last);
    return reply;
}

DiagService::DiagService(CommandQueue &commands, GraphService &graph)
    : commands_(commands), graph_(graph), io_(1),
      acceptor_(io_, asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), 0))
{
    const auto port = acceptor_.local_endpoint().port();
    start_accept();
    worker_ = std::thread(&DiagService::run, this);
    AUDIO_INFO_PRINT("diag server listening on 127.0.0.1:%u", static_cast<unsigned>(port));
}

DiagService::~DiagService() noexcept
{
    assert(!commands_.on_thread() && worker_.get_id() != std::this_thread::get_id());
    io_.stop();
    worker_.join();
    // The io_context destructor releases pending handlers and their session references.
}

void DiagService::run() noexcept
{
    try
    {
        io_.run();
    }
    catch (const std::exception &error)
    {
        AUDIO_ERROR_PRINT("diag event loop failed: %s", error.what());
        close_connections();
    }
}

void DiagService::start_accept()
{
    acceptor_.async_accept([this](const asio::error_code &error, asio::ip::tcp::socket socket) {
        if (!acceptor_.is_open())
            return;
        if (!error && sessions_.size() < max_sessions)
        {
            auto session = std::make_shared<Session>(*this, std::move(socket));
            sessions_.insert(session);
            session->read_first_byte();
        }
        start_accept();
    });
}

void DiagService::close_connections() noexcept
{
    asio::error_code ignored;
    acceptor_.close(ignored);
    for (const auto &session : sessions_)
        session->close();
    sessions_.clear();
}
