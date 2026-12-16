#ifndef AEREBORN_TESTS_SUPPORT_TEST_CENTER_H
#define AEREBORN_TESTS_SUPPORT_TEST_CENTER_H

#include "app/audio_center.h"
#include "app/audio_io.h"
#include "net/net_protocol.h"
#include <memory>
#include <string>
#include <type_traits>
#include <utility>

namespace aereborn
{

// Test-only synchronous adapter for exercising internal types and exceptions.
class TestCenter final : public AudioCenter
{
  public:
    using AudioCenter::AudioCenter;

    std::uint16_t configure_network(std::uint16_t port, const std::string &ip);
    void set_name(NodeId node, const std::string &name);
    NodeId find_node(const std::string &name) const;
    PortSpec output_spec(NodeId port) const;
    void connect(NodeId from, NodeId to);
    void disconnect(NodeId to);
    void remove(NodeId node);
    void commit();
    void start();
    void stop() noexcept;
    void set_paused(NodeId node, bool paused);

    template <class Fn> RetCode status(Fn &&fn)
    {
        return guarded([&] {
            commands.sync(fn);
            return RetCode::OK;
        });
    }
};

NodeId create_iwav(TestCenter &center, const std::string &path, int repeat = 0);
NodeId create_owav(TestCenter &center, const std::string &path, PortSpec spec = {BandWidth::Full, 2, SampleFormat::S16LE},
                   std::chrono::seconds segment_duration = std::chrono::seconds(0));
NodeId create_icallback(TestCenter &center, PortSpec spec, ae_icallback callback, void *user_data = nullptr,
                        std::size_t frames = 0);
NodeId create_ocallback(TestCenter &center, PortSpec spec, ae_ocallback callback, void *user_data = nullptr,
                        std::size_t frames = 0);
NodeId create_ipush(TestCenter &center, PortSpec spec = {BandWidth::Full, 2, SampleFormat::S16LE});
NodeId create_opull(TestCenter &center, PortSpec spec = {BandWidth::Full, 2, SampleFormat::S16LE});

NodeId create_mixer(TestCenter &center, BandWidth bandwidth = BandWidth::Full,
                    std::size_t channels = 2, std::size_t inputs = 8);

NodeId create_matrix(TestCenter &center, BandWidth bandwidth, ae_map map, float gain = 1.0f);

NodeId create_convert(TestCenter &center, BandWidth from, BandWidth to, std::size_t channels = 2);

NodeId create_nlms(TestCenter &center, BandWidth bandwidth = BandWidth::Full,
                   std::size_t channels = 2, std::size_t filter_length = 64);

RetCode set_gain(TestCenter &center, NodeId matrix, float gain);

RetCode set_imute(TestCenter &center, NodeId input, bool muted);

RetCode set_omute(TestCenter &center, NodeId output, bool muted);

RetCode set_high_priority(TestCenter &center, NodeId mixer_port, bool high);

// Hardware devices

NodeId create_idev(TestCenter &center, DevConfig config = {});

NodeId create_odev(TestCenter &center, DevConfig config = {});

void set_device_callback(TestCenter &center, ae_device_callback callback, void *user_data = nullptr);

NodeId create_player(TestCenter &center, BandWidth bandwidth = BandWidth::Full, std::size_t channels = 2);

RetCode play(TestCenter &center, NodeId player, const std::string &path,
             int repeat = 0, bool high_priority = false, float gain = 1.0f);

RetCode stop_play(TestCenter &center, NodeId player, const std::string &path = {});

// Network audio

NodeId create_onet(TestCenter &center, std::uint8_t send_token,
                   BandWidth bandwidth = BandWidth::Full, std::size_t channels = 2,
                   NetCodec codec = NetCodec::Pcm);

RetCode add_net_destination(TestCenter &center, NodeId sender, const NetDestination &dest);

RetCode remove_net_destination(TestCenter &center, NodeId sender, const NetDestination &dest);

RetCode clear_net_destinations(TestCenter &center, NodeId sender);

RetCode set_net_priority(TestCenter &center, NodeId sender, bool high);

NodeId create_inet(TestCenter &center, std::uint8_t recv_token,
                   BandWidth bandwidth = BandWidth::Full, std::size_t channels = 2);

RetCode set_net_muted(TestCenter &center, NodeId receiver, const NetSourceId &source, bool muted);

inline std::string center_snapshot(AudioCenter &center)
{
    return center.commands.sync([&] { return center.dump_json(); });
}

/// @brief Construct and register a test node on AudioCenter's control thread.
template <class T, class... Args>
NodeId add_test_node(AudioCenter &center, Args &&...args)
{
    static_assert(std::is_base_of<Node, T>::value, "Test plugin must derive from Node");
    return center.commands.sync([&] {
        return center.graph->add_node(std::make_unique<T>(std::forward<Args>(args)...));
    });
}

/// @brief Run fn with a borrowed draft node on AudioCenter's control thread.
/// @throws Error RetCode::EPORT, RetCode::ENODE, or RetCode::ETYPE on handle mismatch.
/// @note Follow the node's contract for concurrent access during rendering. Keep the borrow within fn.
template <class T, class Fn>
auto with_test_node(AudioCenter &center, NodeId id, Fn &&fn) -> decltype(fn(std::declval<T &>()))
{
    return center.commands.sync([&] { return fn(center.graph->node<T>(id)); });
}

} // namespace aereborn

#endif // AEREBORN_TESTS_SUPPORT_TEST_CENTER_H
