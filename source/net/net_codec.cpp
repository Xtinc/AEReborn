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

#ifdef AEREBORN_HAS_OPUS
bool opus_rate(BandWidth rate) noexcept
{
    return rate == BandWidth::Narrow || rate == BandWidth::Wide ||
           rate == BandWidth::SemiSuperWide || rate == BandWidth::Full;
}

#endif

} // namespace

BlockPeriod aereborn::net_packet_period(NetCodec codec, PortSpec spec, BlockPeriod graph_period) noexcept
{
    if (codec == NetCodec::Opus)
        return graph_period <= BlockPeriod::INR_10MS ? BlockPeriod::INR_10MS : BlockPeriod::INR_20MS;
    for (const auto period : {BlockPeriod::INR_20MS, BlockPeriod::INR_10MS})
        if (period <= graph_period &&
            net_header_size + max_block_frames(spec.bandwidth, period) * pcm_frame_bytes(spec.channels) <= net_max_tx_bytes)
            return period;
    return BlockPeriod::INR_05MS;
}

std::size_t aereborn::net_initial_slot_bytes(NetCodec codec, BandWidth rate, std::size_t channels,
                                            std::size_t packet_frames) noexcept
{
    if (codec == NetCodec::Opus)
        return 512;
    return max_block_frames(rate, net_frames_period(rate, packet_frames)) * pcm_frame_bytes(channels);
}

NetEncoder::NetEncoder(NetCodec codec, PortSpec spec)
    : spec_(spec.bandwidth, spec.channels, SampleFormat::S16LE)
{
    assert(valid_format(spec.bandwidth, spec.channels) && spec.format == SampleFormat::F32P);
    if (codec == NetCodec::Pcm)
        return;
#ifdef AEREBORN_HAS_OPUS
    if (codec == NetCodec::Opus && opus_rate(spec.bandwidth))
    {
        if (spec.channels > 1)
            interleaved_.resize(spec.channels * net_max_frames(spec.bandwidth));
        opus_ = {opus_encoder_create(static_cast<int>(spec.bandwidth), static_cast<int>(spec.channels),
                                     OPUS_APPLICATION_VOIP, nullptr), opus_encoder_destroy};
        if (!opus_)
            throw Error(RetCode::INVFMT);
        opus_encoder_ctl(opus_.get(), OPUS_SET_INBAND_FEC(1));
        opus_encoder_ctl(opus_.get(), OPUS_SET_PACKET_LOSS_PERC(10));
        opus_encoder_ctl(opus_.get(), OPUS_SET_DTX(0));
        opus_encoder_ctl(opus_.get(), OPUS_SET_COMPLEXITY(5));
        const bool stereo = spec.channels == 2;
        const auto bitrate = spec.bandwidth == BandWidth::Narrow ? (stereo ? 40000 : 24000)
                           : spec.bandwidth == BandWidth::Wide ? (stereo ? 56000 : 32000)
                           : spec.bandwidth == BandWidth::SemiSuperWide ? (stereo ? 80000 : 48000)
                                                                      : (stereo ? 112000 : 64000);
        opus_encoder_ctl(opus_.get(), OPUS_SET_BITRATE(bitrate));
        return;
    }
#endif
    throw Error(RetCode::INVFMT);
}

std::size_t NetEncoder::encode(IFBlock input, View<std::uint8_t> output) noexcept
{
#ifdef AEREBORN_HAS_OPUS
    if (opus_)
    {
        const auto frames = input.frames();
        assert(input.channels() == spec_.channels);
        const auto *left = input.channel(0);
        const auto *samples = left;
        if (spec_.channels > 1)
        {
            assert(frames <= interleaved_.size() / spec_.channels);
            const auto *right = input.channel(1);
            for (std::size_t frame = 0; frame < frames; ++frame)
            {
                interleaved_[2 * frame] = left[frame];
                interleaved_[2 * frame + 1] = right[frame];
            }
            samples = interleaved_.data();
        }
        const auto bytes = opus_encode_float(opus_.get(), samples, static_cast<int>(frames),
                                             output.data(), static_cast<opus_int32>(output.size()));
        return bytes > 0 ? static_cast<std::size_t>(bytes) : 0;
    }
#endif
    const auto bytes = input.frames() * frame_bytes(spec_);
    if (bytes > output.size())
        return 0;
    encode_pcm(input, {output.data(), spec_, input.frames()});
    return bytes;
}

void NetEncoder::reset() noexcept
{
#ifdef AEREBORN_HAS_OPUS
    if (opus_)
        opus_encoder_ctl(opus_.get(), OPUS_RESET_STATE);
#endif
}

NetDecoder::NetDecoder(NetCodec codec, BandWidth rate, std::size_t channels)
    : spec_(rate, channels, SampleFormat::S16LE)
{
    assert(valid_format(rate, channels));
    if (codec == NetCodec::Pcm)
        return;
#ifdef AEREBORN_HAS_OPUS
    if (codec == NetCodec::Opus && opus_rate(rate))
    {
        if (channels > 1)
            interleaved_.resize(channels * net_max_frames(rate));
        opus_ = {opus_decoder_create(static_cast<int>(rate), static_cast<int>(channels), nullptr), opus_decoder_destroy};
        if (opus_)
            return;
    }
#endif
    throw Error(RetCode::INVFMT);
}

std::size_t NetDecoder::decode(View<const std::uint8_t> payload, OFBlock output) noexcept
{
#ifdef AEREBORN_HAS_OPUS
    if (opus_)
        return decode_opus(payload, output, false);
#endif
    decode_pcm({payload.data(), spec_, output.frames()}, output);
    remember_last(output, last_);
    return output.frames();
}

std::size_t NetDecoder::conceal(std::size_t requested_frames, View<const std::uint8_t> next_payload,
                               OFBlock output, Loss loss) noexcept
{
    const auto frames = std::min(requested_frames, output.frames());
    if (!frames)
        return 0;
#ifdef AEREBORN_HAS_OPUS
    if (opus_ && loss == Loss::Confirmed)
    {
        const std::size_t step = static_cast<std::size_t>(static_cast<unsigned>(spec_.bandwidth) / 400);
        const std::size_t max_aligned = (std::min(output.frames(), net_max_frames(spec_.bandwidth)) / step) * step;
        if (max_aligned > 0)
        {
            const auto aligned = std::min(max_aligned, ((frames + step - 1) / step) * step);
            const auto block = output.subblock(0, aligned);
            if (!next_payload.empty())
                if (const auto decoded = decode_opus(next_payload, block, true))
                    return decoded;
            if (const auto decoded = decode_opus({}, block, false))
                return decoded;
            return fade(block, spec_.bandwidth, last_);
        }
    }
#else
    (void)next_payload;
    (void)loss;
#endif
    return fade(output.subblock(0, frames), spec_.bandwidth, last_);
}

void NetDecoder::reset() noexcept
{
#ifdef AEREBORN_HAS_OPUS
    if (opus_)
        opus_decoder_ctl(opus_.get(), OPUS_RESET_STATE);
#endif
    last_.fill(0.0f);
}

#ifdef AEREBORN_HAS_OPUS
std::size_t NetDecoder::decode_opus(View<const std::uint8_t> payload, OFBlock output, bool fec) noexcept
{
    assert(spec_.channels == 1 || output.frames() <= interleaved_.size() / spec_.channels);
    auto *left = output.channel(0);
    auto *samples = spec_.channels == 1 ? left : interleaved_.data();
    const auto frames = opus_decode_float(opus_.get(), payload.data(), static_cast<opus_int32>(payload.size()),
                                          samples, static_cast<int>(output.frames()), fec);
    if (frames <= 0)
        return 0;
    const auto decoded = output.subblock(0, frames);
    if (spec_.channels > 1)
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
#endif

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
    if (datagram.size() < net_header_size || datagram.size() > net_max_rx_bytes || (datagram[0] & net_header_magic_mask) != net_header_magic)
        return ParseResult::Invalid;
    const auto *src = datagram.data();
    const PacketHeader header{src[1], src[net_recv_token_offset], src[3],
                              static_cast<BandWidth>(read_le<std::uint32_t>(src + 4)),
                              read_le<std::uint32_t>(src + 8), read_le<std::uint32_t>(src + 12),
                              read_le<std::uint64_t>(src + 16), (src[0] & net_priority_mask) == net_high_priority,
                              (src[0] & net_pcm_flag) ? NetCodec::Pcm : NetCodec::Opus};
    const View<const std::uint8_t> payload{src + net_header_size, datagram.size() - net_header_size};
    std::size_t frames;
    const auto result = NetDecoder::inspect_payload(header.codec, header.rate, header.channels, payload, frames);
    if (result == ParseResult::Audio || result == ParseResult::Eos)
        packet = {header, frames, payload};
    return result;
}
