#include "diag_transport.h"

#include "core/audio_primitives.h"
#include "core/audio_types.h"
#include "net/net_protocol.h"
#include <asio/read.hpp>
#include <asio/write.hpp>
#include <array>
#include <utility>

using namespace aereborn;

template <class Start> RetCode DiagTransport::transfer(Deadline deadline, Start start, std::string &detail)
{
    asio::error_code result;
    io_.restart();
    start([&](const asio::error_code &error, auto...) { result = error; });
    io_.run_until(deadline);
    if (!io_.stopped())
    {
        disconnect();
        io_.run(); // Complete cancellation before the handler and its buffers leave scope.
        detail = "control request timed out";
        return RetCode::TIMEOUT;
    }
    if (result)
    {
        disconnect();
        detail = result.message();
        return RetCode::IOFAILED;
    }
    return RetCode::OK;
}

bool aereborn::parse_diag_target(const std::string &ip, asio::ip::address_v4 &address) noexcept
{
    address = asio::ip::address_v4::loopback();
    return ip.empty() || parse_unicast_ipv4(ip, address);
}

RetCode DiagTransport::connect(const std::string &ip, std::uint16_t port, std::string &detail)
{
    asio::ip::address_v4 address;
    if (!port || !parse_diag_target(ip, address))
    {
        detail = port ? "expected a unicast IPv4 address" : "port must be nonzero";
        return RetCode::EPARAM;
    }
    return connect({address, port}, detail);
}

RetCode DiagTransport::connect(const asio::ip::tcp::endpoint &target, std::string &detail)
{
    disconnect();
    const auto result = transfer(std::chrono::steady_clock::now() + diag_io_timeout, [&](auto complete) {
        socket_.async_connect(target, complete);
    }, detail);
    if (result)
    {
        asio::error_code error;
        socket_.non_blocking(true, error);
        if (error)
        {
            disconnect();
            detail = error.message();
            return RetCode::IOFAILED;
        }
        socket_.set_option(asio::socket_base::keep_alive(true), error);
        detail.clear();
        port_ = target.port();
    }
    return result;
}

void DiagTransport::disconnect() noexcept
{
    asio::error_code ignored;
    socket_.close(ignored);
    port_ = 0;
}

void DiagTransport::check_idle() noexcept
{
    // There are no unsolicited frames. EOF, an error or unexpected data ends this session.
    char byte;
    asio::error_code error;
    socket_.receive(asio::buffer(&byte, 1), asio::socket_base::message_peek, error);
    if (error != asio::error::would_block && error != asio::error::try_again)
        disconnect();
}

RetCode DiagTransport::exec_named(const std::string &name, const std::string &command,
                                  std::string &reply, std::string &detail)
{
    const auto status = validate_node_name(name);
    if (!status)
    {
        detail = "invalid node name";
        return status;
    }
    std::string payload;
    payload.reserve(2 + name.size() + command.size());
    payload.push_back(static_cast<char>(name.size() >> 8));
    payload.push_back(static_cast<char>(name.size() & 0xff));
    payload += name;
    payload += command;
    return exchange(DiagOpcode::REQ_EXEC_NAMED, payload, reply, detail);
}

RetCode DiagTransport::exchange(DiagOpcode opcode, const std::string &request, std::string &reply, std::string &detail)
{
    if (port_ == 0)
    {
        detail = "not connected";
        return RetCode::ESTATE;
    }
    if (request.size() > diag_request_limit(opcode))
    {
        detail = "request exceeds protocol limit";
        return RetCode::TOOLARGE;
    }

    const auto deadline = std::chrono::steady_clock::now() + diag_io_timeout;
    std::array<std::uint8_t, diag_header_size> bytes;
    encode_diag_header(bytes.data(), opcode, static_cast<std::uint32_t>(request.size()));
    const std::array<asio::const_buffer, 2> buffers{{asio::buffer(bytes), asio::buffer(request)}};
    const auto sent = transfer(deadline, [&](auto complete) {
        asio::async_write(socket_, buffers, complete);
    }, detail);
    if (!sent)
        return sent;

    const auto read = [&](asio::mutable_buffer buffer) {
        return transfer(deadline, [&](auto complete) {
            asio::async_read(socket_, buffer, complete);
        }, detail);
    };
    const auto received = read(asio::buffer(bytes));
    if (!received)
        return received;

    DiagHeader header;
    if (!decode_diag_header(bytes.data(), header) ||
        (header.opcode != DiagOpcode::RESP_OK && header.opcode != DiagOpcode::RESP_ERR))
    {
        disconnect();
        detail = "invalid response header";
        return RetCode::IOFAILED;
    }
    if (header.payload_len > diag_max_response_bytes)
    {
        disconnect();
        detail = "response exceeds 16 MiB";
        return RetCode::IOFAILED;
    }

    std::string body(header.payload_len, '\0');
    if (!body.empty())
    {
        const auto read_body = read(asio::buffer(&body[0], body.size()));
        if (!read_body)
            return read_body;
    }
    if (header.opcode == DiagOpcode::RESP_ERR)
    {
        const auto space = body.find(' ');
        const auto code = parse_error_code(body.substr(0, space));
        detail = std::move(body);
        return code;
    }
    detail.clear();
    reply = std::move(body);
    return RetCode::OK;
}
