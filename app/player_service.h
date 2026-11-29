#ifndef AEREBORN_APP_PLAYER_SERVICE_H
#define AEREBORN_APP_PLAYER_SERVICE_H

#include "plugins/player.h"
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
    struct PlayerBinding;

    PlayerBinding &find_player(NodeId player);
    Player::Slot &find_free_slot(Player &player, const std::string &path);
    void stop_slot(Player::Slot &slot) noexcept;
    void read_loop() noexcept;

    CommandQueue &commands_;
    GraphService &graph_;
    std::atomic<float> gain_{1.0f};
    std::mutex reader_mutex_;
    std::condition_variable reader_cv_;
    // Bindings register under reader_mutex_ and unregister before the graph releases the node.
    std::vector<PlayerBinding *> reader_players_;
    // Borrowed only for the current slice. Stop waits for the reader to release it.
    Player::Slot *reading_ = nullptr;
    bool stopping_ = false;
    std::thread reader_;
};

} // namespace aereborn

#endif // AEREBORN_APP_PLAYER_SERVICE_H
