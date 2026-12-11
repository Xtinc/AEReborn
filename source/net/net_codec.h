#ifndef AEREBORN_NET_NET_CODEC_H
#define AEREBORN_NET_NET_CODEC_H

#include "net_protocol.h"
#include <array>
#include <memory>
#include <vector>

struct OpusEncoder;
struct OpusDecoder;

namespace aereborn
{

constexpr double net_fade_ms = 3.0;

constexpr const char *net_codec_name(NetCodec codec) noexcept
{
    return codec == NetCodec::Opus ? "opus" : "pcm";
}

BlockPeriod net_packet_period(NetCodec codec, PortSpec spec, BlockPeriod graph_period) noexcept;
std::size_t net_initial_slot_bytes(NetCodec codec, BandWidth rate, std::size_t channels,
                                   std::size_t packet_frames) noexcept;

class NetEncoder
{
  public:
    NetEncoder(NetCodec codec, PortSpec spec);
    NetCodec codec() const noexcept { return opus_ ? NetCodec::Opus : NetCodec::Pcm; }
    // Encode one packet of the selected period and return its payload size, or zero on failure.
    std::size_t encode(IFBlock input, View<std::uint8_t> output) noexcept;
    void reset() noexcept;

  private:
    PortSpec spec_;
    std::vector<float> interleaved_;
    std::unique_ptr<OpusEncoder, void (*)(OpusEncoder *)> opus_{nullptr, nullptr};
};

class NetDecoder
{
  public:
    enum class Loss { Confirmed, Pending };

    static ParseResult inspect_payload(NetCodec codec, BandWidth rate, std::size_t channels,
                                       View<const std::uint8_t> payload, std::size_t &frames) noexcept;

    NetDecoder() noexcept = default;
    NetDecoder(NetCodec codec, BandWidth rate, std::size_t channels);
    NetCodec codec() const noexcept { return opus_ ? NetCodec::Opus : NetCodec::Pcm; }
    PortSpec spec() const noexcept { return spec_; }
    // The payload has been inspected, and output has the packet's channels and frame count.
    std::size_t decode(View<const std::uint8_t> payload, OFBlock output) noexcept;
    // Pending loss fills a graph read without advancing codec history. Only confirmed loss may round up.
    std::size_t conceal(std::size_t requested_frames, View<const std::uint8_t> next_payload,
                        OFBlock output, Loss loss = Loss::Confirmed) noexcept;
    void reset() noexcept;

  private:
    std::size_t decode_opus(View<const std::uint8_t> payload, OFBlock output, bool fec) noexcept;

    PortSpec spec_;
    std::array<float, net_max_channels> last_{};
    std::vector<float> interleaved_;
    std::unique_ptr<OpusDecoder, void (*)(OpusDecoder *)> opus_{nullptr, nullptr};
};

} // namespace aereborn

#endif
