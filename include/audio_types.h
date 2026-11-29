#ifndef AEREBORN_AUDIO_TYPES_H
#define AEREBORN_AUDIO_TYPES_H

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>

#if defined(_WIN32) || defined(_WIN64)
#include <sdkddkver.h>
#if _WIN32_WINNT >= 0x0600 // Windows Vista
#define WINDOWS_OS_ENVIRONMENT 1
#else
#define WINDOWS_OS_ENVIRONMENT 0
#endif
#else
#define WINDOWS_OS_ENVIRONMENT 0
#endif

#if defined(__linux__) || defined(__linux) || defined(linux)
#define LINUX_OS_ENVIRONMENT 1
#else
#define LINUX_OS_ENVIRONMENT 0
#endif

namespace aereborn
{

/// @brief Non-throwing status code shared across engine boundaries and public APIs.
/// @note Stores a single 32-bit code without allocating.
class RetCode
{
  public:
    /// @brief Status values shared with backend workers and control callers.
    /// @note BUSY and IOFAILED avoid collisions with platform errno macros.
    enum Code : std::int32_t
    {
        FAILED = -18, ///< Generic unclassified failure
        EPARAM,       ///< Invalid argument
        EPORT,        ///< Port index out of range or nonzero port passed to node-level call
        ETYPE,        ///< Node has a different type
        ESTATE,       ///< Object is not prepared, committed, or in a valid state
        BUSY,         ///< Resource busy or control call from engine clock thread
        INPUTBUSY,    ///< Destination input port already has a source
        ENODE,        ///< Node does not belong to this engine or was removed
        ECONN,        ///< Connection does not exist
        IOFAILED,     ///< Device open, file, or underlying I/O failure
        INVFMT,       ///< Formats or port layouts do not match
        TOOLARGE,     ///< Requested capacity, frame count, or port count exceeds limit
        DUPLICATE,    ///< These ports are already connected
        CYCLE,        ///< Connection would create a feedback cycle
        DEVLOST,      ///< Audio device is no longer available
        EOS,          ///< Finite stream reached end of stream
        CANCELLED,    ///< Blocking I/O operation was cancelled
        TIMEOUT,      ///< Async I/O operation timed out

        OK = 0,       ///< Success
        NOACTION = 1  ///< Idempotent operation performed no action
    };

    /// @brief Store a status code, defaulting to OK.
    constexpr RetCode(Code code = OK) noexcept : code_(code) {}

    /// @brief Check whether the operation returned OK.
    constexpr explicit operator bool() const noexcept { return code_ == OK; }
    /// @brief Return the stored status code.
    constexpr Code code() const noexcept { return code_; }

    friend constexpr bool operator==(RetCode lhs, RetCode rhs) noexcept { return lhs.code_ == rhs.code_; }
    friend constexpr bool operator!=(RetCode lhs, RetCode rhs) noexcept { return lhs.code_ != rhs.code_; }

    /// @brief Borrow a static message describing the status.
    constexpr const char *what() const noexcept
    {
        switch (code_)
        {
        case OK:         return "Success";
        case NOACTION:   return "No action";
        case FAILED:     return "Operation failed";
        case EPARAM:     return "Invalid argument";
        case EPORT:      return "Port index is out of range";
        case ETYPE:      return "Node has a different type";
        case ESTATE:     return "Object is not prepared, committed, or bound";
        case BUSY:       return "The current execution context or state prevents this operation";
        case INPUTBUSY:  return "Input already has a source (use a mixer for multiple sources)";
        case ENODE:      return "Node does not belong to this engine or was removed";
        case ECONN:      return "Connection does not exist";
        case IOFAILED:   return "I/O operation failed";
        case INVFMT:     return "Formats or port layouts do not match";
        case TOOLARGE:   return "Requested capacity exceeds the supported size";
        case DUPLICATE:  return "These ports are already connected";
        case CYCLE:      return "Connection would create a feedback cycle";
        case DEVLOST:    return "Audio device is no longer available";
        case EOS:        return "End of stream";
        case CANCELLED:  return "I/O operation was cancelled";
        case TIMEOUT:    return "I/O operation timed out";
        }
        return "Unknown error code";
    }

  private:
    Code code_;
};

static_assert(sizeof(RetCode) == 4, "RetCode must remain a 4-byte value");

/// @brief Exception for AEReborn control-side validation and operation failures.
class Error : public std::runtime_error
{
  public:
    /// @brief Construct an error with the default message for the given code.
    explicit Error(RetCode code) : std::runtime_error(code.what()), code_(code) {}
    /// @brief Construct an error with a caller-supplied message copied into the exception.
    Error(RetCode code, const char *detail) : std::runtime_error(detail), code_(code) {}
    /// @copydoc Error(RetCode, const char *)
    Error(RetCode code, const std::string &detail) : std::runtime_error(detail), code_(code) {}

    /// @brief Return the failure code.
    RetCode::Code code() const noexcept { return code_.code(); }

  private:
    RetCode code_;
};

/// @brief Supported audio bandwidths (sample rates in Hz).
enum class BandWidth : std::uint32_t
{
    Unknown       = 0,
    Narrow        = 8000,
    QuarterCD     = 11025,
    Wide          = 16000,
    HalfCD        = 22050,
    SemiSuperWide = 24000,
    SuperWideband = 32000,
    CDQuality     = 44100,
    Full          = 48000,
    DoubleCD      = 88200,
    UltraFull     = 96000
};

/// @brief Supported durations of one engine tick, in milliseconds.
enum class BlockPeriod : std::uint32_t
{
    INR_02MS = 2,
    INR_05MS = 5,
    INR_10MS = 10,
    INR_20MS = 20,
    INR_40MS = 40
};

/// @brief Sample storage format, including channel layout and byte order.
/// @note F32P stores native planar float32. All other formats store interleaved little-endian PCM.
enum class SampleFormat : std::uint32_t
{
    F32P = 0, ///< Native planar float32
    S16LE,    ///< Signed 16-bit interleaved little-endian PCM
    S24_3LE,  ///< Signed 24-bit PCM packed into 3 bytes per sample
    S24LE,    ///< Signed 24-bit PCM stored in a 4-byte slot per sample
    S32LE,    ///< Signed 32-bit interleaved little-endian PCM
    F32LE     ///< 32-bit IEEE float interleaved little-endian PCM
};

/// @brief Fixed bandwidth, channel count, and format declared by a port or PCM boundary.
/// @note Connections require all three fields to match. Each frame contains one sample per channel.
struct PortSpec
{
    /// @brief Construct an empty placeholder with no bandwidth or channels.
    constexpr PortSpec() noexcept = default;

    /// @brief Describe a fixed audio port layout.
    /// @param bandwidth Sample rate in Hz.
    /// @param channels Samples per frame, one per channel.
    /// @param format Sample layout and encoding.
    constexpr PortSpec(BandWidth bandwidth, std::size_t channels, SampleFormat format) noexcept
        : channels(channels), bandwidth(bandwidth), format(format)
    {
    }

    constexpr bool operator==(const PortSpec &other) const noexcept
    {
        return bandwidth == other.bandwidth && channels == other.channels && format == other.format;
    }
    constexpr bool operator!=(const PortSpec &other) const noexcept { return !(*this == other); }

    /// @brief Check whether bandwidth, channels, and format are valid.
    bool valid() const noexcept;

    /// @brief Return the maximum frame count in one block for buffer sizing.
    /// @pre The port and block period are valid.
    std::size_t max_frames(BlockPeriod period) const noexcept
    {
        const auto units = std::uint64_t{static_cast<std::uint32_t>(bandwidth)} * static_cast<std::uint32_t>(period);
        return static_cast<std::size_t>((units + 999) / 1000);
    }

    /// @brief Return the actual frame count for a tick.
    /// @param period Engine tick duration.
    /// @param tick Zero-based engine tick.
    /// @pre The port and block period are valid.
    std::size_t frames(BlockPeriod period, std::uint64_t tick) const noexcept
    {
        const auto units = std::uint64_t{static_cast<std::uint32_t>(bandwidth)} * static_cast<std::uint32_t>(period);
        const auto fraction = units % 1000;
        if (fraction == 0)
            return static_cast<std::size_t>(units / 1000);
        const auto start = (tick % 1000) * fraction;
        return static_cast<std::size_t>(units / 1000 + (start + fraction + 999) / 1000 - (start + 999) / 1000);
    }

    /// @brief Return the zero-based frame position at the start of a tick (fractional positions round up).
    /// @param period Engine tick duration.
    /// @param tick Zero-based engine tick.
    /// @pre The port and block period are valid and the result fits in 64 bits.
    std::uint64_t frame_position(BlockPeriod period, std::uint64_t tick) const noexcept
    {
        const auto units = std::uint64_t{static_cast<std::uint32_t>(bandwidth)} * static_cast<std::uint32_t>(period);
        // Split ticks into groups of 1000 before converting the fractional frame count.
        return (tick / 1000) * units + ((tick % 1000) * units + 999) / 1000;
    }

    std::size_t channels = 0;                ///< Channel count, or zero for an empty specification.
    BandWidth bandwidth = BandWidth::Unknown; ///< Sample rate.
    SampleFormat format{};                  ///< Sample storage format.
};

/// @brief Exchange interleaved PCM with an AudioCenter callback endpoint.
/// @param input Read-only PCM from the graph. Null for a source callback.
/// @param output Writable PCM feeding the graph. Null for a sink callback.
/// @param frames Number of frames in the batch. A sink's final drain batch may be shorter.
/// @param spec Fixed PCM specification declared at creation.
/// @param user_data Opaque caller pointer supplied at creation.
/// @note Each endpoint calls its callback on a dedicated backend worker thread.
/// @note The PCM buffers are valid only for the duration of the callback.
/// @note Return without throwing or calling AudioCenter control methods.
using AudioCallback = void (*)(const void *input, void *output, std::size_t frames, PortSpec spec, void *user_data);

/// @brief Unified 64-bit node and port handle.
/// @note High 48 bits identify the node (0 = empty/invalid). Low 16 bits select the zero-based port
///       (default 0; 0xFFFF is reserved as an out-of-range sentinel to prevent wraparound).
struct NodeId
{
    static constexpr std::uint64_t port_mask = 0xFFFFu;
    static constexpr std::uint64_t max_node = 0xFFFFFFFFFFFFull;
    static constexpr std::size_t invalid_port = static_cast<std::size_t>(port_mask); ///< Out-of-range port sentinel.

    std::uint64_t raw = 0;

    /// @brief Construct a handle from a 48-bit node identity and an optional port index.
    /// @return An empty handle if the node identity is zero or exceeds 48 bits. An out-of-range port selects invalid_port.
    static constexpr NodeId make(std::uint64_t node_id, std::size_t port_idx = 0) noexcept
    {
        if (node_id > max_node)
            return {};
        return NodeId{node_id << 16}[port_idx];
    }

    /// @brief Check whether the handle contains a nonzero node identity.
    constexpr explicit operator bool() const noexcept { return node() != 0; }
    /// @brief Return the node identity without the port index.
    constexpr std::uint64_t node() const noexcept { return raw >> 16; }
    /// @brief Return the zero-based port index or invalid_port.
    constexpr std::size_t port() const noexcept { return static_cast<std::size_t>(raw & port_mask); }
    /// @brief Return the handle for this node at port zero.
    constexpr NodeId base() const noexcept { return {raw & ~port_mask}; }

    /// @brief Select a port on this node.
    /// @return An empty handle for an empty node or a handle with invalid_port for an out-of-range index.
    constexpr NodeId operator[](std::size_t port_idx) const noexcept
    {
        if (!*this)
            return {};
        const auto port = port_idx < invalid_port ? static_cast<std::uint64_t>(port_idx) : port_mask;
        return {base().raw | port};
    }

    constexpr bool operator==(NodeId other) const noexcept { return raw == other.raw; }
    constexpr bool operator!=(NodeId other) const noexcept { return raw != other.raw; }
    constexpr bool operator<(NodeId other) const noexcept { return raw < other.raw; }
};

static_assert(sizeof(NodeId) == 8, "NodeId must remain an 8-byte value");

} // namespace aereborn

#endif // AEREBORN_AUDIO_TYPES_H
