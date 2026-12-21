#ifndef AEREBORN_CORE_AUDIO_PRIMITIVES_H
#define AEREBORN_CORE_AUDIO_PRIMITIVES_H

#include "aereborn.h"
#include "audio_block.h"
#include "core/audio_types.h"
#include "platform.h"
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <type_traits>
#include <vector>

namespace aereborn
{

// Own the caller's row-major coefficients, expanding a null square map to identity.
std::vector<float> channel_weights(ae_map map);

constexpr std::uint64_t micros_per_second = 1000000;

constexpr std::uint64_t frames_from_micros(BandWidth bandwidth, std::chrono::microseconds duration,
                                           std::uint64_t clock_second, bool round_up) noexcept
{
    const auto rate = static_cast<std::uint32_t>(bandwidth);
    const auto micros = static_cast<std::uint64_t>(duration.count());
    const auto remainder = (micros % clock_second) * rate;
    return (micros / clock_second) * rate + remainder / clock_second + (round_up && remainder % clock_second != 0);
}

/// @brief Round a nonnegative duration down to whole sample frames.
inline std::uint64_t frames_floor(BandWidth bandwidth, std::chrono::microseconds duration) noexcept
{
    return frames_from_micros(bandwidth, duration, micros_per_second, false);
}

/// @brief Round a nonnegative duration up to whole sample frames.
/// @pre The clock second is in (0, micros_per_second] and the frame count fits in uint64_t.
constexpr std::uint64_t frames_ceil(BandWidth bandwidth, std::chrono::microseconds duration,
                                    std::uint64_t clock_second = micros_per_second) noexcept
{
    return frames_from_micros(bandwidth, duration, clock_second, true);
}

using FractionalMilliseconds = std::chrono::duration<double, std::milli>;

/// @brief Round a fractional duration up to a whole frame without truncating jitter estimates to microseconds.
inline std::size_t frames_ceil_from_ms(BandWidth bandwidth, double ms) noexcept
{
    return static_cast<std::size_t>(std::ceil(ms * static_cast<std::uint32_t>(bandwidth) / 1000.0));
}

/// @brief Convert sample frames to a fractional duration in milliseconds.
inline FractionalMilliseconds frame_duration(BandWidth bandwidth, std::size_t frames) noexcept
{
    return FractionalMilliseconds(frames * 1000.0 / static_cast<std::uint32_t>(bandwidth));
}

/// @brief Return the shortest integral microsecond duration covering a batch at a valid sample rate.
inline std::chrono::microseconds frame_duration_ceil(BandWidth bandwidth, std::uint64_t frames)
{
    const auto rate = static_cast<std::uint32_t>(bandwidth);
    const auto fractional = (frames % rate) * micros_per_second;
    const auto micros = fractional / rate + (fractional % rate != 0);
    const auto limit = static_cast<std::uint64_t>(std::chrono::microseconds::max().count());
    if (frames / rate > (limit - micros) / micros_per_second)
        throw Error(RetCode::TOOLARGE);
    return std::chrono::microseconds((frames / rate) * micros_per_second + micros);
}

/// @brief Read an unsigned integer from little-endian bytes, with optional zero extension.
template <class UInt, std::size_t Bytes = sizeof(UInt)> UInt read_le(const std::uint8_t *src) noexcept
{
    static_assert(std::is_unsigned<UInt>::value && !std::is_same<UInt, bool>::value, "Expected an unsigned integer");
    static_assert(Bytes > 0 && Bytes <= sizeof(UInt), "Invalid little-endian field width");
    UInt value = 0;
    for (std::size_t i = 0; i < Bytes; ++i)
        value |= static_cast<UInt>(src[i]) << (8 * i);
    return value;
}

/// @brief Write the least significant Bytes of an unsigned integer in little-endian order.
template <class UInt, std::size_t Bytes = sizeof(UInt)> void write_le(std::uint8_t *dst, UInt value) noexcept
{
    static_assert(std::is_unsigned<UInt>::value && !std::is_same<UInt, bool>::value, "Expected an unsigned integer");
    static_assert(Bytes > 0 && Bytes <= sizeof(UInt), "Invalid little-endian field width");
    for (std::size_t i = 0; i < Bytes; ++i)
        dst[i] = static_cast<std::uint8_t>(value >> (8 * i));
}

/// @brief Locate the basename in a path with Unix or Windows separators.
inline std::size_t file_name_offset(const std::string &path) noexcept
{
    const auto separator = path.find_last_of("/\\");
    return separator == std::string::npos ? 0 : separator + 1;
}

/// @brief Return the short symbolic name of a sample format for diagnostics.
constexpr const char *sample_format_name(SampleFormat format) noexcept
{
    switch (format)
    {
    case SampleFormat::F32P:
        return "F32P";
    case SampleFormat::S16LE:
        return "S16LE";
    case SampleFormat::S24_3LE:
        return "S24_3LE";
    case SampleFormat::S24LE:
        return "S24LE";
    case SampleFormat::S32LE:
        return "S32LE";
    case SampleFormat::F32LE:
        return "F32LE";
    }
    return "?";
}

#if AEREBORN_OS_WINDOWS
#define AUDIO_THREAD_PRIO_CLOCK 15 // THREAD_PRIORITY_TIME_CRITICAL
#define AUDIO_THREAD_PRIO_RT_IO 15 // THREAD_PRIORITY_TIME_CRITICAL
#define AUDIO_THREAD_PRIO_NET_IO 2 // THREAD_PRIORITY_HIGHEST
#define AUDIO_THREAD_PRIO_DSP 1    // THREAD_PRIORITY_ABOVE_NORMAL
#define AUDIO_THREAD_PRIO_BG_IO 1  // THREAD_PRIORITY_ABOVE_NORMAL
#elif AEREBORN_OS_LINUX
#define AUDIO_THREAD_PRIO_CLOCK 80
#define AUDIO_THREAD_PRIO_RT_IO 75
#define AUDIO_THREAD_PRIO_NET_IO 70
#define AUDIO_THREAD_PRIO_DSP 65
#define AUDIO_THREAD_PRIO_BG_IO 70
#else
#define AUDIO_THREAD_PRIO_CLOCK 0
#define AUDIO_THREAD_PRIO_RT_IO 0
#define AUDIO_THREAD_PRIO_NET_IO 0
#define AUDIO_THREAD_PRIO_DSP 0
#define AUDIO_THREAD_PRIO_BG_IO 0
#endif

/// @brief Request the platform's audio scheduling settings for the calling worker.
/// @param name Optional null-terminated UTF-8 thread name, at most 15 bytes on Linux and macOS.
/// @param priority Platform scheduling priority.
void configure_audio_thread(const char *name, int priority) noexcept;

/// @brief Configure the calling clock thread, including its timer resolution on Windows.
void configure_audio_clock_thread() noexcept;

/// @brief Check whether the sample rate is supported.
constexpr bool is_bandwidth(BandWidth bandwidth) noexcept
{
    switch (bandwidth)
    {
    case BandWidth::Narrow:
    case BandWidth::QuarterCD:
    case BandWidth::Wide:
    case BandWidth::HalfCD:
    case BandWidth::SemiSuperWide:
    case BandWidth::SuperWideband:
    case BandWidth::CDQuality:
    case BandWidth::Full:
        return true;
    case BandWidth::Unknown:
        break;
    }
    return false;
}
/// @brief Check whether the engine supports this tick duration.
constexpr bool is_block_period(BlockPeriod period) noexcept
{
    return period == BlockPeriod::INR_05MS || period == BlockPeriod::INR_10MS || period == BlockPeriod::INR_20MS;
}
/// @brief Return the maximum frame count in one graph block for buffer sizing.
constexpr std::size_t max_block_frames(BandWidth bandwidth, BlockPeriod period) noexcept
{
    const auto duration = std::chrono::milliseconds(static_cast<std::uint32_t>(period));
    return static_cast<std::size_t>(frames_ceil(bandwidth, duration));
}

/// @brief Return the actual frame count for a zero-based tick.
inline std::size_t block_frames(BandWidth bandwidth, BlockPeriod period, std::uint64_t tick) noexcept
{
    const auto units = std::uint64_t{static_cast<std::uint32_t>(bandwidth)} * static_cast<std::uint32_t>(period);
    const auto fraction = units % 1000;
    if (fraction == 0)
        return static_cast<std::size_t>(units / 1000);
    const auto start = (tick % 1000) * fraction;
    return static_cast<std::size_t>(units / 1000 + (start + fraction + 999) / 1000 - (start + 999) / 1000);
}

/// @brief Return the frame position at the start of a tick, rounded up.
inline std::uint64_t frame_position(BandWidth bandwidth, BlockPeriod period, std::uint64_t tick) noexcept
{
    const auto units = std::uint64_t{static_cast<std::uint32_t>(bandwidth)} * static_cast<std::uint32_t>(period);
    // Split ticks into groups of 1000 before converting the fractional frame count.
    return (tick / 1000) * units + ((tick % 1000) * units + 999) / 1000;
}

/// @brief Return the sample bit depth, or zero for an unsupported format.
constexpr unsigned int sample_bits(SampleFormat format) noexcept
{
    switch (format)
    {
    case SampleFormat::S16LE:
        return 16;
    case SampleFormat::S24_3LE:
    case SampleFormat::S24LE:
        return 24;
    case SampleFormat::F32P:
    case SampleFormat::S32LE:
    case SampleFormat::F32LE:
        return 32;
    }
    return 0;
}
/// @brief Return the number of storage bytes per sample, including padding.
constexpr std::size_t sample_bytes(SampleFormat format) noexcept
{
    return format == SampleFormat::S24LE ? 4 : sample_bits(format) / 8;
}

constexpr std::size_t frame_bytes(PortSpec spec) noexcept
{
    return spec.channels * sample_bytes(spec.format);
}

/// @brief Check whether format is a supported interleaved little-endian PCM format.
constexpr bool is_interleaved_pcm(SampleFormat format) noexcept
{
    return format != SampleFormat::F32P && sample_bytes(format) != 0;
}

/// @brief Check the sample rate, channel count, and interleaved PCM format.
inline bool valid_pcm_spec(PortSpec spec) noexcept
{
    return spec.format != SampleFormat::F32P && spec.valid();
}

/// @brief Map planar float channels using one row of input coefficients per output channel.
/// @pre Blocks have equal, nonzero frame counts and do not overlap. Coefficients match their channel counts.
void apply_channel_map(IFBlock input, OFBlock output, View<const float> coefficients, float gain = 1.0f) noexcept;

/// @brief Borrow audio through a byte view carrying the port specification and frame count.
/// @tparam Byte Use std::uint8_t for writable bytes or const std::uint8_t for read-only bytes.
/// @note The render plan owns node buffers. Their views are valid only during process().
template <class Byte> class ByteBlock
{
    template <class> friend class ByteBlock;
    using Float = typename std::conditional<std::is_const<Byte>::value, const float, float>::type;

  public:
    ByteBlock() noexcept = default;

    /// @brief Interpret a borrowed buffer according to the port specification.
    /// @param data Address of the buffer.
    /// @param spec Sample rate, channel count, and format of the buffer.
    /// @param frames Number of frames available in the buffer for this block.
    /// @pre A nonempty block refers to storage large enough for the specified frames.
    ByteBlock(Byte *data, PortSpec spec, std::size_t frames) noexcept : data_(data), spec_(spec), frames_(frames)
    {
    }
    template <class OtherByte, typename std::enable_if<std::is_convertible<OtherByte *, Byte *>::value, int>::type = 0>
    ByteBlock(ByteBlock<OtherByte> other) noexcept : data_(other.data_), spec_(other.spec_), frames_(other.frames_)
    {
    }
    /// @brief Return the layout of the borrowed buffer.
    PortSpec spec() const noexcept
    {
        return spec_;
    }
    /// @brief Return the number of frames represented by the block.
    std::size_t frames() const noexcept
    {
        return frames_;
    }
    /// @brief Borrow all bytes represented by the block in its declared format.
    View<Byte> byte_view() const noexcept
    {
        return {data_, frames_ * frame_bytes(spec_)};
    }
    /// @brief Borrow a range of frames from an interleaved PCM block.
    ByteBlock subblock(std::size_t offset, std::size_t frames) const noexcept
    {
        assert(is_interleaved_pcm(spec_.format));
        assert(offset <= frames_ && frames <= frames_ - offset);
        return {offset ? data_ + offset * frame_bytes(spec_) : data_, spec_, frames};
    }

    /// @brief Clear every sample in a writable block.
    template <class T = Byte, typename std::enable_if<!std::is_const<T>::value, int>::type = 0>
    void clear() const noexcept
    {
        if (frames_)
            std::memset(data_, 0, frames_ * frame_bytes(spec_));
    }

    /// @brief Borrow the block as contiguous planar float32 channels.
    /// @pre The declared format is F32P.
    FloatBlock<Float> f32p_view() const noexcept
    {
        assert(spec_.format == SampleFormat::F32P);
        return {reinterpret_cast<Float *>(data_), spec_.channels, frames_, frames_};
    }

  private:
    Byte *data_ = nullptr;
    PortSpec spec_;
    std::size_t frames_ = 0;
};

using IBBlock = ByteBlock<const std::uint8_t>;
using OBBlock = ByteBlock<std::uint8_t>;

/// @brief Identity assigned to one connection when it is created.
/// @note Zero is the empty ID. Reconnecting the same ports creates a new ID.
struct ConnId
{
    std::uint64_t value = 0;
    constexpr explicit operator bool() const noexcept
    {
        return value != 0;
    }
    constexpr bool operator==(ConnId other) const noexcept
    {
        return value == other.value;
    }
    constexpr bool operator!=(ConnId other) const noexcept
    {
        return !(*this == other);
    }
    constexpr bool operator<(ConnId other) const noexcept
    {
        return value < other.value;
    }
};

/// @brief Directed connection between an output and an input port.
struct Connection
{
    ConnId id;
    NodeId from;
    NodeId to;
};

/// @brief Timing, port blocks, and activity flags passed to a node for one process call.
/// @note All views and their backing storage are borrowed for the duration of that call.
/// @note Each supplied activity view has one flag per corresponding port.
struct ProcessContext
{
    BlockPeriod block_period;                          ///< Duration of the current engine tick.
    std::uint64_t tick_position;                       ///< Zero-based position of the current tick.
    View<const IBBlock> inputs;                        ///< Read-only input blocks in port index order.
    View<const OBBlock> outputs;                       ///< Output blocks with writable samples in port index order.
    View<const std::uint8_t> input_active{};           ///< Per-input flags. Zero guarantees a zero-filled block.
    View<std::uint8_t> output_active{};                ///< Per-output flags initialized by the engine.
    std::chrono::steady_clock::time_point tick_time{}; ///< Nominal deadline for this tick, or epoch when unclocked.

    /// @brief Check whether the input block should be processed as active.
    /// @pre index is a valid input port index.
    /// @note Returns true when a standalone caller omits the activity view.
    bool has_input(std::size_t index) const noexcept
    {
        return input_active.empty() || input_active[index] != 0;
    }

    /// @brief Set the output block's activity flag.
    /// @pre index is a valid output port index.
    /// @note An inactive output must be filled with zero bytes. With no activity view, this is a no-op.
    void set_output_active(std::size_t index, bool active) const noexcept
    {
        if (!output_active.empty())
            output_active[index] = active ? 1 : 0;
    }

    /// @brief Mark an output inactive and zero-fill its buffer.
    /// @pre index is a valid output port index.
    void silence_output(std::size_t index) const noexcept
    {
        set_output_active(index, false);
        const auto bytes = outputs[index].byte_view();
        if (!bytes.empty())
            std::memset(bytes.data(), 0, bytes.size());
    }
};

constexpr std::size_t utf8_sequence_length(unsigned char lead) noexcept
{
    if (lead < 0x80)
        return 1;
    if (lead >= 0xC2 && lead <= 0xDF)
        return 2;
    if (lead >= 0xE0 && lead <= 0xEF)
        return 3;
    if (lead >= 0xF0 && lead <= 0xF4)
        return 4;
    return 0;
}

inline bool decode_utf8(const std::string &text, std::size_t pos, std::uint32_t &cp, std::size_t &len) noexcept
{
    if (pos >= text.size())
        return false;
    const auto lead = static_cast<unsigned char>(text[pos]);
    const auto length = utf8_sequence_length(lead);
    if (length == 0 || length > text.size() - pos)
        return false;
    if (length == 1)
    {
        cp = lead;
        len = length;
        return true;
    }

    auto value = static_cast<std::uint32_t>(lead & (0x7F >> length));
    for (std::size_t i = 1; i < length; ++i)
    {
        const auto byte = static_cast<unsigned char>(text[pos + i]);
        if ((byte & 0xC0) != 0x80)
            return false;
        value = (value << 6) | (byte & 0x3F);
    }
    constexpr std::uint32_t minimum[] = {0, 0, 0x80, 0x800, 0x10000};
    if (value < minimum[length] || (value >= 0xD800 && value <= 0xDFFF) || value > 0x10FFFF)
        return false;

    cp = value;
    len = length;
    return true;
}

inline bool is_unsafe_codepoint(std::uint32_t cp) noexcept
{
    if (cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp <= 0x9F))
        return true;
    if ((cp >= 0x202A && cp <= 0x202E) || (cp >= 0x2066 && cp <= 0x2069))
        return true;
    return false;
}

constexpr std::size_t max_node_name_bytes = 4091; // Leave room for "find " in a legacy request.

inline RetCode validate_node_name(const std::string &name) noexcept
{
    if (name.empty())
        return RetCode::EPARAM;
    if (name.size() > max_node_name_bytes)
        return RetCode::TOOLARGE;
    for (std::size_t pos = 0; pos < name.size();)
    {
        std::uint32_t cp;
        std::size_t length;
        if (!decode_utf8(name, pos, cp, length) || is_unsafe_codepoint(cp))
            return RetCode::EPARAM;
        pos += length;
    }
    return RetCode::OK;
}

inline bool valid_play_args(const std::string &path, float gain) noexcept
{
    return !path.empty() && path.find('\0') == std::string::npos && std::isfinite(gain) && gain >= 0.0f;
}

} // namespace aereborn

#endif
