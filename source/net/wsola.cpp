#include "wsola.h"
#include "net_protocol.h"
#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstring>

using namespace aereborn;

namespace
{

constexpr double pi = 3.14159265358979323846;

double correlation_score(const float *a, const float *b, std::size_t length) noexcept
{
    double dot = 0.0;
    double energy = 0.0;
    for (std::size_t i = 0; i < length; ++i)
    {
        const double x = a[i];
        const double y = b[i];
        dot += x * y;
        energy += y * y;
    }
    const double signed_sq = dot >= 0.0 ? (dot * dot) : -(dot * dot);
    return signed_sq / (energy + 1e-12);
}

std::size_t best_lag(const float *samples, std::size_t length, std::size_t first, std::size_t last) noexcept
{
    auto best = first;
    auto best_score = correlation_score(samples, samples + first, length);
    for (auto lag = first + 1; lag <= last; ++lag)
    {
        const auto score = correlation_score(samples, samples + lag, length);
        if (score > best_score)
        {
            best_score = score;
            best = lag;
        }
    }
    return best;
}

} // namespace

void WsolaTimeScaler::prepare(std::size_t channels, BandWidth rate)
{
    assert(channels > 0 && channels <= net_max_channels && is_bandwidth(rate));
    if (channels == channels_ && rate == rate_)
    {
        reset();
        return;
    }

    const auto fs = static_cast<std::size_t>(static_cast<std::uint32_t>(rate));
    const auto min_lag = static_cast<std::size_t>(frames_floor(rate, std::chrono::milliseconds(4)));
    const auto max_lag = frames_ceil_from_ms(rate, 12.0);
    const auto corr_len = frames_ceil_from_ms(rate, 8.0);
    const auto overlap = frames_ceil_from_ms(rate, 6.0);
    const auto decim = std::max<std::size_t>(1, fs / 8000);
    const auto window = max_lag + corr_len;
    const auto min_compress = window + frames_ceil_from_ms(rate, 5.0);
    const auto packet_max = net_max_frames(rate);
    const auto in_cap = min_compress + packet_max;
    const auto out_cap = in_cap + max_lag;

    Buffer input;
    Buffer output;
    input.resize(channels, in_cap);
    output.resize(channels, out_cap);

    std::vector<float> fade(overlap);
    for (std::size_t i = 0; i < overlap; ++i)
        fade[i] = static_cast<float>(0.5 * (1.0 - std::cos(pi * (static_cast<double>(i) + 0.5) / static_cast<double>(overlap))));

    std::vector<float> reversed(window);
    std::vector<float> decimated((window + decim - 1) / decim);

    channels_ = channels;
    rate_ = rate;
    min_lag_ = min_lag;
    max_lag_ = max_lag;
    corr_len_ = corr_len;
    overlap_ = overlap;
    decim_ = decim;
    min_compress_frames_ = min_compress;
    input_ = std::move(input);
    output_ = std::move(output);
    fade_ = std::move(fade);
    reversed_ = std::move(reversed);
    decimated_ = std::move(decimated);
    reset();
}

void WsolaTimeScaler::reset() noexcept
{
    history_frames_ = 0;
    in_frames_ = 0;
    out_pos_ = 0;
    out_frames_ = 0;
}

OFBlock WsolaTimeScaler::append_output(std::size_t frames) noexcept
{
    if (out_pos_)
    {
        const auto out = output_.block(out_frames_);
        for (std::size_t ch = 0; ch < channels_; ++ch)
            std::memmove(out.channel(ch), out.channel(ch) + out_pos_, pending_output() * sizeof(float));
        out_frames_ -= out_pos_;
        out_pos_ = 0;
    }
    assert(out_frames_ + frames <= output_.capacity());
    const auto start = out_frames_;
    out_frames_ += frames;
    return output_.block(out_frames_).subblock(start, frames);
}

void WsolaTimeScaler::append_input(IFBlock input) noexcept
{
    const auto dst = input_.block(in_frames_ + input.frames());
    for (std::size_t ch = 0; ch < channels_; ++ch)
        std::memcpy(dst.channel(ch) + in_frames_, input.channel(ch), input.frames() * sizeof(float));
    in_frames_ += input.frames();
}

std::size_t WsolaTimeScaler::find_best_lag(IFBlock window, bool reverse) noexcept
{
    // Use a single lag for both channels. The stronger channel remains useful even for L = -R.
    const auto frames = window.frames();
    assert(frames == max_lag_ + corr_len_);
    const auto *samples = window.channel(0);
    if (channels_ == 2)
    {
        const auto *right = window.channel(1);
        double balance = 0.0;
        for (std::size_t i = 0; i < frames; ++i)
            balance += right[i] * right[i] - samples[i] * samples[i];
        if (balance > 0.0)
            samples = right;
    }
    if (reverse)
    {
        std::reverse_copy(samples, samples + frames, reversed_.begin());
        samples = reversed_.data();
    }

    double template_energy = 0.0;
    for (std::size_t i = 0; i < corr_len_; ++i)
        template_energy += static_cast<double>(samples[i]) * samples[i];
    if (template_energy <= 1e-8 * static_cast<double>(corr_len_))
        return (min_lag_ + max_lag_) / 2;

    std::size_t search_lo = min_lag_;
    std::size_t search_hi = max_lag_;
    if (decim_ > 1)
    {
        const auto dec_frames = (frames + decim_ - 1) / decim_;
        for (std::size_t i = 0; i < dec_frames; ++i)
            decimated_[i] = samples[i * decim_];

        const auto dec_corr = std::max<std::size_t>(1, corr_len_ / decim_);
        const auto dec_min = min_lag_ / decim_;
        const auto dec_max = std::min(max_lag_ / decim_, dec_frames > dec_corr ? dec_frames - dec_corr : 0);
        const auto coarse = best_lag(decimated_.data(), dec_corr, dec_min, dec_max) * decim_;
        const auto coarse_best = std::max(min_lag_, coarse);
        search_lo = coarse_best > min_lag_ + decim_ ? coarse_best - decim_ : min_lag_;
        search_hi = std::min(max_lag_, coarse_best + decim_);
    }

    return best_lag(samples, corr_len_, search_lo, search_hi);
}

void WsolaTimeScaler::emit_compress() noexcept
{
    const auto lag = find_best_lag(input_.block(max_lag_ + corr_len_), false);
    const auto produced = in_frames_ - lag;
    assert(produced >= overlap_);

    const auto src = input_.block(in_frames_);
    const auto dst = append_output(produced);
    for (std::size_t ch = 0; ch < channels_; ++ch)
    {
        const auto *in = src.channel(ch);
        auto *out = dst.channel(ch);
        for (std::size_t i = 0; i < overlap_; ++i)
        {
            const float w = fade_[i];
            out[i] = (1.0f - w) * in[i] + w * in[lag + i];
        }
        const auto tail = produced - overlap_;
        if (tail)
            std::memcpy(out + overlap_, in + lag + overlap_, tail * sizeof(float));
    }
    in_frames_ = 0;
}

void WsolaTimeScaler::emit_expand(IFBlock input, bool allow) noexcept
{
    // Keep the trailing analysis window, but release every short packet immediately.
    const auto frames = input.frames();
    const auto window = max_lag_ + corr_len_;
    const auto saved = std::min(frames, window);
    const auto keep = std::min(history_frames_, window - saved);
    const auto history = input_.block(window);
    for (std::size_t ch = 0; ch < channels_; ++ch)
    {
        auto *dst = history.channel(ch);
        if (keep && keep < history_frames_)
            std::memmove(dst, dst + history_frames_ - keep, keep * sizeof(float));
        std::copy_n(input.channel(ch) + frames - saved, saved, dst + keep);
    }
    history_frames_ = keep + saved;
    const auto lag = allow && history_frames_ == window && frames >= min_lag_
                         ? find_best_lag(history, true) : 0;
    const auto dst = append_output(frames + lag);
    for (std::size_t ch = 0; ch < channels_; ++ch)
    {
        auto *out = dst.channel(ch);
        std::copy_n(input.channel(ch), frames, out);
        if (!lag)
            continue;
        // Crossfade into an earlier cycle, then replay its tail up to the original boundary.
        const auto overlap = std::min(frames, overlap_);
        const auto *repeat = history.channel(ch) + history_frames_ - lag;
        auto *blend = out + frames - overlap;
        for (std::size_t i = 0; i < overlap; ++i)
        {
            // Map both ends of a short overlap to the endpoints of the full fade.
            const auto index = overlap > 1 ? i * (overlap_ - 1) / (overlap - 1) : overlap_ / 2;
            const float w = fade_[index];
            blend[i] += w * ((repeat - overlap)[i] - blend[i]);
        }
        std::copy_n(repeat, lag, out + frames);
    }
}

void WsolaTimeScaler::push(IFBlock input, Mode mode, bool allow) noexcept
{
    assert(input.channels() == channels_ && input.frames() <= net_max_frames(rate_));
    if (!input.frames())
        return;
    if (mode == Mode::Expand && !in_frames_)
    {
        emit_expand(input, allow);
        return;
    }
    break_history();
    append_input(input);
    if (mode != Mode::Compress || !allow)
        flush();
    else if (in_frames_ >= min_compress_frames_)
        emit_compress();
}

void WsolaTimeScaler::flush() noexcept
{
    if (!in_frames_)
        return;
    const auto src = input_.block(in_frames_);
    const auto dst = append_output(in_frames_);
    for (std::size_t ch = 0; ch < channels_; ++ch)
        std::memcpy(dst.channel(ch), src.channel(ch), in_frames_ * sizeof(float));
    in_frames_ = 0;
}

IFBlock WsolaTimeScaler::take(std::size_t max_frames) noexcept
{
    const auto available = out_frames_ - out_pos_;
    const auto count = std::min(available, max_frames);
    const auto view = output_.block(out_frames_).subblock(out_pos_, count);
    out_pos_ += count;
    if (out_pos_ == out_frames_)
    {
        out_pos_ = 0;
        out_frames_ = 0;
    }
    return view;
}
