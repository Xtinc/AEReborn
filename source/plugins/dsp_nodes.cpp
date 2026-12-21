#include "dsp_nodes.h"
#include "core/audio_primitives.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>

using namespace aereborn;

Convert::Convert(PortSpec input, PortSpec output)
    : NodeT({input}, {output}), same_spec_(input == output)
{
    if (!input.valid() || !output.valid() || input.channels != output.channels)
        throw Error(RetCode::EPARAM, "Invalid converter port specifications");
}

void Convert::prepare(BlockPeriod period)
{
    if (!is_block_period(period))
        throw Error(RetCode::EPARAM);
    if (same_spec_)
        return;
    const auto input = inputs()[0], output = outputs()[0];
    const auto in_pcm = input.format != SampleFormat::F32P;
    const auto out_pcm = output.format != SampleFormat::F32P;
    const auto fir = input.bandwidth != output.bandwidth;
    Buffer decoded, resampled;
    if (in_pcm && (fir || out_pcm))
        decoded.resize(input.channels, max_block_frames(input.bandwidth, period));
    if (fir)
    {
        if (out_pcm)
            resampled.resize(output.channels, max_block_frames(output.bandwidth, period));
        resampler_.prepare(input.channels, input.bandwidth, output.bandwidth);
    }
    decoded_ = std::move(decoded);
    resampled_ = std::move(resampled);
    tail_remaining_ = 0;
}

void Convert::process(const ProcessContext &context) noexcept
{
    const auto input = context.inputs[0];
    const auto output = context.outputs[0];
    const bool active = context.has_input(0);
    if (!active && tail_remaining_ == 0)
    {
        context.silence_output(0);
        return;
    }
    context.set_output_active(0, true);

    if (same_spec_)
    {
        // The byte copy preserves float bit patterns and PCM padding.
        const auto bytes = input.byte_view();
        if (!bytes.empty())
            std::memcpy(output.byte_view().data(), bytes.data(), bytes.size());
        return;
    }

    const auto in_pcm = input.spec().format != SampleFormat::F32P;
    const auto out_pcm = output.spec().format != SampleFormat::F32P;
    const auto fir = resampler_.needs_fir();
    IFBlock source;
    if (in_pcm)
    {
        const auto decoded = fir || out_pcm ? decoded_.block(input.frames()) : output.f32p_view();
        decode_pcm(input, decoded);
        source = decoded;
    }
    else
        source = input.f32p_view();

    if (fir)
    {
        // The block that finishes the flush may still contain tail samples.
        tail_remaining_ =
            active ? resampler_.tail_frames() : tail_remaining_ - std::min(tail_remaining_, input.frames());
        const auto dest = out_pcm ? resampled_.block(output.frames()) : output.f32p_view();
        resampler_.process_tick(source, dest, context.block_period, context.tick_position);
        source = dest;
    }
    if (out_pcm)
        encode_pcm(source, output);
}

void Convert::reset() noexcept
{
    resampler_.reset();
    tail_remaining_ = 0;
}

Delay::Delay(PortSpec spec, std::uint32_t delay_ms) : AutoSpecNode(spec), delay_ms_(delay_ms)
{
    if (spec.format != SampleFormat::F32P)
        throw Error(RetCode::INVFMT);
    const auto frames = frames_ceil(spec.bandwidth, std::chrono::milliseconds(delay_ms));
    constexpr std::size_t max_samples = 64 * 1024 * 1024 / sizeof(float);
    if (frames > max_samples / spec.channels)
        throw Error(RetCode::TOOLARGE);
    frames_ = static_cast<std::size_t>(frames);
}

void Delay::prepare(BlockPeriod)
{
    if (frames_)
        history_.resize(inputs()[0].channels, frames_);
    active_.assign(frames_, 0);
    cursor_ = 0;
}

void Delay::reset() noexcept
{
    history_.clear();
    std::fill(active_.begin(), active_.end(), 0);
    cursor_ = 0;
}

void Delay::process(const ProcessContext &context) noexcept
{
    const auto input = context.inputs[0].f32p_view();
    const auto output = context.outputs[0].f32p_view();
    const bool active = context.has_input(0);
    // Only the prefix needs history. A shorter delay (including zero) leaves
    // part of the current input in this same output block.
    const auto buffered = std::min(frames_, input.frames());
    const auto direct = input.frames() - buffered;
    if (direct)
        for (std::size_t ch = 0; ch < input.channels(); ++ch)
            std::copy_n(input.channel(ch), direct, output.channel(ch) + buffered);

    const auto history = history_.block(frames_);
    bool output_active = direct && active;
    for (std::size_t offset = 0; offset < buffered;)
    {
        const auto count = std::min(frames_ - cursor_, buffered - offset);
        for (std::size_t ch = 0; ch < input.channels(); ++ch)
        {
            auto *slot = history.channel(ch) + cursor_;
            std::copy_n(slot, count, output.channel(ch) + offset);
            std::copy_n(input.channel(ch) + direct + offset, count, slot);
        }
        // Preserve the activity of the delayed samples, including the tail after input stops.
        auto *flags = active_.data() + cursor_;
        output_active = output_active || std::find(flags, flags + count, 1) != flags + count;
        std::fill_n(flags, count, active);
        offset += count;
        cursor_ += count;
        if (cursor_ == frames_)
            cursor_ = 0;
    }
    context.set_output_active(0, output_active);
}

void Delay::inspect(DiagWriter &out) const
{
    out.field_string("summary", ("delay=" + std::to_string(delay_ms_) + "ms").c_str());
    out.field_uint("delay_ms", delay_ms_);
    if (inputs()[0] != PortSpec{})
        out.field_uint("delay_frames", frames_);
}

namespace
{

void accumulate_ramp(float *dst, const float *src, std::size_t frames, float coefficient,
                     double start, double target) noexcept
{
    const auto scale = 1.0 / frames;
    const auto last = frames - 1;
    for (std::size_t frame = 0; frame < last; ++frame)
    {
        // Scale after adding the weighted endpoints so exact crossings stay zero.
        const auto gain = coefficient * static_cast<float>((start * (last - frame) + target * (frame + 1)) * scale);
        if (gain != 0.0f)
            dst[frame] += src[frame] * gain;
    }
    const auto end_gain = coefficient * static_cast<float>(target);
    if (end_gain != 0.0f)
        dst[last] += src[last] * end_gain;
}

} // namespace

Matrix::Matrix(BandWidth rate, std::size_t channels, float gain)
    : Matrix(rate, ae_map{channels, channels, nullptr}, gain)
{
}

Matrix::Matrix(BandWidth rate, ae_map map, float gain)
    : NodeT({PortSpec(rate, map.inputs, SampleFormat::F32P)}, {PortSpec(rate, map.outputs, SampleFormat::F32P)}),
      target_(gain), applied_gain_(gain)
{
    if (!is_bandwidth(rate) || !std::isfinite(gain))
        throw Error(RetCode::EPARAM, "Invalid matrix specification");
    coefficients_ = channel_weights(map);
}

static ae_map checked_map(std::size_t inputs, std::size_t outputs, std::initializer_list<float> weights)
{
    if (!inputs || weights.size() / inputs != outputs || weights.size() % inputs)
        throw Error(RetCode::EPARAM, "Channel matrix dimensions do not match coefficients");
    return {inputs, outputs, weights.begin()};
}

Matrix::Matrix(BandWidth rate, std::size_t inputs, std::size_t outputs,
               std::initializer_list<float> coefficients, float gain)
    : Matrix(rate, checked_map(inputs, outputs, coefficients), gain)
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
    applied_gain_ = gain();
}
void Matrix::process(const ProcessContext &context) noexcept
{
    const auto output = context.outputs[0].f32p_view();
    const auto frames = output.frames();
    if (frames == 0)
        return;
    const auto target = target_.load(std::memory_order_acquire);
    const auto start = applied_gain_;
    applied_gain_ = target;
    const bool steady = start == target;
    if (!context.has_input(0) || (steady && target == 0.0f))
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
            accumulate_ramp(dst, src, frames, coefficient, start, target);
        }
    }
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
    // Same row-major layout as ae_map, before applying the node gain.
    out.begin_array("weights");
    for (const auto coefficient : coefficients_)
        out.field_double(nullptr, coefficient);
    out.end_array();
}

namespace
{

PortSpec mixer_output(BandWidth rate, std::size_t channels, std::size_t inputs)
{
    const PortSpec spec(rate, channels, SampleFormat::F32P);
    if (!spec.valid() || inputs == 0)
        throw Error(RetCode::EPARAM, "Mixer needs valid ports and at least one input");
    if (inputs > Mixer::max_inputs)
        throw Error(RetCode::TOOLARGE);
    return spec;
}

std::uint64_t checked_bit(std::size_t input, std::size_t count)
{
    if (input >= count)
        throw Error(RetCode::EPORT);
    return port_bit(input);
}

template <bool FadeOut>
void accumulate_ramp(OFBlock output, IFBlock input, double scale) noexcept
{
    const auto last = output.frames() - 1;
    for (std::size_t ch = 0; ch < output.channels(); ++ch)
    {
        auto *dst = output.channel(ch);
        const auto *src = input.channel(ch);
        for (std::size_t frame = 0; frame < last; ++frame)
        {
            const auto step = FadeOut ? last - frame : frame + 1;
            dst[frame] += src[frame] * static_cast<float>(step * scale);
        }
        // The final frame reaches unity on fade-in. At zero gain no source read is needed.
        if (!FadeOut)
            dst[last] += src[last];
    }
}
} // namespace

constexpr std::size_t Mixer::default_inputs;
constexpr std::size_t Mixer::max_inputs;

Mixer::Mixer(BandWidth rate, std::size_t channels, std::size_t inputs)
    : output_(mixer_output(rate, channels, inputs)), inputs_(inputs, output_)
{
}
View<const PortSpec> Mixer::inputs() const noexcept
{
    return {inputs_.data(), inputs_.size()};
}
View<const PortSpec> Mixer::outputs() const noexcept
{
    return {&output_, 1};
}

void Mixer::set_high_priority(std::size_t input, bool high)
{
    set_port_bit(high_, checked_bit(input, inputs_.size()), high, std::memory_order_release);
}

bool Mixer::high_priority(std::size_t input) const
{
    const auto bit = checked_bit(input, inputs_.size());
    return (high_.load(std::memory_order_acquire) & bit) != 0;
}

bool Mixer::suppressed(std::size_t input) const
{
    const auto bit = checked_bit(input, inputs_.size());
    return (suppressed_.load(std::memory_order_relaxed) & bit) != 0;
}

void Mixer::prepare(BlockPeriod)
{
    reset();
}

void Mixer::reset() noexcept
{
    was_suppressed_ = 0;
    suppressed_.store(0, std::memory_order_relaxed);
}

void Mixer::process(const ProcessContext &context) noexcept
{
    const auto output = context.outputs[0].f32p_view();
    const auto frames = output.frames();
    if (frames == 0)
        return;

    const auto high = high_.load(std::memory_order_acquire);
    const auto count = inputs_.size();
    std::uint64_t suppress = 0;
    if (high)
    {
        const auto normal = (~std::uint64_t{0} >> (max_inputs - count)) & ~high;
        if (normal)
        {
            for (std::size_t i = 0; i < count; ++i)
            {
                if ((high & port_bit(i)) && context.has_input(i))
                {
                    suppress = normal;
                    break;
                }
            }
        }
    }

    const auto steady_suppressed = was_suppressed_ & suppress;
    const auto fading = was_suppressed_ ^ suppress;
    double scale = 0.0;
    output.clear();
    bool emitted = false;
    std::uint64_t suppressed = 0;
    for (std::size_t i = 0; i < count; ++i)
    {
        const auto bit = port_bit(i);
        if (!context.has_input(i))
            continue;
        suppressed |= suppress & bit;
        if (steady_suppressed & bit)
            continue;

        emitted = true;
        const auto input = context.inputs[i].f32p_view();
        if (!(fading & bit))
        {
            accumulate_unity(output, input);
            continue;
        }
        if (scale == 0.0)
            scale = 1.0 / frames;
        if (suppress & bit)
            accumulate_ramp<true>(output, input, scale);
        else
            accumulate_ramp<false>(output, input, scale);
    }
    if (was_suppressed_ | suppress)
        suppressed_.store(suppressed, std::memory_order_relaxed);
    // Align offline normal inputs with the current suppression before they return.
    was_suppressed_ = suppress;
    context.set_output_active(0, emitted);
}
void Mixer::inspect(DiagWriter &out) const
{
    const auto high = high_.load(std::memory_order_acquire);
    const auto suppressed = suppressed_.load(std::memory_order_relaxed);
    out.begin_array("slots");
    for (std::size_t i = 0; i < inputs_.size(); ++i)
    {
        out.begin_object();
        const auto bit = port_bit(i);
        out.field_bool("high", (high & bit) != 0);
        out.field_bool("suppressed", (suppressed & bit) != 0);
        out.end_object();
    }
    out.end_array();
}

namespace
{

void clear_history(MeterStats &stats) noexcept
{
    stats.peak_hold = 0.0f;
    stats.clip_samples = 0;
    stats.nonfinite_samples = 0;
}

double dbfs(float amplitude) noexcept
{
    return amplitude > 0.0f ? 20.0 * std::log10(static_cast<double>(amplitude))
                           : -std::numeric_limits<double>::infinity();
}

void write_level(std::ostream &out, const char *label, double level)
{
    out << label << '=';
    if (std::isfinite(level))
        out << level << "dB";
    else
        out << '-';
}

} // namespace

Meter::Meter(BandWidth rate, std::size_t channels)
    : NodeT({PortSpec(rate, channels, SampleFormat::F32P)}, {})
{
    if (!inputs()[0].valid())
        throw Error(RetCode::EPARAM, "Invalid meter specification");
}

void Meter::prepare(BlockPeriod period)
{
    if (!is_block_period(period))
        throw Error(RetCode::EPARAM);
    reset();
}

void Meter::process(const ProcessContext &context) noexcept
{
    const auto input = context.inputs[0].f32p_view();
    MeterStats block;
    block.active = context.has_input(0) && input.frames() != 0;
    if (block.active)
    {
        double sum = 0.0;
        std::size_t valid = 0;
        for (std::size_t channel = 0; channel < input.channels(); ++channel)
        {
            const auto *samples = input.channel(channel);
            for (std::size_t frame = 0; frame < input.frames(); ++frame)
            {
                const auto sample = samples[frame];
                if (!std::isfinite(sample))
                {
                    ++block.nonfinite_samples;
                    continue;
                }
                const auto amplitude = std::abs(sample);
                block.peak = std::max(block.peak, amplitude);
                block.clip_samples += amplitude >= 1.0f;
                sum += static_cast<double>(sample) * sample;
                ++valid;
            }
        }
        if (valid)
            block.rms = static_cast<float>(std::sqrt(sum / valid));
    }

    const std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (lock && reset_pending_)
    {
        clear_history(local_);
        reset_pending_ = false;
    }
    block.peak_hold = std::max(local_.peak_hold, block.peak);
    block.clip_samples += local_.clip_samples;
    block.nonfinite_samples += local_.nonfinite_samples;
    local_ = block;
    if (lock)
        published_ = block;
}

MeterStats Meter::stats() const noexcept
{
    const std::lock_guard<std::mutex> lock(mutex_);
    return published_;
}

void Meter::reset_hold() noexcept
{
    const std::lock_guard<std::mutex> lock(mutex_);
    clear_history(published_);
    reset_pending_ = true;
}

void Meter::reset() noexcept
{
    const std::lock_guard<std::mutex> lock(mutex_);
    local_ = {};
    published_ = {};
    reset_pending_ = false;
}

void Meter::inspect(DiagWriter &out) const
{
    const auto reading = stats();
    const auto peak = dbfs(reading.peak);
    const auto rms = dbfs(reading.rms);
    const auto hold = dbfs(reading.peak_hold);
    std::ostringstream summary;
    summary.imbue(std::locale::classic());
    summary << std::fixed << std::setprecision(1);
    if (reading.active)
    {
        write_level(summary, "peak", peak);
        summary << ' ';
        write_level(summary, "rms", rms);
    }
    else
        summary << "inactive";
    if (reading.active || reading.peak_hold > 0.0f)
    {
        summary << ' ';
        write_level(summary, "hold", hold);
    }
    out.field_string("summary", summary.str().c_str());
    if (reading.clip_samples || reading.nonfinite_samples)
    {
        out.begin_array("alerts");
        if (reading.clip_samples)
            out.field_string(nullptr, ("clip=" + std::to_string(reading.clip_samples)).c_str());
        if (reading.nonfinite_samples)
            out.field_string(nullptr, ("nonfinite=" + std::to_string(reading.nonfinite_samples)).c_str());
        out.end_array();
    }
    out.begin_object("meter");
    out.field_bool("active", reading.active);
    out.field_double("peak_dbfs", peak);
    out.field_double("rms_dbfs", rms);
    out.field_double("hold_dbfs", hold);
    out.field_double("peak", reading.peak);
    out.field_double("rms", reading.rms);
    out.field_double("hold", reading.peak_hold);
    out.field_uint("clip_samples", reading.clip_samples);
    out.field_uint("nonfinite_samples", reading.nonfinite_samples);
    out.end_object();
}

namespace
{

constexpr double nlms_regularization = 1e-4;
constexpr double nlms_min_ref_power = 1e-8;
constexpr double nlms_min_step = 0.005;
constexpr double nlms_max_step = 0.5;
constexpr float nlms_leak_decay = 1.0f - 1e-5f;
constexpr float nlms_grad_beta = 0.995f;
constexpr float nlms_grad_alpha = 1.0f - nlms_grad_beta;

// Independent accumulators let the compiler vectorize the two tap reductions
// without relaxing floating-point rules for the rest of the filter.
template <typename Sample>
double nlms_energy(std::size_t length, Sample sample) noexcept
{
    double sums[4]{};
    std::size_t k = 0;
    for (; k + 4 <= length; k += 4)
    {
        for (std::size_t lane = 0; lane < 4; ++lane)
        {
            const double value = sample(k + lane, lane);
            sums[lane] += value * value;
        }
    }
    double sum = (sums[0] + sums[1]) + (sums[2] + sums[3]);
    for (; k < length; ++k)
    {
        const double value = sample(k, 0);
        sum += value * value;
    }
    return sum;
}

void copy_sanitized(float *dst, const float *src, std::size_t frames) noexcept
{
    for (std::size_t i = 0; i < frames; ++i)
        dst[i] = std::isfinite(src[i]) ? src[i] : 0.0f;
}

} // namespace

constexpr std::size_t Nlms::default_taps;
constexpr std::size_t Nlms::max_taps;

Nlms::Nlms(BandWidth rate, std::size_t channels, std::size_t filter_length)
    : NodeT({PortSpec(rate, channels, SampleFormat::F32P), PortSpec(rate, channels, SampleFormat::F32P)},
            {PortSpec(rate, channels, SampleFormat::F32P)}),
      length_(filter_length)
{
    if (!inputs()[0].valid() || filter_length == 0)
        throw Error(RetCode::EPARAM, "Invalid NLMS filter specification");
    // Bound work per second independently of the engine period. Divide first
    // so even untrusted channel and tap counts cannot overflow the check.
    constexpr auto tap_rate_limit = max_taps * static_cast<std::size_t>(BandWidth::Full);
    const auto total_taps = tap_rate_limit / static_cast<std::size_t>(rate);
    // Short filters still pay the per-sample normalization and step-control cost.
    const auto charged_taps = std::max<std::size_t>(64, filter_length);
    if (filter_length > max_taps || charged_taps > total_taps / channels)
        throw Error(RetCode::TOOLARGE, "NLMS filter length or total tap rate exceeds supported limit");
    weights_.resize(channels * filter_length, 0.0f);
    grad_avg_.resize(channels * filter_length, 0.0f);
    stats_.resize(channels);
}

void Nlms::prepare(BlockPeriod period)
{
    if (!is_block_period(period))
        throw Error(RetCode::EPARAM);
    const auto frames = max_block_frames(inputs()[0].bandwidth, period);
    history_.resize(inputs()[0].channels, length_ - 1 + frames);
    tail_remaining_ = 0; // Buffer::resize already zeroed the delay line.
    reset();
}

void Nlms::clear_channel(std::size_t channel) noexcept
{
    std::fill_n(weights_.data() + channel * length_, length_, 0.0f);
    std::fill_n(grad_avg_.data() + channel * length_, length_, 0.0f);
    stats_[channel] = {};
}

void Nlms::reset() noexcept
{
    if (tail_remaining_)
        history_.clear();
    tail_remaining_ = 0;
    for (std::size_t ch = 0; ch < stats_.size(); ++ch)
        clear_channel(ch);
}

void Nlms::filter(std::size_t channel, const float *primary, const float *history,
                  float *output, std::size_t frames) noexcept
{
    auto *w = weights_.data() + channel * length_;
    auto *avg = grad_avg_.data() + channel * length_;
    auto &stats = stats_[channel];

    for (std::size_t n = 0; n < frames; ++n)
    {
        const float d = primary[n];
        if (!std::isfinite(d))
        {
            output[n] = 0.0f;
            continue;
        }

        // Accumulate energy with the prediction so a large sample leaving the
        // window cannot cancel the remaining energy through roundoff.
        const auto *x = history + n;
        float prediction[4]{};
        const double power = nlms_energy(length_, [&](std::size_t k, std::size_t lane) {
            prediction[lane] += w[k] * x[k];
            return x[k];
        });
        const float y = (prediction[0] + prediction[1]) + (prediction[2] + prediction[3]);
        const float e = d - y;
        if (!std::isfinite(e))
        {
            clear_channel(channel);
            output[n] = d;
            continue;
        }
        output[n] = e;
        if (power <= nlms_min_ref_power)
            continue;

        const double scale = e / (nlms_regularization + power);
        // Skip an unrepresentable normalized error before it contaminates the EMA.
        if (std::abs(scale) > std::numeric_limits<float>::max())
            continue;

        const float g_scale = static_cast<float>(scale);
        const double avg_norm_sq = nlms_energy(length_, [&](std::size_t k, std::size_t) {
            avg[k] = nlms_grad_beta * avg[k] + nlms_grad_alpha * (g_scale * x[k]);
            return avg[k];
        });

        // Coherent gradients increase the step. Weight corrects the initial EMA bias.
        stats.power = nlms_grad_beta * stats.power + nlms_grad_alpha * scale * scale * power;
        stats.weight = nlms_grad_beta * stats.weight + nlms_grad_alpha;
        const double coherence = std::min(1.0, avg_norm_sq / (stats.weight * stats.power + 1e-12));
        const double mu = nlms_min_step + (nlms_max_step - nlms_min_step) * coherence;
        const float gain = static_cast<float>(mu * scale);
        for (std::size_t k = 0; k < length_; ++k)
            w[k] = nlms_leak_decay * w[k] + gain * x[k];
    }
}

void Nlms::process(const ProcessContext &context) noexcept
{
    const auto output = context.outputs[0].f32p_view();
    const auto frames = output.frames();
    const bool primary_active = context.has_input(0);
    const bool ref_active = context.has_input(1);
    if (primary_active)
        context.set_output_active(0, true);
    else
        context.silence_output(0);
    if (frames == 0)
        return;

    const auto primary = context.inputs[0].f32p_view();
    if (!ref_active && tail_remaining_ == 0)
    {
        if (primary_active)
            for (std::size_t ch = 0; ch < output.channels(); ++ch)
                copy_sanitized(output.channel(ch), primary.channel(ch), frames);
        return;
    }

    // Keep the delay line advancing during primary gaps, but freeze adaptation.
    const auto reference = context.inputs[1].f32p_view();
    const auto tail = length_ - 1;
    const auto history = history_.block(history_.capacity());
    for (std::size_t offset = 0; offset < frames;)
    {
        const auto chunk = std::min(history.frames() - tail, frames - offset);
        for (std::size_t ch = 0; ch < output.channels(); ++ch)
        {
            auto *h = history.channel(ch);
            if (ref_active)
                copy_sanitized(h + tail, reference.channel(ch) + offset, chunk);
            else
                std::fill_n(h + tail, chunk, 0.0f);
            if (primary_active)
                filter(ch, primary.channel(ch) + offset, h, output.channel(ch) + offset, chunk);
            if (tail)
                std::memmove(h, h + chunk, tail * sizeof(float));
        }
        offset += chunk;
    }
    tail_remaining_ = ref_active ? tail : tail_remaining_ - std::min(tail_remaining_, frames);
}

void Nlms::inspect(DiagWriter &out) const
{
    const auto summary = "taps=" + std::to_string(length_);
    out.field_uint("taps", length_);
    out.field_string("summary", summary.c_str());
}
