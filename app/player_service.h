#ifndef AEREBORN_APP_PLAYER_SERVICE_H
#define AEREBORN_APP_PLAYER_SERVICE_H

#include "audio_types.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

namespace aereborn
{

class CommandQueue;
class GraphService;

/// @brief Manage WAV voices on the control thread with one shared, lazily started reader.
/// @note Shut down the reader and destroy the graph before destroying the service.
class PlayerService
{
  public:
    explicit PlayerService(CommandQueue &commands);

    NodeId create_player(GraphService &graph, BandWidth bandwidth, std::size_t channels, std::size_t voices,
                         std::chrono::microseconds io_period);
    void play(GraphService &graph, NodeId player, const std::string &path, int repeat, bool high_priority, float gain);
    void stop_play(GraphService &graph, NodeId player, const std::string &path);
    void stop_play(GraphService &graph, NodeId player);
    void stop_play(const std::string &path);
    void set_gain(float gain);
    /// @brief Join the reader before graph teardown on the control thread.
    void shutdown() noexcept;

  private:
    struct PlayerBinding;
    struct Voice;

    static PlayerBinding &find_player(GraphService &graph, NodeId player);
    Voice &find_free_voice(PlayerBinding &binding, const std::string &path);
    void stop_voice(Voice &voice) noexcept;
    void read_loop() noexcept;

    CommandQueue &commands_;
    std::atomic<float> gain_{1.0f};
    std::mutex reader_mutex_;
    std::condition_variable reader_cv_;
    // Bindings register under reader_mutex_ and unregister before the graph releases the node.
    std::vector<PlayerBinding *> reader_players_;
    // Borrowed only for the current slice. Stop waits for the reader to release it.
    Voice *reading_ = nullptr;
    bool stopping_ = false;
    std::thread reader_;
};

} // namespace aereborn

#endif // AEREBORN_APP_PLAYER_SERVICE_H
