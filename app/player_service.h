#ifndef AEREBORN_APP_PLAYER_SERVICE_H
#define AEREBORN_APP_PLAYER_SERVICE_H

#include "audio_types.h"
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
    PlayerService(CommandQueue &commands, GraphService &graph);

    NodeId create_player(BandWidth bandwidth, std::size_t channels, std::size_t voices,
                         std::chrono::microseconds io_period);
    void play(NodeId player, const std::string &path, int repeat, bool high_priority, float gain);
    void stop_play(NodeId player, const std::string &path);
    void stop_play(NodeId player);
    void stop_play(const std::string &path);
    void set_gain(float gain);
    /// @brief Join the reader before graph teardown on the control thread.
    void shutdown() noexcept;

  private:
    struct Voice;
    struct PlayerBinding;

    PlayerBinding &find_player(NodeId player);
    Voice &find_free_voice(PlayerBinding &binding, const std::string &path);
    void stop_voice(Voice &voice) noexcept;
    void read_loop() noexcept;

    CommandQueue &commands_;
    GraphService &graph_;
    float gain_ = 1.0f;
    std::mutex reader_mutex_;
    std::condition_variable reader_cv_;
    // Only the control thread changes the registry, under reader_mutex_. Bindings retain ownership.
    std::vector<Voice *> reader_voices_;
    Voice *reading_ = nullptr;
    bool stopping_ = false;
    std::thread reader_;
};

} // namespace aereborn

#endif // AEREBORN_APP_PLAYER_SERVICE_H
