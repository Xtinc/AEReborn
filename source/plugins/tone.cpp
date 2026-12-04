#include "tone.h"

#include <cmath>
#include <cstring>
#include <iomanip>
#include <locale>
#include <sstream>

using namespace aereborn;

namespace
{

bool valid_parameter(float value) noexcept
{
    return std::isfinite(value) && value >= 0.0f;
}

constexpr double two_pi = 6.2831853071795864769;

} // namespace

Tone::Tone(BandWidth rate, std::size_t channels, float frequency, float gain)
    : NodeT({}, {PortSpec(rate, channels, SampleFormat::F32P)}), frequency_(frequency), gain_(gain)
{
    if (!outputs()[0].valid() || !valid_parameter(frequency) || !valid_parameter(gain))
        throw Error(RetCode::EPARAM, "Invalid tone specification");
}

void Tone::set_frequency(float frequency)
{
    if (!valid_parameter(frequency))
        throw Error(RetCode::EPARAM, "Tone frequency must be finite and nonnegative");
    frequency_.store(frequency, std::memory_order_release);
}

void Tone::set_gain(float gain)
{
    if (!valid_parameter(gain))
        throw Error(RetCode::EPARAM, "Tone gain must be finite and nonnegative");
    gain_.store(gain, std::memory_order_release);
}

void Tone::prepare(BlockPeriod period)
{
    if (!is_block_period(period))
        throw Error(RetCode::EPARAM);
    reset();
}

void Tone::reset() noexcept
{
    phase_ = 0.0;
}

void Tone::process(const ProcessContext &context) noexcept
{
    const auto amplitude = gain();
    if (amplitude == 0.0f)
    {
        context.silence_output(0);
        return;
    }

    const auto output = context.outputs[0].f32p_view();
    const auto frames = output.frames();
    context.set_output_active(0, true);
    if (!frames)
        return;

    const auto rate = static_cast<double>(outputs()[0].bandwidth);
    const auto step = std::fmod(static_cast<double>(frequency()), rate) / rate;
    auto *first = output.channel(0);
    auto phase = phase_;
    for (std::size_t i = 0; i < frames; ++i)
    {
        first[i] = amplitude * static_cast<float>(std::sin(two_pi * phase));
        phase += step;
        if (phase >= 1.0)
            phase -= 1.0;
    }
    phase_ = phase;
    for (std::size_t channel = 1; channel < output.channels(); ++channel)
        std::memcpy(output.channel(channel), first, frames * sizeof(float));
}

void Tone::inspect(DiagWriter &out) const
{
    const auto hz = frequency();
    const auto amplitude = gain();
    std::ostringstream summary;
    summary.imbue(std::locale::classic());
    summary << hz << "Hz gain=" << std::fixed << std::setprecision(2) << amplitude;
    if (amplitude == 0.0f)
        summary << " [MUTE]";
    out.field_string("summary", summary.str().c_str());
    out.begin_object("tone");
    out.field_double("frequency", hz);
    out.field_double("gain", amplitude);
    out.end_object();
}
