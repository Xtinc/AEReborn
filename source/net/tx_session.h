#ifndef AEREBORN_NET_TX_SESSION_H
#define AEREBORN_NET_TX_SESSION_H

#include "net_codec.h"
#include "net_nodes.h"
#include "net_protocol.h"

namespace aereborn
{

/// @brief Reused serially by all senders on the network worker.
struct TxScratch
{
    std::array<float, net_max_channels * net_max_packet_frames> samples;
    std::array<std::uint8_t, net_max_tx_bytes> packet;
};

/// @brief Pace and encode graph audio independently of the UDP transport.
class TxSession
{
  public:
    struct Output
    {
        /// @brief Consume the encoded payload synchronously. Zero bytes signals EOS.
        virtual void send(NetTimePoint now, std::size_t payload_bytes) noexcept = 0;

      protected:
        ~Output() = default;
    };

    TxSession(NetTx &node, NetEncoder encoder, BlockPeriod period, TxScratch &scratch);
    NetCodec codec() const noexcept { return encoder_.codec(); }
    std::uint32_t sequence() const noexcept { return static_cast<std::uint32_t>(packet_index_); }
    bool streaming() const noexcept { return streaming_; }
    std::uint64_t encode_errors() const noexcept { return encode_errors_; }
    Wakeup wakeup() const noexcept
    {
        return {std::min(paced_packet_at_, eos_at_), paced_packet_at_ == NetTimePoint::max()};
    }

    void pump(NetTimePoint now, bool poll_due, std::size_t fanout, Output &output) noexcept;
    void end_stream(NetTimePoint now, Output &output) noexcept;
    void reset_jitter() noexcept
    {
        jitter_peak_ms_ = 0.0;
        jitter_at_ = {};
    }

  private:
    double decay_jitter(NetTimePoint now) const noexcept;
    void update_jitter(NetTimePoint now) noexcept;
    void encode(NetTimePoint now, std::size_t frames, Output &output) noexcept;

    NetTx &node_;
    TxScratch &scratch_;
    NetEncoder encoder_;
    const std::chrono::milliseconds engine_duration_;
    const std::chrono::milliseconds packet_duration_;
    const std::size_t engine_frames_;
    NetTimePoint paced_packet_at_ = NetTimePoint::max();
    NetTimePoint eos_at_ = NetTimePoint::max();
    NetTimePoint jitter_at_{};
    double jitter_peak_ms_ = 0.0;
    std::uint64_t packet_index_ = 0;
    std::uint64_t encode_errors_ = 0;
    bool streaming_ = false;
};

} // namespace aereborn

#endif // AEREBORN_NET_TX_SESSION_H
