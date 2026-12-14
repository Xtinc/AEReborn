#ifndef AEREBORN_NET_WSOLA_H
#define AEREBORN_NET_WSOLA_H

#include "core/audio_primitives.h"
#include <cstddef>
#include <vector>

namespace aereborn
{

/// @brief Zero-allocation pitch-preserving time-scale modifier (WSOLA) for coarse jitter buffer correction.
/// @note Prepare once per stream format. Steady-state playback bypasses this stage completely.
class WsolaTimeScaler
{
  public:
    enum class Mode { Bypass, Compress, Expand };

    void prepare(std::size_t channels, BandWidth rate);
    void reset() noexcept;

    /// @brief Break the waveform history across a discontinuity without dropping queued output.
    void break_history() noexcept { history_frames_ = 0; }
    std::size_t pending_input() const noexcept { return in_frames_; }
    std::size_t pending_output() const noexcept { return out_frames_ - out_pos_; }
    std::size_t buffered_frames() const noexcept { return pending_input() + pending_output(); }
    bool has_output() const noexcept { return out_pos_ < out_frames_; }

    /// @brief Append planar input samples and process a WSOLA frame when ready for the active mode.
    /// @pre Drain pending output with take() before calling push() so appended output fits within capacity.
    void push(IFBlock input, Mode mode, bool allow = true) noexcept;

    /// @brief Move any accumulated input samples directly to output without time-scaling.
    /// @pre Drain pending output with take() before calling flush() so flushed samples fit within capacity.
    void flush() noexcept;

    /// @brief Borrow up to max_frames of ready output and advance the output read cursor.
    /// @note The returned view remains valid until the next push(), flush(), or reset().
    IFBlock take(std::size_t max_frames) noexcept;

  private:
    std::size_t find_best_lag(IFBlock window, bool reverse) noexcept;
    void append_input(IFBlock input) noexcept;
    void emit_compress() noexcept;
    void emit_expand(IFBlock input, bool allow) noexcept;
    OFBlock append_output(std::size_t frames) noexcept;

    std::size_t channels_ = 0;
    BandWidth rate_ = BandWidth::Unknown;
    std::size_t min_lag_ = 0;
    std::size_t max_lag_ = 0;
    std::size_t corr_len_ = 0;
    std::size_t overlap_ = 0;
    std::size_t decim_ = 1;
    std::size_t min_compress_frames_ = 0;

    Buffer input_;
    Buffer output_;
    // The same workspace holds unplayed compression input or already emitted expansion history.
    std::size_t history_frames_ = 0;
    std::size_t in_frames_ = 0;
    std::size_t out_pos_ = 0;
    std::size_t out_frames_ = 0;
    std::vector<float> fade_;
    std::vector<float> reversed_;
    std::vector<float> decimated_;
};

} // namespace aereborn

#endif // AEREBORN_NET_WSOLA_H
