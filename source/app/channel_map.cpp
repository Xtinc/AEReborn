#include "audio_plugins.h"

#include <algorithm>
#include <cmath>
#include <utility>

using namespace aereborn;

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

ChannelMap::ChannelMap(ChannelMap &&other) noexcept
{
    *this = std::move(other);
}

ChannelMap &ChannelMap::operator=(ChannelMap &&other) noexcept
{
    if (this != &other)
    {
        coefficients_ = std::move(other.coefficients_);
        input_channels_ = std::exchange(other.input_channels_, 0);
        output_channels_ = std::exchange(other.output_channels_, 0);
        other.coefficients_.clear();
    }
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
    const auto count = sources.size();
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
    ChannelMap map;
    if (coefficients.size() != coefficient_count(input_channels, output_channels, map.coefficients_.max_size()) ||
        !std::all_of(coefficients.begin(), coefficients.end(), [](float weight) { return std::isfinite(weight); }))
        throw Error(RetCode::EPARAM);
    map.coefficients_ = coefficients;
    map.input_channels_ = input_channels;
    map.output_channels_ = output_channels;
    return map;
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
    const auto count = from.size();
    auto *row = output_row(to);
    if (!count || count > input_channels_ || !std::isfinite(gain))
        throw Error(RetCode::EPARAM);
    for (std::size_t i = 0; i < count; ++i)
        if (from[i] >= input_channels_ || std::find(from.begin(), from.begin() + i, from[i]) != from.begin() + i)
            throw Error(RetCode::EPARAM);

    const auto weight = gain / static_cast<float>(count);
    std::fill_n(row, input_channels_, 0.0f);
    for (std::size_t i = 0; i < count; ++i)
        row[from[i]] = weight;
    return *this;
}

float ChannelMap::weight(std::size_t from, std::size_t to) const noexcept
{
    if (from >= input_channels_ || to >= output_channels_)
        return 0.0f;
    return coefficients_[to * input_channels_ + from];
}

float *ChannelMap::output_row(std::size_t to)
{
    if (to >= output_channels_)
        throw Error(RetCode::EPARAM);
    return coefficients_.data() + to * input_channels_;
}
