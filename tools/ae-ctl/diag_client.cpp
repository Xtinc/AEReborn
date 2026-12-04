#include "diag_client.h"

#include "diag/diag_protocol.h"
#include <asio/read.hpp>
#include <asio/write.hpp>
#include <array>
#include <utility>

using namespace aereborn;

static constexpr auto io_timeout = std::chrono::seconds(5);

template <class Start> RetCode DiagClient::transfer(Deadline deadline, Start start, std::string &detail)
{
    asio::error_code result;
    io_.restart();
    start([&](const asio::error_code &error, auto...) { result = error; });
    io_.run_until(deadline);
    if (!io_.stopped())
    {
        disconnect();
        io_.run(); // Complete cancellation before the handler and its buffers leave scope.
        detail = "diagnostics request timed out";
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

RetCode DiagClient::connect(std::uint16_t port, std::string &detail)
{
    disconnect();
    const auto result = transfer(std::chrono::steady_clock::now() + io_timeout, [&](auto complete) {
        socket_.async_connect({asio::ip::address_v4::loopback(), port}, complete);
    }, detail);
    if (result)
        port_ = port;
    return result;
}

void DiagClient::disconnect() noexcept
{
    asio::error_code ignored;
    socket_.close(ignored);
    port_ = 0;
}

RetCode DiagClient::dump(std::string &json, std::string &detail)
{
    return exchange(DiagOpcode::REQ_DUMP, {}, json, detail);
}

RetCode DiagClient::exec(const std::string &command, std::string &reply, std::string &detail)
{
    return exchange(DiagOpcode::REQ_EXEC, command, reply, detail);
}

RetCode DiagClient::exchange(DiagOpcode opcode, const std::string &request, std::string &reply, std::string &detail)
{
    if (port_ == 0)
    {
        detail = "not connected. Run connect <port> first.";
        return RetCode::ESTATE;
    }
    if (request.size() > diag_max_request_bytes)
    {
        detail = "diagnostics request exceeds 4096 bytes";
        return RetCode::TOOLARGE;
    }

    const auto deadline = std::chrono::steady_clock::now() + io_timeout;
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
        detail = "invalid diagnostic response header";
        return RetCode::IOFAILED;
    }
    if (header.payload_len > diag_max_response_bytes)
    {
        disconnect();
        detail = "diagnostic response exceeds 16 MiB";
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
        detail = std::move(body);
        return RetCode::FAILED;
    }
    reply = std::move(body);
    return RetCode::OK;
}
