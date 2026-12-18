#ifndef AEREBORN_DIAG_DIAG_PROTOCOL_H
#define AEREBORN_DIAG_DIAG_PROTOCOL_H

#include <chrono>
#include <cstddef>
#include <cstdint>

namespace aereborn
{

constexpr auto diag_io_timeout = std::chrono::seconds(5);
constexpr std::size_t diag_header_size = 8;
constexpr std::uint8_t diag_protocol_version = 1;
constexpr unsigned diag_snapshot_version = 2;
constexpr std::uint32_t diag_max_request_bytes = 4096;
constexpr std::uint32_t diag_max_response_bytes = 16u * 1024u * 1024u;

enum class DiagOpcode : std::uint8_t
{
    REQ_DUMP = 0x01,
    REQ_EXEC = 0x02,
    REQ_EXEC_NAMED = 0x03, // Big-endian uint16 name length, exact UTF-8 name, then verb and arguments.
    RESP_OK = 0x81,
    RESP_ERR = 0x82
};

constexpr std::uint32_t diag_request_limit(DiagOpcode opcode) noexcept
{
    // Leave room for a full-length name and the command without changing legacy frame limits.
    return opcode == DiagOpcode::REQ_EXEC_NAMED ? 2 * diag_max_request_bytes : diag_max_request_bytes;
}

/// @brief Decoded private frame header; opcode validity depends on the receiving peer.
struct DiagHeader
{
    DiagOpcode opcode = DiagOpcode::RESP_ERR;
    std::uint32_t payload_len = 0;
};

/// @brief Encode an AE version 1 header with a big-endian payload length.
inline void encode_diag_header(std::uint8_t out[diag_header_size], DiagOpcode opcode,
                               std::uint32_t payload_len) noexcept
{
    out[0] = 'A';
    out[1] = 'E';
    out[2] = diag_protocol_version;
    out[3] = static_cast<std::uint8_t>(opcode);
    out[4] = static_cast<std::uint8_t>(payload_len >> 24);
    out[5] = static_cast<std::uint8_t>(payload_len >> 16);
    out[6] = static_cast<std::uint8_t>(payload_len >> 8);
    out[7] = static_cast<std::uint8_t>(payload_len);
}

/// @brief Decode a header, returning false for an invalid magic or protocol version.
inline bool decode_diag_header(const std::uint8_t in[diag_header_size], DiagHeader &header) noexcept
{
    if (in[0] != 'A' || in[1] != 'E' || in[2] != diag_protocol_version)
        return false;
    header.opcode = static_cast<DiagOpcode>(in[3]);
    header.payload_len = (static_cast<std::uint32_t>(in[4]) << 24) |
                         (static_cast<std::uint32_t>(in[5]) << 16) |
                         (static_cast<std::uint32_t>(in[6]) << 8) |
                         static_cast<std::uint32_t>(in[7]);
    return true;
}

} // namespace aereborn

#endif // AEREBORN_DIAG_DIAG_PROTOCOL_H
