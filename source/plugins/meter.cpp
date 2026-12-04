#include "meter.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>

using namespace aereborn;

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
