#include "matrix.h"
#include "core/audio_primitives.h"
#include <algorithm>
#include <cmath>
#include <iomanip>
#include <locale>
#include <sstream>
using namespace aereborn;

namespace
{

float interpolate_gain(double start, double target, std::size_t position, std::size_t total, double scale) noexcept
{
    // Scale after adding the weighted endpoints so exact crossings stay zero with fused multiply-add.
    return static_cast<float>((start * (total - position) + target * position) * scale);
}

void accumulate_ramp(float *dst, const float *src, std::size_t frames, float coefficient, float start, float target,
                     std::size_t position, std::size_t total) noexcept
{
    const auto scale = 1.0 / total;
    const auto ramp = std::min(frames, total - position - 1);
    for (std::size_t frame = 0; frame < ramp; ++frame)
    {
        const auto gain = coefficient * interpolate_gain(start, target, position + frame + 1, total, scale);
        if (gain != 0.0f)
            dst[frame] += src[frame] * gain;
    }
    const auto end_gain = coefficient * target;
    if (end_gain != 0.0f)
        for (auto frame = ramp; frame < frames; ++frame)
            dst[frame] += src[frame] * end_gain;
}

} // namespace

Matrix::Matrix(BandWidth rate, std::size_t channels, float gain)
    : NodeT({PortSpec(rate, channels, SampleFormat::F32P)}, {PortSpec(rate, channels, SampleFormat::F32P)}),
      target_(gain), ramp_target_(gain)
{
    if (!inputs()[0].valid() || !std::isfinite(gain))
        throw Error(RetCode::EPARAM, "Invalid matrix specification");
    if (channels > coefficients_.max_size() / channels)
        throw Error(RetCode::TOOLARGE, "Channel matrix exceeds supported size");
    coefficients_.resize(channels * channels, 0.0f);
    for (std::size_t ch = 0; ch < channels; ++ch)
        coefficients_[ch * channels + ch] = 1.0f;
}
Matrix::Matrix(BandWidth rate, std::size_t input_channels, std::size_t output_channels, View<const float> coefficients,
               float gain)
    : NodeT({PortSpec(rate, input_channels, SampleFormat::F32P)},
            {PortSpec(rate, output_channels, SampleFormat::F32P)}),
      target_(gain), ramp_target_(gain)
{
    if (!inputs()[0].valid() || !outputs()[0].valid() || !std::isfinite(gain))
        throw Error(RetCode::EPARAM, "Invalid matrix specification");
    if (output_channels > coefficients_.max_size() / input_channels)
        throw Error(RetCode::TOOLARGE, "Channel matrix exceeds supported size");
    if (coefficients.size() != input_channels * output_channels)
        throw Error(RetCode::EPARAM, "Channel matrix dimensions do not match coefficients");
    for (const auto value : coefficients)
        if (!std::isfinite(value))
            throw Error(RetCode::EPARAM, "Matrix coefficients must be finite");
    coefficients_.assign(coefficients.begin(), coefficients.end());
}
Matrix::Matrix(BandWidth rate, std::size_t input_channels, std::size_t output_channels,
               std::initializer_list<float> coefficients, float gain)
    : Matrix(rate, input_channels, output_channels, {coefficients.begin(), coefficients.size()}, gain)
{
}
void Matrix::set_gain(float gain)
{
    if (!std::isfinite(gain))
        throw Error(RetCode::EPARAM);
    target_.store(gain, std::memory_order_release);
}
float Matrix::gain() const noexcept
{
    return target_.load(std::memory_order_acquire);
}
void Matrix::prepare(BlockPeriod)
{
    reset();
}
void Matrix::reset() noexcept
{
    ramp_target_ = target_.load(std::memory_order_acquire);
    ramp_position_ = ramp_frames_;
}
void Matrix::process(const ProcessContext &context) noexcept
{
    const auto output = context.outputs[0].f32p_view();
    const auto frames = output.frames();
    if (frames == 0)
        return;
    const auto target = target_.load(std::memory_order_acquire);
    if (!context.has_input(0))
    {
        context.silence_output(0);
        ramp_target_ = target;
        ramp_position_ = ramp_frames_;
        return;
    }
    if (target != ramp_target_)
    {
        ramp_start_ = ramp_position_ == ramp_frames_ ? ramp_target_
            : interpolate_gain(ramp_start_, ramp_target_, ramp_position_, ramp_frames_, 1.0 / ramp_frames_);
        ramp_target_ = target;
        ramp_frames_ = frames;
        if (context.block_period < BlockPeriod::INR_05MS)
            ramp_frames_ = std::max(frames, max_block_frames(inputs()[0].bandwidth, BlockPeriod::INR_05MS));
        ramp_position_ = 0;
    }
    const bool steady = ramp_position_ == ramp_frames_;
    if (steady && target == 0.0f)
    {
        context.silence_output(0);
        return;
    }
    context.set_output_active(0, true);
    const auto input = context.inputs[0].f32p_view();
    if (steady)
    {
        apply_channel_map(input, output, {coefficients_.data(), coefficients_.size()}, target);
        return;
    }

    const auto input_channels = input.channels();
    for (std::size_t dst_ch = 0; dst_ch < output.channels(); ++dst_ch)
    {
        auto *dst = output.channel(dst_ch);
        const auto *row = coefficients_.data() + dst_ch * input_channels;
        std::fill_n(dst, frames, 0.0f);
        for (std::size_t src_ch = 0; src_ch < input_channels; ++src_ch)
        {
            const auto coefficient = row[src_ch];
            if (coefficient == 0.0f)
                continue;
            const auto *src = input.channel(src_ch);
            accumulate_ramp(dst, src, frames, coefficient, ramp_start_, ramp_target_, ramp_position_, ramp_frames_);
        }
    }
    ramp_position_ += std::min(frames, ramp_frames_ - ramp_position_);
}
void Matrix::inspect(DiagWriter &out) const
{
    const auto target = gain();
    std::ostringstream summary;
    summary.imbue(std::locale::classic());
    summary << "gain=" << std::fixed << std::setprecision(2) << target;
    if (target == 0.0f)
        summary << " [MUTE]";
    out.field_double("gain", target);
    out.field_string("summary", summary.str().c_str());
}
