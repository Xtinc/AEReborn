#ifndef AEREBORN_PLUGINS_DSP_NODES_H
#define AEREBORN_PLUGINS_DSP_NODES_H

#include "core/graph_node.h"
#include "core/sinc_resampler.h"
#include <atomic>
#include <cstdint>
#include <initializer_list>
#include <mutex>
#include <vector>

namespace aereborn
{

/// @brief Convert sample format and sample rate synchronously inside an Engine graph.
/// @note Port specifications stay fixed. Use Matrix to change the channel count.
class Convert final : public NodeT<1, 1>
{
  public:
    /// @copydoc Node::type_name
    const char *type_name() const noexcept override { return "Convert"; }

    /// @brief Construct a converter with fixed input and output specifications.
    /// @param input Source sample format, sample rate, and channel count.
    /// @param output Destination specification with the same channel count.
    /// @throws Error RetCode::EPARAM If either spec is invalid or the channel counts differ.
    Convert(PortSpec input, PortSpec output);

    /// @brief Prepare conversion buffers and reset the resampler for the graph period.
    /// @param period Graph block period used to size the buffers.
    /// @throws Error RetCode::EPARAM for an unsupported period, or RetCode::TOOLARGE if a buffer exceeds its limit.
    /// @note A failed preparation preserves the existing buffers and resampler state.
    void prepare(BlockPeriod period) override;

    /// @copydoc Node::process
    /// @pre The blocks match the declared port specifications.
    /// @note Resampling aligns its fractional phase to the graph tick.
    void process(const ProcessContext &context) noexcept override;

    /// @brief Clear resampling history and phase while keeping prepared storage.
    /// @pre Serialize with process().
    void reset() noexcept override;

  private:
    bool same_spec_ = false;
    std::size_t tail_remaining_ = 0; ///< Zero input frames still needed to clear FIR history.
    SincResampler resampler_;
    Buffer decoded_;   ///< Allocated only when input is PCM and (resampler_.needs_fir() || output is different PCM).
    Buffer resampled_; ///< Allocated only when resampler_.needs_fir() && output is PCM.
};

/// @brief Map F32P channels using a fixed matrix and a runtime-adjustable gain.
/// @note Matrix rows correspond to output channels and columns to input channels.
///       Both ports use the same sample rate.
class Matrix final : public NodeT<1, 1>
{
  public:
    /// @copydoc Node::type_name
    const char *type_name() const noexcept override { return "Matrix"; }
    /// @copydoc Node::inspect
    void inspect(DiagWriter &out) const override;

    /// @brief Construct an identity channel map with a gain applied to each channel.
    /// @param rate Sample rate of both ports.
    /// @param channels Channel count of both ports.
    /// @param gain Initial finite linear gain.
    /// @throws Error RetCode::EPARAM If the port specification is invalid or gain is not finite.
    /// @throws Error RetCode::TOOLARGE If the matrix exceeds the supported storage size.
    Matrix(BandWidth rate, std::size_t channels, float gain = 1.0f);

    /// @brief Construct a channel map from a row-major matrix.
    /// @param rate Sample rate of both ports.
    /// @param input_channels Number of columns.
    /// @param output_channels Number of rows.
    /// @param coefficients Finite coefficients in output-channel order, one row per output.
    /// @param gain Initial finite linear gain.
    /// @note The constructor copies the coefficients. Keep the view valid until it returns.
    /// @throws Error RetCode::EPARAM For invalid port specs, mismatched dimensions, or nonfinite coefficients or gain.
    /// @throws Error RetCode::TOOLARGE If the matrix exceeds the supported storage size.
    Matrix(BandWidth rate, std::size_t input_channels, std::size_t output_channels, View<const float> coefficients,
           float gain = 1.0f);

    /// @brief Construct a row-major channel map from an initializer list.
    /// @note Uses the same dimensions, validation, and copying rules as the view overload.
    Matrix(BandWidth rate, std::size_t input_channels, std::size_t output_channels,
           std::initializer_list<float> coefficients, float gain = 1.0f);

    /// @brief Set the requested linear gain.
    /// @param gain New finite gain target.
    /// @throws Error RetCode::EPARAM if the gain is not finite.
    /// @note Safe to call concurrently with process(). With active input, gain changes ramp over one processing block.
    void set_gain(float gain);

    /// @brief Read the requested gain.
    /// @return The most recently set gain target.
    /// @note Safe to call concurrently with set_gain() and process().
    float gain() const noexcept;

    /// @brief Initialize the applied gain to the current target on the control thread.
    /// @param period Graph block period.
    void prepare(BlockPeriod period) override;

    /// @copydoc Node::process
    /// @note Takes one gain target per nonempty block and ramps from the previously applied gain.
    void process(const ProcessContext &context) noexcept override;

    /// @brief Set the applied gain to the current target for the next block.
    /// @pre Serialize with process().
    void reset() noexcept override;

  private:
    std::vector<float> coefficients_;
    std::atomic<float> target_;
    float applied_gain_;
};

/// @brief Mix F32P inputs with optional high-priority suppression.
/// @note All ports have the same sample rate, channel count, and format.
/// @note Any active, unmuted high-priority input suppresses normal inputs over one block.
class Mixer final : public Node
{
  public:
    static constexpr std::size_t max_inputs = 64;

    /// @copydoc Node::type_name
    const char *type_name() const noexcept override { return "Mixer"; }
    /// @copydoc Node::inspect
    void inspect(DiagWriter &out) const override;

    /// @brief Construct a mixer with all inputs unmuted at normal priority.
    /// @param rate Sample rate of every port.
    /// @param channels Channel count of every port.
    /// @param inputs Number of input ports in [1, max_inputs].
    /// @throws Error RetCode::EPARAM If the port specification is invalid or inputs is zero.
    /// @throws Error RetCode::TOOLARGE if inputs exceeds max_inputs.
    Mixer(BandWidth rate, std::size_t channels, std::size_t inputs);

    /// @copydoc Node::inputs
    /// @note The view borrows port specifications from this mixer and remains valid until destruction.
    View<const PortSpec> inputs() const noexcept override;
    /// @copydoc Node::outputs
    /// @note The view borrows the port specification from this mixer and remains valid until destruction.
    View<const PortSpec> outputs() const noexcept override;

    /// @brief Set whether one input is muted.
    /// @param input Zero-based input port index.
    /// @param muted True to mute the input, false to unmute it.
    /// @throws Error RetCode::EPORT if the index is out of range.
    /// @note Safe to call concurrently with process(). Each nonempty block reads one mute mask.
    void set_muted(std::size_t input, bool muted);

    /// @brief Read the requested mute state of one input.
    /// @param input Zero-based input port index.
    /// @return The mute value.
    /// @throws Error RetCode::EPORT if the index is out of range.
    /// @note Safe to call concurrently with set_muted() and process().
    bool muted(std::size_t input) const;

    /// @brief Set whether an input has high priority.
    /// @param input Zero-based input port index.
    /// @param high True for high priority, false for normal priority.
    /// @throws Error RetCode::EPORT if the index is out of range.
    /// @note Safe to call concurrently with process(). High-priority inputs mix together.
    void set_high_priority(std::size_t input, bool high);

    /// @brief Read the requested priority of an input.
    /// @param input Zero-based input port index.
    /// @return True if the input has high priority.
    /// @throws Error RetCode::EPORT if the index is out of range.
    /// @note Safe to call concurrently with set_high_priority() and process().
    bool high_priority(std::size_t input) const;

    /// @brief Report whether an active, unmuted input was suppressed in the latest nonempty block.
    /// @param input Zero-based input port index.
    /// @return True during the fade-out and steady suppression blocks.
    /// @throws Error RetCode::EPORT if the index is out of range.
    /// @note Safe to call concurrently with process().
    bool suppressed(std::size_t input) const;

    /// @brief Initialize runtime suppression state on the control thread.
    void prepare(BlockPeriod period) override;

    /// @copydoc Node::process
    /// @note Each nonempty block reads the mute and priority masks once.
    void process(const ProcessContext &context) noexcept override;

    /// @brief Clear runtime suppression while keeping the requested mute and priority settings.
    /// @pre Serialize with process().
    void reset() noexcept override;

  private:
    const PortSpec output_;
    const std::vector<PortSpec> inputs_;
    std::atomic<std::uint64_t> muted_{0};
    std::atomic<std::uint64_t> high_{0};
    std::atomic<std::uint64_t> suppressed_{0};
    std::uint64_t was_suppressed_ = 0;
};

/// @brief Level and anomaly metrics from one Meter reading.
struct MeterStats
{
    bool active = false;
    float peak = 0.0f;
    float rms = 0.0f;
    float peak_hold = 0.0f;
    std::uint64_t clip_samples = 0;
    std::uint64_t nonfinite_samples = 0;
};

class Meter final : public NodeT<1, 0>
{
  public:
    Meter(BandWidth rate, std::size_t channels);

    const char *type_name() const noexcept override { return "Meter"; }
    void inspect(DiagWriter &out) const override;
    void prepare(BlockPeriod period) override;
    void process(const ProcessContext &context) noexcept override;
    void reset() noexcept override;

    MeterStats stats() const noexcept;
    void reset_hold() noexcept;

  private:
    MeterStats local_{}; // Render-thread private when the node is in the plan.
    mutable std::mutex mutex_;
    MeterStats published_{};
    bool reset_pending_ = false;
};

/// @brief Multi-channel variable-step normalized LMS (VSS-NLMS) adaptive filter with primary (port 0) and reference (port 1) inputs.
/// @note Output port 0 emits the residual e(n) = d(n) - w^T(n) * x(n), where d is input 0 and x is input 1.
///       Each channel maintains an independent adaptive FIR filter, contiguous reference delay line, and automatic step-size control.
class Nlms final : public NodeT<2, 1>
{
  public:
    static constexpr std::size_t max_taps = 4096;

    /// @copydoc Node::type_name
    const char *type_name() const noexcept override { return "Nlms"; }
    /// @copydoc Node::inspect
    void inspect(DiagWriter &out) const override;

    /// @brief Construct an NLMS adaptive filter node.
    /// @param rate Sample rate of all ports.
    /// @param channels Channel count per port.
    /// @param filter_length Number of FIR taps per channel in [1, max_taps].
    /// @throws Error RetCode::EPARAM for invalid port spec or zero taps.
    /// @throws Error RetCode::TOOLARGE if filter_length exceeds max_taps or the processing limit documented
    ///         by create_nlms() is exceeded.
    Nlms(BandWidth rate, std::size_t channels, std::size_t filter_length = 64);

    /// @brief Read the configured tap count per channel.
    std::size_t filter_length() const noexcept { return length_; }

    /// @brief Allocate per-channel reference delay buffers for the graph period and reset state.
    void prepare(BlockPeriod period) override;

    /// @copydoc Node::process
    void process(const ProcessContext &context) noexcept override;

    /// @brief Clear learned weights and reference history while preserving prepared storage.
    /// @pre Serialize with process().
    void reset() noexcept override;

  private:
    void clear_channel(std::size_t channel) noexcept;
    void filter(std::size_t channel, const float *primary, const float *history,
                float *output, std::size_t frames) noexcept;

    struct GradientStats
    {
        double power = 0.0;
        double weight = 0.0;
    };

    const std::size_t length_;
    std::size_t tail_remaining_ = 0;
    Buffer history_;
    std::vector<float> weights_;
    std::vector<float> grad_avg_;
    std::vector<GradientStats> stats_;
};

} // namespace aereborn

#endif // AEREBORN_PLUGINS_DSP_NODES_H
