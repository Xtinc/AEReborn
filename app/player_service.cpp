#include "player_service.h"
#include "core/command_queue.h"
#include "graph_service.h"
#include <algorithm>
#include <cmath>
#include <utility>

namespace aereborn
{
namespace
{
constexpr std::chrono::milliseconds refill_interval{2};
} // namespace

struct PlayerService::PlayerBinding final : NodeBinding
{
    explicit PlayerBinding(PlayerService &service) : service(service) {}

    void bind(Node &node) override
    {
        assert(dynamic_cast<Player *>(&node));
        const std::lock_guard<std::mutex> lock(service.reader_mutex_);
        service.reader_players_.push_back(this);
        player = &static_cast<Player &>(node);
    }

    const Backend *backend() const noexcept override { return nullptr; }
    void start() noexcept override
    {
        const std::lock_guard<std::mutex> lock(service.reader_mutex_);
        online = true;
    }

    void stop() noexcept override
    {
        std::unique_lock<std::mutex> lock(service.reader_mutex_);
        online = false;
        stop_slots(std::move(lock));
    }

    void stop_slots(std::unique_lock<std::mutex> lock) noexcept
    {
        using Phase = Player::Slot::Phase;
        for (auto &slot : player->slots_)
            slot.phase = Phase::Idle;
        service.reader_cv_.wait(lock, [&] { return !service.reading_ || &service.reading_->player != player; });
        lock.unlock();
        for (auto &slot : player->slots_)
            if (!slot.path.empty())
                slot.reset_stream();
    }

    void stop_path(const std::string &path) noexcept
    {
        for (auto &slot : player->slots_)
            if (slot.path == path)
            {
                service.stop_slot(slot);
                return;
            }
    }

    void unbind() noexcept override
    {
        if (!player)
            return;
        std::unique_lock<std::mutex> lock(service.reader_mutex_);
        auto &registry = service.reader_players_;
        const auto entry = std::find(registry.begin(), registry.end(), this);
        assert(entry != registry.end());
        registry.erase(entry);
        online = false;
        // Only a slice already in progress can still borrow this player's slots.
        stop_slots(std::move(lock));
        player = nullptr;
    }

    PlayerService &service;
    Player *player = nullptr;
    // The control thread writes under reader_mutex_; the reader only inspects online players' slots.
    bool online = false;
};

PlayerService::PlayerService(CommandQueue &commands, GraphService &graph) : commands_(commands), graph_(graph) {}

NodeId PlayerService::create_player(BandWidth bandwidth, std::size_t channels, std::size_t voices,
                                    std::chrono::microseconds io_period)
{
    assert(commands_.on_thread());
    return graph_.add_endpoint(std::make_unique<Player>(bandwidth, channels, voices, io_period),
                               std::make_shared<PlayerBinding>(*this));
}

PlayerService::PlayerBinding &PlayerService::find_player(NodeId player)
{
    if (auto *found = dynamic_cast<PlayerBinding *>(graph_.binding(player)))
        return *found;
    throw Error(RetCode::ETYPE);
}

void PlayerService::play(NodeId player, const std::string &path, int repeat, bool high_priority, float gain)
{
    assert(commands_.on_thread());
    auto &binding = find_player(player);
    if (path.empty() || path.find('\0') != std::string::npos || !std::isfinite(gain))
        throw Error(RetCode::EPARAM);
    if (!binding.online)
        throw Error(RetCode::ESTATE);

    auto &slot = find_free_slot(*binding.player, path);
    throw_if_error(slot.file.open_read(path));
    const auto close = [&slot]() noexcept {
        slot.file.close();
        slot.path.clear();
    };
    ScopeExit<decltype(close)> rollback(close);
    const auto spec = slot.file.spec();
    if (spec.channels != binding.player->spec().channels)
        throw Error(RetCode::INVFMT);
    if (!slot.file.frame_count())
        return;

    slot.prepare_stream(spec);
    slot.path = path;
    slot.high_priority = high_priority;
    slot.repeat = repeat;
    slot.requested_gain = gain;
    slot.applied_gain = gain < 0.0f ? gain_.load(std::memory_order_relaxed) : gain;
    if (!reader_.joinable())
        reader_ = std::thread(&PlayerService::read_loop, this);

    {
        const std::lock_guard<std::mutex> lock(reader_mutex_);
        slot.phase = Player::Slot::Phase::Priming;
    }
    rollback.dismiss();
    reader_cv_.notify_one();
}

Player::Slot &PlayerService::find_free_slot(Player &player, const std::string &path)
{
    using Phase = Player::Slot::Phase;
    const std::lock_guard<std::mutex> lock(reader_mutex_);
    Player::Slot *free = nullptr;
    for (auto &slot : player.slots_)
    {
        if (slot.phase == Phase::Draining && !slot.available())
        {
            slot.reset_stream();
            slot.phase = Phase::Idle;
        }
        if (slot.path == path)
            throw Error(RetCode::BUSY);
        if (slot.phase == Phase::Idle && !free)
            free = &slot;
    }
    if (!free)
        throw Error(RetCode::BUSY);
    return *free;
}

void PlayerService::stop_slot(Player::Slot &slot) noexcept
{
    using Phase = Player::Slot::Phase;
    {
        std::unique_lock<std::mutex> lock(reader_mutex_);
        // Cancel refills. The control thread can reuse the slot once reset_stream() returns.
        slot.phase = Phase::Idle;
        reader_cv_.wait(lock, [&] { return reading_ != &slot; });
    }
    slot.reset_stream();
}

void PlayerService::stop_play(NodeId player, const std::string &path)
{
    assert(commands_.on_thread());
    auto &binding = find_player(player);
    if (!path.empty())
        binding.stop_path(path);
}

void PlayerService::stop_play(NodeId player)
{
    assert(commands_.on_thread());
    auto &binding = find_player(player);
    binding.stop_slots(std::unique_lock<std::mutex>(reader_mutex_));
}

void PlayerService::stop_play(const std::string &path)
{
    assert(commands_.on_thread());
    if (path.empty())
        return;
    for (auto *binding : reader_players_)
        binding->stop_path(path);
}

void PlayerService::set_gain(float gain)
{
    assert(commands_.on_thread());
    if (!std::isfinite(gain) || gain < 0.0f)
        throw Error(RetCode::EPARAM);
    gain_.store(gain, std::memory_order_relaxed);
}

void PlayerService::shutdown() noexcept
{
    assert(commands_.on_thread());
    if (!reader_.joinable())
        return;
    {
        const std::lock_guard<std::mutex> lock(reader_mutex_);
        stopping_ = true;
    }
    reader_cv_.notify_one();
    reader_.join();
}

void PlayerService::read_loop() noexcept
{
    using Phase = Player::Slot::Phase;
    std::size_t next_player = 0;
    std::size_t next_slot = 0;
    std::unique_lock<std::mutex> lock(reader_mutex_);
    while (!stopping_)
    {
        bool pending = false;
        const auto count = reader_players_.size();
        if (count)
        {
            if (next_player >= count)
                next_player = 0;
            const auto &first = *reader_players_[next_player];
            if (!first.online || next_slot >= first.player->voice_count())
                next_slot = 0;
            const auto start_player = next_player;
            const auto start_slot = next_slot;
            do
            {
                const auto &binding = *reader_players_[next_player];
                auto *slot = binding.online ? &binding.player->slot(next_slot) : nullptr;
                if (!slot || ++next_slot == binding.player->voice_count())
                {
                    if (++next_player == count)
                        next_player = 0;
                    next_slot = 0;
                }
                if (!slot || (slot->phase != Phase::Priming && slot->phase != Phase::Playing))
                    continue;
                pending = true;
                if (slot->can_pump())
                {
                    reading_ = slot;
                    break;
                }
            } while (next_player != start_player || next_slot != start_slot);
        }
        if (!reading_)
        {
            if (pending)
                reader_cv_.wait_for(lock, refill_interval);
            else
                reader_cv_.wait(lock);
            continue;
        }

        // Unbind removes the player from the registry and waits for this borrow to end.
        auto &slot = *reading_;
        lock.unlock();
        const auto finished = slot.pump(gain_);
        lock.lock();
        const bool cancelled = slot.phase == Phase::Idle;
        if (!cancelled)
            slot.finish_slice(finished);
        reading_ = nullptr;
        if (cancelled)
            reader_cv_.notify_one();
    }
}

} // namespace aereborn
