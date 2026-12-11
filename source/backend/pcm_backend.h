#ifndef AEREBORN_BACKEND_PCM_BACKEND_H
#define AEREBORN_BACKEND_PCM_BACKEND_H

#include "backend.h"
#include <functional>

namespace aereborn
{

/// @brief Caller-driven capture of interleaved PCM into the audio graph.
/// @note Serialize all calls, including queries and destruction, for each instance on the calling side.
/// @note Borrows the Capture. Unbind or destroy this source before removing the node or destroying Engine.
class PushSource final : public PassiveBackend
{
  public:
    /// @copydoc Backend::type_name
    const char *type_name() const noexcept override { return "PushSource"; }

    /// @throws Error RetCode::EPARAM if input_spec is invalid or is not interleaved PCM.
    explicit PushSource(PortSpec input_spec);
    /// @brief Prepare DSP buffers and bind to a prepared Capture node.
    /// @throws Error If already bound, the endpoint is unprepared or occupied, or format validation fails.
    void bind(Capture &endpoint);

    /// @brief Push interleaved PCM without waiting for queue space.
    /// @param input Borrowed PCM storage, valid until the call returns.
    /// @return Input frames accepted. Resume a short write at this frame offset. Zero means no frames were accepted,
    ///         including when stopped or when the queue has less space than the FIR output bound.
    /// @throws Error RetCode::INVFMT for a different PortSpec, or RetCode::EPARAM for nonzero frames with a null pointer.
    std::size_t push(IBBlock input);

    /// @brief Push PCM from a buffer already validated against the configured input layout.
    /// @pre A nonempty buffer contains the specified number of frames in that layout.
    std::size_t transfer_pcm(const std::uint8_t *bytes, std::size_t frames) noexcept;

};

/// @brief Caller-driven playback in a fixed interleaved PCM format.
/// @note Serialize all calls, including queries and destruction, on the calling side.
class PullSink final : public PassiveBackend
{
  public:
    /// @copydoc Backend::type_name
    const char *type_name() const noexcept override { return "PullSink"; }

    /// @throws Error RetCode::EPARAM if output_spec is invalid or is not interleaved PCM.
    explicit PullSink(PortSpec output_spec);

    /// @brief Bind to a prepared Playback endpoint and allocate conversion buffers.
    void bind(Playback &endpoint);

    /// @brief Pull available PCM without waiting for the graph to fill the queue.
    /// @param output Borrowed writable PCM storage, valid until the call returns.
    /// @return Output frames written. The unwritten suffix is left intact.
    /// @throws Error RetCode::INVFMT for a different PortSpec, or RetCode::EPARAM for a nonempty null buffer.
    std::size_t pull(OBBlock output);

    /// @brief Pull PCM into a buffer already validated against the configured output layout.
    /// @pre A nonempty buffer holds the specified number of frames in that layout.
    std::size_t transfer_pcm(std::uint8_t *bytes, std::size_t frames) noexcept;

};

/// @brief Request fixed interleaved PCM batches on a worker thread as queue space becomes available.
/// @note The callback borrows the writable block for the duration of the call and must return without throwing.
/// @note Serialize control operations outside the callback. Stop waits for the callback and joins the worker.
class UsrCapture final : public ActiveBackend
{
  public:
    /// @copydoc Backend::type_name
    const char *type_name() const noexcept override { return "UsrCapture"; }

    using Callback = std::function<void(OBBlock)>;

    /// @throws Error RetCode::EPARAM if spec is not valid interleaved PCM or callback is empty.
    UsrCapture(PortSpec spec, Callback callback);
    ~UsrCapture() override { unbind(); }

    using ActiveBackend::bind;
    void bind(Playback &, View<const float> = {}) = delete;

  private:
    Result<OpenConfig> on_open(bool capture, PortSpec, std::chrono::microseconds) override;
    Result<std::size_t> on_read(OBBlock output) noexcept override;

    const PortSpec spec_;
    const Callback callback_;
};

/// @brief Deliver fixed interleaved PCM batches on a worker thread as graph data becomes available.
/// @note The callback borrows the block for the duration of the call and must return without throwing.
/// @note Serialize control operations outside the callback. Stop waits for the callback and drains queued audio.
class UsrPlayback final : public ActiveBackend
{
  public:
    /// @copydoc Backend::type_name
    const char *type_name() const noexcept override { return "UsrPlayback"; }

    using Callback = std::function<void(IBBlock)>;

    /// @throws Error RetCode::EPARAM if spec is not valid interleaved PCM or callback is empty.
    UsrPlayback(PortSpec spec, Callback callback);
    ~UsrPlayback() override { unbind(); }

    using ActiveBackend::bind;
    void bind(Capture &, View<const float> = {}) = delete;

  private:
    Result<OpenConfig> on_open(bool capture, PortSpec, std::chrono::microseconds) override;
    RetCode on_write(IBBlock input) noexcept override;

    const PortSpec spec_;
    const Callback callback_;
};

/// @brief Graph-clocked source of silence or sink that discards PCM frames.
class NullBackend final : public ActiveBackend
{
  public:
    /// @copydoc Backend::type_name
    const char *type_name() const noexcept override
    {
        return bound() ? (is_capture() ? "NullCapture" : "NullPlayback") : "NullBackend";
    }

    /// @brief Construct a null backend whose direction is selected at bind time.
    /// @param format Interleaved PCM format used by the device side.
    /// @throws Error If the format is not interleaved PCM.
    explicit NullBackend(SampleFormat format);
    ~NullBackend() override { unbind(); }

  private:
    Result<OpenConfig> on_open(bool capture, PortSpec logical, std::chrono::microseconds period) override;
    Result<std::size_t> on_read(OBBlock output) noexcept override;
    RetCode on_write(IBBlock input) noexcept override;

    const SampleFormat format_;
};

} // namespace aereborn

#endif // AEREBORN_BACKEND_PCM_BACKEND_H
