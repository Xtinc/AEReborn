#include "diag_service.h"

#include "core/audio_message.h"
#include "core/command_queue.h"
#include "diag/diag_commands.h"
#include "diag/diag_protocol.h"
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
#include <locale>
#include <memory>
#include <sstream>
#include <string>
#include <utility>

using namespace aereborn;
namespace meter = aereborn::meter_command;
namespace control = aereborn::control_command;

#if defined(__linux__)
constexpr bool reuse_address = true;
#else
constexpr bool reuse_address = false;
#endif

constexpr std::size_t max_sessions = 8;
constexpr auto accept_retry_delay = std::chrono::milliseconds(100);

struct DiagService::Session : std::enable_shared_from_this<Session>
{
    Session(DiagService &server, asio::ip::tcp::socket socket)
        : server_(server), socket_(std::move(socket)), timer_(server.io_)
    {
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
                reply = server_.commands_.sync([this] { return server_.graph_.dump_json(); });
                break;
            case DiagOpcode::REQ_EXEC:
                reply = server_.commands_.sync([this] { return server_.execute_control(body_); });
                break;
            case DiagOpcode::REQ_EXEC_NAMED:
                reply = server_.commands_.sync([this] {
                    if (body_.size() < 2)
                        throw Error(RetCode::EPARAM, "missing name length");
                    const auto *bytes = reinterpret_cast<const std::uint8_t *>(body_.data());
                    const std::size_t offset = 2 + (static_cast<std::size_t>(bytes[0]) << 8) + bytes[1];
                    if (offset >= body_.size())
                        throw Error(RetCode::EPARAM, "missing name or command");
                    const auto id = server_.graph_.lookup(body_.substr(2, offset - 2));
                    return server_.execute_control(body_.substr(offset), id);
                });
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

DiagService::DiagService(CommandQueue &commands, GraphService &graph, std::uint16_t port)
    : commands_(commands), graph_(graph), meters_(graph), io_(1),
      acceptor_(io_, asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), port), reuse_address),
      accept_retry_timer_(io_), port_(acceptor_.local_endpoint().port())
{
    start_accept();
    worker_ = std::thread(&DiagService::run, this);
    AUDIO_INFO_PRINT("diag server listening on 127.0.0.1:%u", static_cast<unsigned>(port_));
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
    while (!io_.stopped())
    {
        try
        {
            io_.run();
        }
        catch (const std::exception &error)
        {
            AUDIO_ERROR_PRINT("diag handler failed: %s", error.what());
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
            // Keep accepting even if the new session fails to allocate.
            start_accept();
            if (!error && session_count_ < max_sessions)
                std::make_shared<Session>(*this, std::move(socket))->read_first_byte();
            return;
        }
        if (error == asio::error::bad_descriptor || error == asio::error::invalid_argument ||
            error == asio::error::not_socket)
        {
            AUDIO_ERROR_PRINT("diag accept stopped: %s", error.message().c_str());
            return;
        }
        AUDIO_ERROR_PRINT("diag accept failed: %s", error.message().c_str());
        accept_retry_timer_.expires_after(accept_retry_delay);
        accept_retry_timer_.async_wait([this](const asio::error_code &timer_error) {
            if (!timer_error && acceptor_.is_open())
                start_accept();
        });
    });
}

std::string DiagService::execute_control(const std::string &command, NodeId named)
{
    // Everything after the first separator is part of the exact name.
    constexpr auto prefix_size = sizeof(control::find_prefix) - 1;
    if (!named && command.compare(0, prefix_size, control::find_prefix) == 0)
        return id_reply(graph_.lookup(command.substr(prefix_size)));

    std::istringstream input(command);
    input.imbue(std::locale::classic());
    std::string verb;
    if (!(input >> verb))
        throw Error(RetCode::EPARAM, "unknown control command");

    std::string target;
    if (!named)
        input >> target;
    const auto check_end = [&] {
        std::string extra;
        if (!input || input >> extra)
            throw Error(RetCode::EPARAM, "invalid control command arguments");
    };
    const auto checked_target = [&] {
        check_end();
        const auto id = named ? named : parse_diag_node_id(target);
        if (!id)
            throw Error(RetCode::EPARAM, "invalid node ID");
        return id;
    };

    if (verb == meter::detach)
    {
        if (target == meter::all)
        {
            check_end();
            return meters_.detach_all();
        }
        return meters_.detach(checked_target());
    }
    if (verb == meter::reset)
    {
        graph_.node<Meter>(checked_target()).reset_hold();
        return meter::ok;
    }

    if (verb == control::gain)
    {
        std::string value_text;
        input >> value_text;
        const auto id = checked_target();
        float gain = 0.0f;
        if (!parse_diag_float(value_text, gain))
            throw Error(RetCode::EPARAM, "invalid gain value");
        graph_.node<Matrix>(id).set_gain(gain);
        return control::ok;
    }

    const auto mute_state = [](const std::string &text) {
        bool muted;
        if (!control::parse_switch(text, muted))
            throw Error(RetCode::EPARAM, "invalid mute state");
        return muted;
    };

    const auto checked_port = [&](const std::string &text, bool is_input) {
        const auto id = checked_target();
        std::size_t port = 0;
        const auto result = parse_diag_port(text, port);
        if (!result)
            throw Error(result, result == RetCode::EPARAM
                                    ? (is_input ? "invalid input port" : "invalid output port")
                                    : result.what());
        return id[port];
    };
    if (verb == meter::attach)
    {
        std::string port;
        input >> port;
        return meters_.attach(checked_port(port, false));
    }
    if (verb == control::imute || verb == control::omute)
    {
        const bool is_input = verb == control::imute;
        std::string port_text, state_text;
        input >> port_text >> state_text;
        const auto port = checked_port(port_text, is_input);
        const bool muted = mute_state(state_text);
        if (is_input)
            graph_.set_imute(port, muted);
        else
            graph_.set_omute(port, muted);
        return control::ok;
    }

    if (verb == control::net_mute)
    {
        std::string session, gateway, token_text, state_text;
        input >> session >> gateway >> token_text >> state_text;
        const auto id = checked_target();
        std::uint8_t token = 0;
        if (!parse_diag_token(token_text, token))
            throw Error(RetCode::EPARAM, "invalid send token");
        const bool muted = mute_state(state_text);
        const NetSourceId source{session == control::wildcard ? std::string{} : session,
                                 gateway == control::wildcard ? std::string{} : gateway, token};
        NetService::set_muted(graph_, id, source, muted);
        return control::ok;
    }

    if (verb == control::net_add || verb == control::net_remove)
    {
        std::string ip, port_text, token_text;
        input >> ip >> port_text >> token_text;
        const auto id = checked_target();
        std::uint16_t port = 0;
        if (!parse_diag_u16_port(port_text, port))
            throw Error(RetCode::EPARAM, "invalid destination port");
        std::uint8_t token = 0;
        if (!parse_diag_token(token_text, token))
            throw Error(RetCode::EPARAM, "invalid receive token");
        const NetDestination destination{ip, port, token};
        if (verb == control::net_add)
            NetService::add_destination(graph_, id, destination);
        else
            NetService::remove_destination(graph_, id, destination);
        return control::ok;
    }

    if (verb == control::net_clear)
    {
        const auto id = checked_target();
        NetService::clear_destinations(graph_, id);
        return control::ok;
    }

    if (verb == control::play || verb == control::stop_play)
    {
        const bool play = verb == control::play;
        int repeat = 0;
        bool high_priority = false;
        float gain = 1.0f;
        if (play)
        {
            std::string repeat_text, high_text, gain_text;
            input >> repeat_text >> high_text >> gain_text;
            if (!parse_diag_int(repeat_text, repeat) || !control::parse_switch(high_text, high_priority) ||
                !parse_diag_float(gain_text, gain))
                throw Error(RetCode::EPARAM, "invalid playback arguments");
        }

        // Consume exactly one separator. All remaining bytes belong to the path, except NUL is invalid.
        std::string path;
        if (!input.eof() && (input.get() != ' ' || !std::getline(input, path, '\0') || !input.eof()))
            throw Error(RetCode::EPARAM, "invalid path");
        const auto id = checked_target();
        if (play)
            PlayerService::play(graph_, id, path, repeat, high_priority, gain);
        else
            PlayerService::stop_play(graph_, id, path);
        return control::ok;
    }

    throw Error(RetCode::EPARAM, "unknown control command");
}
