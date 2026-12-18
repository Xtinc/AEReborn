#ifndef AEREBORN_CORE_AUDIO_TYPES_H
#define AEREBORN_CORE_AUDIO_TYPES_H

#include "aereborn.h"
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>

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
        FAILED = AE_FAILED,        ///< Generic unclassified failure
        EPARAM = AE_EPARAM,        ///< Invalid argument
        EPORT = AE_EPORT,          ///< Port index out of range or nonzero port passed to node-level call
        ETYPE = AE_ETYPE,          ///< Node has a different type
        ESTATE = AE_ESTATE,        ///< Object is not prepared, committed, or in a valid state
        BUSY = AE_BUSY,            ///< Resource busy or control call from engine clock thread
        INPUTBUSY = AE_INPUTBUSY,  ///< Destination input port already has a source
        ENODE = AE_ENODE,          ///< Node does not belong to this engine or was removed
        ECONN = AE_ECONN,          ///< Connection does not exist
        IOFAILED = AE_IOFAILED,    ///< Device open, file, or underlying I/O failure
        INVFMT = AE_INVFMT,        ///< Formats or port layouts do not match
        TOOLARGE = AE_TOOLARGE,    ///< Requested capacity, frame count, or port count exceeds limit
        DUPLICATE = AE_DUPLICATE,  ///< Name, connection or destination already exists
        CYCLE = AE_CYCLE,          ///< Connection would create a feedback cycle
        DEVLOST = AE_DEVLOST,      ///< Audio device is no longer available
        EOS = AE_EOS,              ///< Finite stream reached end of stream
        CANCELLED = AE_CANCELLED,  ///< Blocking I/O operation was cancelled
        TIMEOUT = AE_TIMEOUT,      ///< Async I/O operation timed out

        OK = AE_OK                 ///< Success
    };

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
        case DUPLICATE:  return "Name, connection or destination already exists";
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

/// @brief Supported sample rates in Hz.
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
    Full          = 48000
};

/// @brief Supported durations of one engine tick, in milliseconds.
enum class BlockPeriod : std::uint32_t
{
    INR_05MS = 5,
    INR_10MS = 10,
    INR_20MS = 20
};

/// @brief Sample storage format, including channel layout and byte order.
/// @note F32P stores native planar float32. All other formats store interleaved little-endian PCM.
enum class SampleFormat : std::uint32_t
{
    F32P = AE_F32P,        ///< Native planar float32
    S16LE = AE_S16LE,      ///< Signed 16-bit interleaved little-endian PCM
    S24_3LE = AE_S24_3LE,  ///< Signed 24-bit PCM packed into 3 bytes per sample
    S24LE = AE_S24LE,      ///< Signed 24-bit PCM stored in a 4-byte slot per sample
    S32LE = AE_S32LE,      ///< Signed 32-bit interleaved little-endian PCM
    F32LE = AE_F32LE       ///< 32-bit IEEE float interleaved little-endian PCM
};

/// @brief Fixed bandwidth, channel count, and format declared by a port or PCM boundary.
/// @note Connections require all three fields to match. Each frame contains one sample per channel.
struct PortSpec
{
    constexpr PortSpec() noexcept = default;

    /// @brief Describe a fixed audio port layout.
    /// @param bandwidth Sample rate in Hz.
    /// @param channels Samples per frame, one per channel.
    /// @param format Sample layout and encoding.
    constexpr PortSpec(BandWidth bandwidth, std::size_t channels, SampleFormat format) noexcept
        : bandwidth(bandwidth), channels(channels), format(format)
    {
    }

    constexpr bool operator==(const PortSpec &other) const noexcept
    {
        return bandwidth == other.bandwidth && channels == other.channels && format == other.format;
    }
    constexpr bool operator!=(const PortSpec &other) const noexcept { return !(*this == other); }

    /// @brief Check whether bandwidth, channels, and format are valid.
    bool valid() const noexcept;

    BandWidth bandwidth = BandWidth::Unknown; ///< Sample rate.
    std::size_t channels = 0;                 ///< Channel count, or zero for an empty specification.
    SampleFormat format{};                  ///< Sample storage format.
};

/// @brief Defaults for interleaved PCM. A hardware format of zero still means automatic selection.
constexpr PortSpec default_pcm{BandWidth::Full, 2, SampleFormat::S16LE};

/// @brief Unified 64-bit node and port handle.
/// @note High 48 bits identify the node (0 = empty/invalid). Low 16 bits select the zero-based port
///       (default 0, 0xFFFE selects a free input, 0xFFFF indicates overflow).
struct NodeId
{
    static constexpr std::uint64_t port_mask = 0xFFFFu;
    static constexpr std::uint64_t max_node = 0xFFFFFFFFFFFFull;
    static constexpr std::size_t auto_port = AE_PORT_AUTO;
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
        const auto port = port_idx < auto_port ? static_cast<std::uint64_t>(port_idx) : port_mask;
        return {base().raw | port};
    }

    /// @brief Select the first free destination input for connect().
    constexpr NodeId auto_input() const noexcept
    {
        return *this ? NodeId{base().raw | auto_port} : NodeId{};
    }

    constexpr bool operator==(NodeId other) const noexcept { return raw == other.raw; }
    constexpr bool operator!=(NodeId other) const noexcept { return raw != other.raw; }
    constexpr bool operator<(NodeId other) const noexcept { return raw < other.raw; }
};

static_assert(sizeof(NodeId) == 8, "NodeId must remain an 8-byte value");

/// @brief Return the short symbolic name of a status code for diagnostics.
constexpr const char *ret_code_name(RetCode::Code code) noexcept
{
    switch (code)
    {
    case RetCode::OK:
        return "OK";
    case RetCode::FAILED:
        return "FAILED";
    case RetCode::EPARAM:
        return "EPARAM";
    case RetCode::EPORT:
        return "EPORT";
    case RetCode::ETYPE:
        return "ETYPE";
    case RetCode::ESTATE:
        return "ESTATE";
    case RetCode::BUSY:
        return "BUSY";
    case RetCode::INPUTBUSY:
        return "INPUTBUSY";
    case RetCode::ENODE:
        return "ENODE";
    case RetCode::ECONN:
        return "ECONN";
    case RetCode::IOFAILED:
        return "IOFAILED";
    case RetCode::INVFMT:
        return "INVFMT";
    case RetCode::TOOLARGE:
        return "TOOLARGE";
    case RetCode::DUPLICATE:
        return "DUPLICATE";
    case RetCode::CYCLE:
        return "CYCLE";
    case RetCode::DEVLOST:
        return "DEVLOST";
    case RetCode::EOS:
        return "EOS";
    case RetCode::CANCELLED:
        return "CANCELLED";
    case RetCode::TIMEOUT:
        return "TIMEOUT";
    }
    return "Unknown";
}

inline RetCode parse_error_code(const std::string &name) noexcept
{
    // RESP_ERR can never mean success, even if the peer sends "OK".
    for (int i = RetCode::FAILED; i < RetCode::OK; ++i)
    {
        const auto code = static_cast<RetCode::Code>(i);
        if (name == ret_code_name(code))
            return code;
    }
    return RetCode::FAILED;
}

// Translate exceptions at non-throwing API boundaries.
template <class Fn> RetCode::Code guarded(Fn fn) noexcept
{
    try
    {
        const RetCode result = fn();
        return result.code();
    }
    catch (const Error &error)
    {
        return error.code();
    }
    catch (...)
    {
        return RetCode::FAILED;
    }
}

/// @brief Throw Error if the operation did not return OK.
inline void throw_if_error(RetCode code)
{
    if (!code)
        throw Error(code);
}

/// @brief Status or value for backend operations. Check the status before reading the value.
template <class T> class Result
{
  public:
    Result(T value) noexcept(std::is_nothrow_move_constructible<T>::value) : value_(std::move(value))
    {
    }
    Result(RetCode code) noexcept(std::is_nothrow_default_constructible<T>::value) : ret_code_(code)
    {
        assert(!code);
    }
    Result(RetCode::Code code) noexcept(std::is_nothrow_default_constructible<T>::value) : Result(RetCode(code))
    {
    }
    RetCode ret_code() const noexcept
    {
        return ret_code_;
    }
    explicit operator bool() const noexcept
    {
        return static_cast<bool>(ret_code_);
    }
    T &value() & noexcept
    {
        assert(ret_code_);
        return value_;
    }
    const T &value() const & noexcept
    {
        assert(ret_code_);
        return value_;
    }
    T value() && noexcept(std::is_nothrow_move_constructible<T>::value)
    {
        assert(ret_code_);
        return std::move(value_);
    }

    /// @brief Move out the result or throw Error on failure.
    T value_or_throw() &&
    {
        throw_if_error(ret_code_);
        return std::move(value_);
    }

  private:
    RetCode ret_code_;
    T value_{};
};

/// @brief Run a non-throwing cleanup when leaving scope unless dismissed.
template <class Cleanup> class ScopeExit
{
    static_assert(std::is_nothrow_move_constructible<Cleanup>::value, "Cleanup must be nothrow movable");

  public:
    explicit ScopeExit(Cleanup cleanup) noexcept : cleanup_(std::move(cleanup))
    {
    }
    ScopeExit(const ScopeExit &) = delete;
    ScopeExit &operator=(const ScopeExit &) = delete;

    /// @brief Transfer cleanup responsibility to this guard.
    ScopeExit(ScopeExit &&other) noexcept : cleanup_(std::move(other.cleanup_)), active_(other.active_)
    {
        other.dismiss();
    }

    ~ScopeExit()
    {
        if (active_)
            cleanup_();
    }

    void dismiss() noexcept { active_ = false; }

  private:
    Cleanup cleanup_;
    bool active_ = true;
};

/// @brief Create a scope guard for a non-throwing cleanup.
template <class Cleanup>
auto make_scope_exit(Cleanup &&cleanup) noexcept(std::is_nothrow_constructible<
                                                typename std::decay<Cleanup>::type, Cleanup &&>::value)
    -> ScopeExit<typename std::decay<Cleanup>::type>
{
    return ScopeExit<typename std::decay<Cleanup>::type>(std::forward<Cleanup>(cleanup));
}

} // namespace aereborn

#endif // AEREBORN_CORE_AUDIO_TYPES_H
