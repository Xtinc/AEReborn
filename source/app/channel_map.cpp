#include "audio_plugins.h"

#include <algorithm>
#include <cmath>

namespace aereborn
{
namespace
{

std::size_t coefficient_count(std::size_t inputs, std::size_t outputs, std::size_t capacity)
{
    if (!inputs || !outputs)
        throw Error(RetCode::EPARAM);
    if (outputs > capacity / inputs)
        throw Error(RetCode::TOOLARGE);
    return inputs * outputs;
}

} // namespace

ChannelMap::ChannelMap(std::size_t input_channels, std::size_t output_channels)
    : input_channels_(input_channels), output_channels_(output_channels)
{
    coefficients_.resize(coefficient_count(input_channels, output_channels, coefficients_.max_size()));
}

ChannelMap::ChannelMap(std::size_t inputs, std::size_t outputs, const float *coefficients, std::size_t count)
    : input_channels_(inputs), output_channels_(outputs)
{
    if (count != coefficient_count(inputs, outputs, coefficients_.max_size()) ||
        !std::all_of(coefficients, coefficients + count, [](float weight) { return std::isfinite(weight); }))
        throw Error(RetCode::EPARAM);
    coefficients_.assign(coefficients, coefficients + count);
}

ChannelMap &ChannelMap::operator=(const ChannelMap &other)
{
    if (other.coefficients_.size() > coefficients_.capacity())
    {
        auto coefficients = other.coefficients_;
        coefficients_.swap(coefficients);
    }
    else
        coefficients_ = other.coefficients_;
    input_channels_ = other.input_channels_;
    output_channels_ = other.output_channels_;
    return *this;
}

ChannelMap ChannelMap::identity(std::size_t channels)
{
    ChannelMap map(channels, channels);
    for (std::size_t channel = 0; channel < channels; ++channel)
        map.coefficients_[channel * channels + channel] = 1.0f;
    return map;
}

ChannelMap ChannelMap::select(std::size_t input_channels, const std::vector<std::size_t> &sources)
{
    return select(input_channels, sources.data(), sources.size());
}

ChannelMap ChannelMap::select(std::size_t input_channels, std::initializer_list<std::size_t> sources)
{
    return select(input_channels, sources.begin(), sources.size());
}

ChannelMap ChannelMap::select(std::size_t input_channels, const std::size_t *sources, std::size_t count)
{
    for (std::size_t output = 0; output < count; ++output)
        if (sources[output] >= input_channels)
            throw Error(RetCode::EPARAM);

    ChannelMap map(input_channels, count);
    for (std::size_t output = 0; output < count; ++output)
        map.coefficients_[output * input_channels + sources[output]] = 1.0f;
    return map;
}

ChannelMap ChannelMap::slice(std::size_t input_channels, std::size_t first, std::size_t count)
{
    if (first > input_channels || count > input_channels - first)
        throw Error(RetCode::EPARAM);

    ChannelMap map(input_channels, count);
    for (std::size_t output = 0; output < count; ++output)
        map.coefficients_[output * input_channels + first + output] = 1.0f;
    return map;
}

ChannelMap ChannelMap::to_mono(std::size_t input_channels)
{
    ChannelMap map(input_channels, 1);
    std::fill(map.coefficients_.begin(), map.coefficients_.end(), 1.0f / static_cast<float>(input_channels));
    return map;
}

ChannelMap ChannelMap::from_mono(std::size_t output_channels)
{
    ChannelMap map(1, output_channels);
    std::fill(map.coefficients_.begin(), map.coefficients_.end(), 1.0f);
    return map;
}

ChannelMap ChannelMap::dense(std::size_t input_channels, std::size_t output_channels,
                             const std::vector<float> &coefficients)
{
    return {input_channels, output_channels, coefficients.data(), coefficients.size()};
}

ChannelMap ChannelMap::dense(std::size_t input_channels, std::size_t output_channels,
                             std::initializer_list<float> coefficients)
{
    return {input_channels, output_channels, coefficients.begin(), coefficients.size()};
}

ChannelMap &ChannelMap::route(std::size_t from, std::size_t to, float weight)
{
    if (from >= input_channels_ || !std::isfinite(weight))
        throw Error(RetCode::EPARAM);
    output_row(to)[from] = weight;
    return *this;
}

ChannelMap &ChannelMap::mix(const std::vector<std::size_t> &from, std::size_t to, float gain)
{
    return mix(from.data(), from.size(), to, gain);
}

ChannelMap &ChannelMap::mix(std::initializer_list<std::size_t> from, std::size_t to, float gain)
{
    return mix(from.begin(), from.size(), to, gain);
}

ChannelMap &ChannelMap::mix(const std::size_t *from, std::size_t count, std::size_t to, float gain)
{
    auto *row = output_row(to);
    if (!count || count > input_channels_ || !std::isfinite(gain))
        throw Error(RetCode::EPARAM);
    for (std::size_t i = 0; i < count; ++i)
        if (from[i] >= input_channels_ || std::find(from, from + i, from[i]) != from + i)
            throw Error(RetCode::EPARAM);

    const auto weight = gain / static_cast<float>(count);
    std::fill_n(row, input_channels_, 0.0f);
    for (std::size_t i = 0; i < count; ++i)
        row[from[i]] = weight;
    return *this;
}

ChannelMap &ChannelMap::scale_output(std::size_t to, float factor)
{
    auto *row = output_row(to);
    const auto end = row + input_channels_;
    if (!std::isfinite(factor) ||
        !std::all_of(row, end, [factor](float weight) { return std::isfinite(weight * factor); }))
        throw Error(RetCode::EPARAM);
    for (auto *weight = row; weight != end; ++weight)
        *weight *= factor;
    return *this;
}

float ChannelMap::weight(std::size_t from, std::size_t to) const noexcept
{
    if (from >= input_channels_ || to >= output_channels_ || coefficients_.size() != input_channels_ * output_channels_)
        return 0.0f;
    return coefficients_[to * input_channels_ + from];
}

float *ChannelMap::output_row(std::size_t to)
{
    if (to >= output_channels_ || coefficients_.size() != input_channels_ * output_channels_)
        throw Error(RetCode::EPARAM);
    return coefficients_.data() + to * input_channels_;
}

} // namespace aereborn
