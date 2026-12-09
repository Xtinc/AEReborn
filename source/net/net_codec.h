#ifndef AEREBORN_NET_NET_CODEC_H
#define AEREBORN_NET_NET_CODEC_H

#include "net_protocol.h"
#include <memory>

namespace aereborn
{

constexpr double net_fade_ms = 3.0;

constexpr const char *net_codec_name(NetCodec codec) noexcept
{
    return codec == NetCodec::Opus ? "opus" : "pcm";
}

class NetEncoder
{
  public:
    virtual ~NetEncoder() = default;
    // The graph has validated the mono or stereo F32P spec.
    static std::unique_ptr<NetEncoder> create(NetCodec codec, PortSpec spec);

    virtual NetCodec codec() const noexcept = 0;
    virtual BlockPeriod suggest_period(BlockPeriod graph_period) const noexcept = 0;
    // Encode one packet of the selected period and return its payload size, or zero on failure.
    virtual std::size_t encode(IFBlock input, View<std::uint8_t> output) noexcept = 0;
    virtual void reset() noexcept {}
};

class NetDecoder
{
  public:
    enum class Loss { Confirmed, Pending };

    virtual ~NetDecoder() = default;
    // Inspect a payload after the datagram size and header layout have been checked.
    static ParseResult inspect_payload(NetCodec codec, BandWidth rate, std::size_t channels,
                                       View<const std::uint8_t> payload, std::size_t &frames) noexcept;
    // Construct a decoder for an inspected wire format.
    static std::unique_ptr<NetDecoder> create(NetCodec codec, BandWidth rate, std::size_t channels);

    virtual NetCodec codec() const noexcept = 0;
    virtual std::size_t initial_slot_bytes(std::size_t packet_frames) const noexcept = 0;
    // The payload has been inspected, and output has the packet's channels and frame count.
    virtual std::size_t decode(View<const std::uint8_t> payload, OFBlock output) noexcept = 0;
    // Use FEC or PLC for a confirmed gap. Pending loss fills a graph read without advancing codec history.
    // The caller requests at least one frame and provides nonempty scratch space in whole codec steps.
    // Returns the positive number of frames written. Only confirmed loss may round up.
    virtual std::size_t conceal(std::size_t requested_frames, View<const std::uint8_t> next_payload,
                                OFBlock output, Loss loss = Loss::Confirmed) noexcept = 0;
    virtual void reset() noexcept = 0;
};

} // namespace aereborn

#endif
