#ifndef AEREBORN_APP_PLAYER_SERVICE_H
#define AEREBORN_APP_PLAYER_SERVICE_H

#include "audio_types.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace aereborn
{

class CommandQueue;
class GraphService;

/// @brief Manage the center's WAV player and its lazily started reader.
/// @note Shut down the reader and destroy the graph before destroying the service.
class PlayerService
{
  public:
    explicit PlayerService(CommandQueue &commands);

    NodeId create_player(GraphService &graph, BandWidth bandwidth, std::size_t channels, std::size_t voices,
                         std::chrono::microseconds io_period);
    void play(const std::string &path, int repeat, bool high_priority, float gain);
    void stop_play(const std::string &path);
    void stop_play();
    void set_gain(float gain);
    /// @brief Join the reader before graph teardown on the control thread.
    void shutdown() noexcept;

  private:
    struct PlayerBinding;
    struct Voice;

    Voice &find_free_voice(PlayerBinding &binding, const std::string &path);
    void read_loop() noexcept;

    CommandQueue &commands_;
    std::atomic<float> gain_{1.0f};
    std::mutex reader_mutex_;
    std::condition_variable reader_cv_;
    // Set and cleared under reader_mutex_ before the graph releases the binding.
    PlayerBinding *binding_ = nullptr;
    // Borrowed during a read slice or slot close. Stop waits for the reader to release it.
    Voice *reading_ = nullptr;
    bool stopping_ = false;
    std::thread reader_;
};

} // namespace aereborn

#endif // AEREBORN_APP_PLAYER_SERVICE_H
