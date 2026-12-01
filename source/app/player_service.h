#ifndef AEREBORN_APP_PLAYER_SERVICE_H
#define AEREBORN_APP_PLAYER_SERVICE_H

#include "audio_types.h"
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

namespace aereborn
{

class GraphService;

/// @brief Manage the center's WAV players and their shared reader.
/// @note Shut down the reader and destroy the graph before destroying the service.
class PlayerService
{
  public:
    NodeId create_player(GraphService &graph, BandWidth bandwidth, std::size_t channels);
    void play(GraphService &graph, NodeId player, const std::string &path, int repeat, bool high_priority, float gain);
    void stop_play(GraphService &graph, NodeId player, const std::string &path);
    /// @brief Join the reader before graph teardown on the control thread.
    void shutdown() noexcept;

  private:
    struct PlayerBinding;
    struct Voice;

    Voice &find_free_voice(PlayerBinding &binding, const std::string &path);
    void read_loop() noexcept;

    std::mutex reader_mutex_;
    std::condition_variable reader_cv_;
    // The graph owns the bindings. The reader visits them in turn under reader_mutex_.
    std::vector<PlayerBinding *> players_;
    std::size_t next_player_ = 0;
    // Borrowed during a read slice or slot close. Stop waits for the reader to release it.
    Voice *reading_ = nullptr;
    bool stopping_ = false;
    std::thread reader_;
};

} // namespace aereborn

#endif // AEREBORN_APP_PLAYER_SERVICE_H
