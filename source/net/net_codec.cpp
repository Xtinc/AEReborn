#include "net_codec.h"
#include "core/sinc_resampler.h"
#include <algorithm>
#include <array>
#include <vector>

#ifdef AEREBORN_HAS_OPUS
#include <opus.h>
#endif

using namespace aereborn;

namespace
{

constexpr std::size_t pcm_frame_bytes(std::size_t channels) noexcept
{
    return channels * sample_bytes(SampleFormat::S16LE);
}

static_assert(net_header_size + max_block_frames(BandWidth::Full, BlockPeriod::INR_05MS) *
                  pcm_frame_bytes(net_max_channels) <= net_max_tx_bytes,
              "A 5 ms PCM packet must fit at the highest rate and channel count");
using LastSamples = std::array<float, net_max_channels>;

bool valid_format(BandWidth rate, std::size_t channels) noexcept
{
    return is_bandwidth(rate) && channels > 0 && channels <= net_max_channels;
}

void remember_last(IFBlock block, LastSamples &last) noexcept
{
    for (std::size_t ch = 0; ch < block.channels(); ++ch)
        last[ch] = block.channel(ch)[block.frames() - 1];
}

std::size_t fade(OFBlock block, BandWidth rate, LastSamples &last) noexcept
{
    const auto frames = std::min(block.frames(), frames_ceil_from_ms(rate, net_fade_ms));
    block.subblock(frames, block.frames() - frames).clear();
    for (std::size_t ch = 0; ch < block.channels(); ++ch)
        for (std::size_t frame = 0; frame < frames; ++frame)
            block.channel(ch)[frame] = last[ch] * static_cast<float>(frames - frame - 1) / static_cast<float>(frames);
    last.fill(0.0f);
    return block.frames();
}

class PcmEncoder final : public NetEncoder
{
  public:
    explicit PcmEncoder(PortSpec spec) : spec_{spec.bandwidth, spec.channels, SampleFormat::S16LE} {}
    NetCodec codec() const noexcept override { return NetCodec::Pcm; }

    BlockPeriod suggest_period(BlockPeriod graph_period) const noexcept override
    {
        for (const auto period : {BlockPeriod::INR_20MS, BlockPeriod::INR_10MS})
            if (period <= graph_period &&
                net_header_size + max_block_frames(spec_.bandwidth, period) * pcm_frame_bytes(spec_.channels) <=
                    net_max_tx_bytes)
                return period;
        return BlockPeriod::INR_05MS;
    }

    std::size_t encode(IFBlock input, View<std::uint8_t> output) noexcept override
    {
        const auto bytes = input.frames() * pcm_frame_bytes(spec_.channels);
        if (bytes > output.size())
            return 0;
        encode_pcm(input, {output.data(), spec_, input.frames()});
        return bytes;
    }

  private:
    const PortSpec spec_;
};

class PcmDecoder final : public NetDecoder
{
  public:
    PcmDecoder(BandWidth rate, std::size_t channels) : spec_{rate, channels, SampleFormat::S16LE} {}

    NetCodec codec() const noexcept override { return NetCodec::Pcm; }

    std::size_t initial_slot_bytes(std::size_t packet_frames) const noexcept override
    {
        const auto period = net_frames_period(spec_.bandwidth, packet_frames);
        return max_block_frames(spec_.bandwidth, period) * pcm_frame_bytes(spec_.channels);
    }

    std::size_t decode(View<const std::uint8_t> payload, OFBlock output) noexcept override
    {
        decode_pcm({payload.data(), spec_, output.frames()}, output);
        remember_last(output, last_);
        return output.frames();
    }

    std::size_t conceal(std::size_t requested_frames, View<const std::uint8_t>, OFBlock output, Loss) noexcept override
    {
        const auto frames = std::min(requested_frames, output.frames());
        return fade(output.subblock(0, frames), spec_.bandwidth, last_);
    }

    void reset() noexcept override { last_.fill(0.0f); }

  private:
    const PortSpec spec_;
    LastSamples last_{};
};

#ifdef AEREBORN_HAS_OPUS

bool opus_rate(BandWidth rate) noexcept
{
    return rate == BandWidth::Narrow || rate == BandWidth::Wide ||
           rate == BandWidth::SemiSuperWide || rate == BandWidth::Full;
}

class OpusNetEncoder final : public NetEncoder
{
  public:
    explicit OpusNetEncoder(PortSpec spec)
        : channels_(spec.channels),
          interleaved_(channels_ > 1 ? channels_ * net_max_frames(spec.bandwidth) : 0),
          encoder_(opus_encoder_create(static_cast<int>(spec.bandwidth), static_cast<int>(channels_),
                                       OPUS_APPLICATION_VOIP, nullptr), opus_encoder_destroy)
    {
        if (!encoder_)
            throw Error(RetCode::INVFMT);
        opus_encoder_ctl(encoder_.get(), OPUS_SET_INBAND_FEC(1));
        opus_encoder_ctl(encoder_.get(), OPUS_SET_PACKET_LOSS_PERC(10));
        opus_encoder_ctl(encoder_.get(), OPUS_SET_DTX(0));
        opus_encoder_ctl(encoder_.get(), OPUS_SET_COMPLEXITY(5));
        const bool stereo = channels_ == 2;
        const auto bitrate = spec.bandwidth == BandWidth::Narrow ? (stereo ? 40000 : 24000)
                           : spec.bandwidth == BandWidth::Wide ? (stereo ? 56000 : 32000)
                           : spec.bandwidth == BandWidth::SemiSuperWide ? (stereo ? 80000 : 48000)
                                                                      : (stereo ? 112000 : 64000);
        opus_encoder_ctl(encoder_.get(), OPUS_SET_BITRATE(bitrate));
    }

    NetCodec codec() const noexcept override { return NetCodec::Opus; }

    BlockPeriod suggest_period(BlockPeriod graph_period) const noexcept override
    {
        return graph_period <= BlockPeriod::INR_10MS ? BlockPeriod::INR_10MS : BlockPeriod::INR_20MS;
    }

    std::size_t encode(IFBlock input, View<std::uint8_t> output) noexcept override
    {
        const auto frames = input.frames();
        assert(input.channels() == channels_);
        const auto *left = input.channel(0);
        const auto *samples = left;
        if (channels_ > 1)
        {
            assert(frames <= interleaved_.size() / channels_);
            const auto *right = input.channel(1);
            for (std::size_t frame = 0; frame < frames; ++frame)
            {
                interleaved_[2 * frame] = left[frame];
                interleaved_[2 * frame + 1] = right[frame];
            }
            samples = interleaved_.data();
        }
        const auto bytes = opus_encode_float(encoder_.get(), samples, static_cast<int>(frames),
                                             output.data(), static_cast<opus_int32>(output.size()));
        return bytes > 0 ? static_cast<std::size_t>(bytes) : 0;
    }

    void reset() noexcept override { opus_encoder_ctl(encoder_.get(), OPUS_RESET_STATE); }

  private:
    const std::size_t channels_;
    std::vector<float> interleaved_;
    std::unique_ptr<OpusEncoder, decltype(&opus_encoder_destroy)> encoder_;
};

class OpusNetDecoder final : public NetDecoder
{
  public:
    OpusNetDecoder(BandWidth rate, std::size_t channels)
        : rate_(rate), channels_(channels), step_(static_cast<unsigned>(rate) / 400),
          interleaved_(channels > 1 ? channels * net_max_frames(rate) : 0),
          decoder_(opus_decoder_create(static_cast<int>(rate), static_cast<int>(channels), nullptr),
                   opus_decoder_destroy)
    {
        if (!decoder_)
            throw Error(RetCode::INVFMT);
    }

    NetCodec codec() const noexcept override { return NetCodec::Opus; }
    std::size_t initial_slot_bytes(std::size_t) const noexcept override { return 512; }

    std::size_t decode(View<const std::uint8_t> payload, OFBlock output) noexcept override
    {
        return decode_into(payload, output, false);
    }

    std::size_t conceal(std::size_t requested_frames, View<const std::uint8_t> next_payload,
                        OFBlock output, Loss loss) noexcept override
    {
        const auto frames = std::min(requested_frames, output.frames());
        if (loss == Loss::Pending)
        {
            // A late packet will still be decoded at this cursor, so leave the Opus state untouched.
            return fade(output.subblock(0, frames), rate_, last_);
        }
        const auto aligned = (frames + step_ - 1) / step_ * step_;
        const auto block = output.subblock(0, aligned);
        if (!next_payload.empty())
        {
            if (const auto decoded = decode_into(next_payload, block, true))
                return decoded;
        }
        if (const auto decoded = decode_into({}, block, false))
            return decoded;
        return fade(block, rate_, last_);
    }

    void reset() noexcept override
    {
        opus_decoder_ctl(decoder_.get(), OPUS_RESET_STATE);
        last_.fill(0.0f);
    }

  private:
    std::size_t decode_into(View<const std::uint8_t> payload, OFBlock output, bool fec) noexcept
    {
        assert(channels_ == 1 || output.frames() <= interleaved_.size() / channels_);
        auto *left = output.channel(0);
        auto *samples = channels_ == 1 ? left : interleaved_.data();
        const auto frames = opus_decode_float(decoder_.get(), payload.data(), static_cast<opus_int32>(payload.size()),
                                              samples, static_cast<int>(output.frames()), fec);
        if (frames <= 0)
            return 0;
        const auto decoded = output.subblock(0, frames);
        if (channels_ > 1)
        {
            auto *right = decoded.channel(1);
            for (std::size_t frame = 0; frame < decoded.frames(); ++frame)
            {
                left[frame] = interleaved_[2 * frame];
                right[frame] = interleaved_[2 * frame + 1];
            }
        }
        remember_last(decoded, last_);
        return frames;
    }

    const BandWidth rate_;
    const std::size_t channels_;
    const std::size_t step_;
    std::vector<float> interleaved_;
    std::unique_ptr<OpusDecoder, decltype(&opus_decoder_destroy)> decoder_;
    LastSamples last_{};
};

#endif

} // namespace

std::unique_ptr<NetEncoder> NetEncoder::create(NetCodec codec, PortSpec spec)
{
    assert(valid_format(spec.bandwidth, spec.channels) && spec.format == SampleFormat::F32P);
    if (codec == NetCodec::Pcm)
        return std::make_unique<PcmEncoder>(spec);
#ifdef AEREBORN_HAS_OPUS
    if (codec == NetCodec::Opus && opus_rate(spec.bandwidth))
        return std::make_unique<OpusNetEncoder>(spec);
#endif
    throw Error(RetCode::INVFMT);
}

std::unique_ptr<NetDecoder> NetDecoder::create(NetCodec codec, BandWidth rate, std::size_t channels)
{
    assert(valid_format(rate, channels));
    if (codec == NetCodec::Pcm)
        return std::make_unique<PcmDecoder>(rate, channels);
#ifdef AEREBORN_HAS_OPUS
    if (codec == NetCodec::Opus)
    {
        assert(opus_rate(rate));
        return std::make_unique<OpusNetDecoder>(rate, channels);
    }
#endif
    throw Error(RetCode::INVFMT);
}

ParseResult NetDecoder::inspect_payload(NetCodec codec, BandWidth rate, std::size_t channels,
                                        View<const std::uint8_t> payload, std::size_t &frames) noexcept
{
    frames = 0;
    if (!valid_format(rate, channels))
        return ParseResult::Invalid;
    if (codec == NetCodec::Pcm)
    {
        const auto stride = pcm_frame_bytes(channels);
        if (payload.size() % stride || payload.size() / stride > net_max_frames(rate))
            return ParseResult::Invalid;
        frames = payload.size() / stride;
        return frames ? ParseResult::Audio : ParseResult::Eos;
    }
#ifdef AEREBORN_HAS_OPUS
    if (codec == NetCodec::Opus)
    {
        if (!opus_rate(rate))
            return ParseResult::Invalid;
        if (payload.empty())
            return ParseResult::Eos;
        // Validate the frame lengths as well as the TOC duration before storing a packet.
        opus_int16 sizes[48];
        const auto count = opus_packet_parse(payload.data(), static_cast<opus_int32>(payload.size()),
                                             nullptr, nullptr, sizes, nullptr);
        if (count <= 0)
            return ParseResult::Invalid;
        const auto samples = static_cast<std::size_t>(
            count * opus_packet_get_samples_per_frame(payload.data(), static_cast<int>(rate)));
        if (samples > net_max_frames(rate))
            return ParseResult::Invalid;
        frames = samples;
        return ParseResult::Audio;
    }
#endif
    return ParseResult::UnsupportedCodec;
}

ParseResult aereborn::parse_net_packet(View<const std::uint8_t> datagram, AudioPacket &packet) noexcept
{
    if (datagram.size() < net_header_size || datagram.size() > net_max_rx_bytes || (datagram[0] & 0xF1) != 0xB1)
        return ParseResult::Invalid;
    const auto *src = datagram.data();
    const PacketHeader header{src[1], src[net_recv_token_offset], src[3],
                              static_cast<BandWidth>(read_le<std::uint32_t>(src + 4)),
                              read_le<std::uint32_t>(src + 8), read_le<std::uint32_t>(src + 12),
                              read_le<std::uint64_t>(src + 16), (src[0] & 0x0C) == 0x08,
                              (src[0] & 0x02) ? NetCodec::Pcm : NetCodec::Opus};
    const View<const std::uint8_t> payload{src + net_header_size, datagram.size() - net_header_size};
    std::size_t frames;
    const auto result = NetDecoder::inspect_payload(header.codec, header.rate, header.channels, payload, frames);
    if (result == ParseResult::Audio || result == ParseResult::Eos)
        packet = {header, frames, payload};
    return result;
}
