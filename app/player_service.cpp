#include "player_service.h"
#include "backend/wav_file.h"
#include "core/command_queue.h"
#include "core/resampler.h"
#include "graph_service.h"
#include "plugins/player.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <deque>

namespace aereborn
{
namespace
{

constexpr std::chrono::microseconds max_chunk_period = std::chrono::milliseconds(10);
constexpr std::chrono::milliseconds refill_interval{2};
constexpr auto micros_per_second = 1000000u;

void apply_gain(OFBlock block, float start, float target) noexcept
{
    if (start == target)
    {
        if (target == 1.0f)
            return;
        if (target == 0.0f)
        {
            block.clear();
            return;
        }
        for (std::size_t ch = 0; ch < block.channels(); ++ch)
        {
            auto *samples = block.channel(ch);
            for (std::size_t frame = 0; frame < block.frames(); ++frame)
                samples[frame] *= target;
        }
        return;
    }

    const auto last = block.frames() - 1;
    const auto scale = 1.0 / block.frames();
    for (std::size_t ch = 0; ch < block.channels(); ++ch)
    {
        auto *samples = block.channel(ch);
        for (std::size_t frame = 0; frame < last; ++frame)
        {
            const auto gain = static_cast<float>((static_cast<double>(start) * (last - frame) +
                                                  static_cast<double>(target) * (frame + 1)) * scale);
            samples[frame] *= gain;
        }
        samples[last] = target == 0.0f ? 0.0f : samples[last] * target;
    }
}

} // namespace

struct PlayerService::Voice
{
    Voice(Player &player, std::size_t slot) : player(player), slot(slot) {}

    void prepare(PortSpec source)
    {
        const auto dest = player.spec();
        if (source.bandwidth != cached_rate)
        {
            cached_rate = BandWidth::Unknown;
            const auto period = std::min(player.io_period(), max_chunk_period);
            const auto rate = static_cast<std::uint32_t>(source.bandwidth);
            chunk_input = std::max<std::size_t>(1, period.count() * rate / micros_per_second);
            chunk_output = SincResampler::max_output_frames(source.bandwidth, dest.bandwidth, chunk_input);
            fill_cap = std::min(player.capacity(), std::max(3 * chunk_output, 2 * player.max_block_frames()));
            resampler.prepare(dest.channels, source.bandwidth, dest.bandwidth);
            if (resampler.needs_fir())
                input.resize(source.channels, chunk_input);
            output.resize(dest.channels, chunk_output);
            cached_rate = source.bandwidth;
        }
        const auto frame_bytes = source.channels * sample_bytes(source.format);
        const auto bytes = chunk_input * frame_bytes;
        if (pcm.size() < bytes)
            pcm.resize(bytes);
        resampler.reset();
    }

    /// @brief Check for space for a complete slice from the producer side.
    bool can_pump() const noexcept { return player.slot_available(slot) <= fill_cap - chunk_output; }

    bool at_end() const noexcept
    {
        return !repeat && file.tell() == file.frame_count();
    }

    Result<std::size_t> read_frames() noexcept
    {
        if (at_end())
        {
            // Flush the FIR with zero input in the same slice size.
            const auto frames = std::min(tail_remaining, chunk_input);
            input.block(frames).clear();
            tail_remaining -= frames;
            return frames;
        }

        const auto spec = file.spec();
        const auto width = spec.channels * sample_bytes(spec.format);
        std::size_t frames = 0;
        while (frames < chunk_input)
        {
            if (file.tell() == file.frame_count())
            {
                if (!repeat)
                    break;
                const auto code = file.seek(0);
                if (!code)
                    return code;
                if (repeat > 0)
                    --repeat;
            }
            const auto read = file.read({pcm.data() + frames * width, spec, chunk_input - frames});
            if (!read)
                return read;
            frames += read.value();
        }
        decode_pcm({pcm.data(), spec, frames}, resampler.needs_fir() ? input.block(frames) : output.block(frames));
        if (at_end())
            tail_remaining = resampler.tail_frames();
        return frames;
    }

    /// @brief Read, convert and publish one slice. Return true after closing the file.
    bool pump() noexcept
    {
        const auto read = read_frames();
        auto frames = read ? read.value() : 0;
        if (frames && resampler.needs_fir())
        {
            const auto transfer = resampler.process(input.block(frames), output.block(chunk_output));
            assert(transfer.consumed == frames);
            frames = transfer.produced;
        }
        if (frames)
        {
            const auto target = target_gain.load(std::memory_order_acquire);
            const auto block = output.block(frames);
            apply_gain(block, applied_gain, target);
            applied_gain = target;
            const auto written = player.write_slot(slot, block);
            assert(written == frames);
            (void)written;
        }

        const bool finished = !read || (at_end() && !tail_remaining);
        if (finished)
            file.close();
        // Open after a full render block is buffered, or immediately at EOF for short sounds.
        if (!player.slot_status(slot).online)
        {
            const auto queued = player.slot_available(slot);
            if (queued >= player.max_block_frames() || (finished && queued))
                player.open_slot(slot, high_priority);
        }
        return finished;
    }

    void clear() noexcept
    {
        player.close_slot(slot);
        path.clear();
    }

    Player &player;
    const std::size_t slot;

    // A nonempty path reserves the slot until the control thread stops or reclaims it.
    std::string path;
    bool follow_gain = false;
    std::atomic<float> target_gain{1.0f};

    // The mutex publishes I/O state to the reader and protects scheduling.
    bool scheduled = false;
    WavFile file;
    bool high_priority = false;
    int repeat = 0;
    std::size_t tail_remaining = 0;
    float applied_gain = 1.0f;
    BandWidth cached_rate = BandWidth::Unknown;
    SincResampler resampler;
    std::vector<std::uint8_t> pcm;
    Buffer input;
    Buffer output;
    std::size_t chunk_input = 0;
    std::size_t chunk_output = 0;
    std::size_t fill_cap = 0;
};

struct PlayerService::PlayerBinding final : NodeBinding
{
    explicit PlayerBinding(PlayerService &service) : service(service) {}

    void bind(Node &node) override
    {
        assert(dynamic_cast<Player *>(&node));
        auto &player = static_cast<Player &>(node);
        std::deque<Voice> bound;
        for (std::size_t slot = 0; slot < player.voice_count(); ++slot)
            bound.emplace_back(player, slot);

        const std::lock_guard<std::mutex> lock(service.reader_mutex_);
        auto &registry = service.reader_voices_;
        registry.resize(registry.size() + bound.size());
        auto entry = registry.end() - bound.size();
        for (auto &voice : bound)
            *entry++ = &voice;
        voices.swap(bound);
    }

    const Backend *backend() const noexcept override { return nullptr; }
    void start() noexcept override { online = true; }

    void stop() noexcept override
    {
        online = false;
        stop_voices();
    }

    void stop_voices() noexcept
    {
        for (auto &voice : voices)
            if (!voice.path.empty())
                service.stop_voice(voice);
    }

    void unbind() noexcept override
    {
        if (voices.empty())
            return;
        stop();
        {
            const std::lock_guard<std::mutex> lock(service.reader_mutex_);
            auto &registry = service.reader_voices_;
            const auto first = std::find(registry.begin(), registry.end(), &voices.front());
            assert(first != registry.end());
            registry.erase(first, first + voices.size());
        }
        voices.clear();
    }

    PlayerService &service;
    std::deque<Voice> voices;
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

    auto &voice = find_free_voice(binding, path);
    throw_if_error(voice.file.open_read(path));
    const auto close = [&voice]() noexcept {
        voice.file.close();
        voice.path.clear();
    };
    ScopeExit<decltype(close)> rollback(close);
    const auto spec = voice.file.spec();
    if (spec.channels != voice.player.spec().channels)
        throw Error(RetCode::INVFMT);
    if (!voice.file.frame_count())
        return;

    voice.prepare(spec);
    voice.path = path;
    voice.high_priority = high_priority;
    voice.repeat = repeat;
    voice.tail_remaining = 0;
    voice.follow_gain = gain < 0.0f;
    voice.applied_gain = voice.follow_gain ? gain_ : gain;
    voice.target_gain.store(voice.applied_gain, std::memory_order_relaxed);
    if (!reader_.joinable())
        reader_ = std::thread(&PlayerService::read_loop, this);

    {
        const std::lock_guard<std::mutex> lock(reader_mutex_);
        voice.scheduled = true;
    }
    rollback.dismiss();
    reader_cv_.notify_one();
}

PlayerService::Voice &PlayerService::find_free_voice(PlayerBinding &binding, const std::string &path)
{
    const std::lock_guard<std::mutex> lock(reader_mutex_);
    Voice *free = nullptr;
    for (auto &voice : binding.voices)
    {
        // A stopped voice has no in-flight read. At EOF only the graph can advance the ring cursor.
        if (!voice.path.empty() && !voice.scheduled && !voice.player.slot_available(voice.slot))
            voice.clear();
        if (voice.path == path)
            throw Error(RetCode::BUSY);
        if (voice.path.empty() && !free)
            free = &voice;
    }
    if (!free)
        throw Error(RetCode::BUSY);
    return *free;
}

void PlayerService::stop_voice(Voice &voice) noexcept
{
    {
        std::unique_lock<std::mutex> lock(reader_mutex_);
        voice.scheduled = false;
        reader_cv_.wait(lock, [&] { return reading_ != &voice; });
    }
    voice.file.close();
    voice.clear();
}

void PlayerService::stop_play(NodeId player, const std::string &path)
{
    assert(commands_.on_thread());
    auto &binding = find_player(player);
    if (path.empty())
        return;
    const auto voice = std::find_if(binding.voices.begin(), binding.voices.end(),
                                    [&](const Voice &voice) { return voice.path == path; });
    if (voice != binding.voices.end())
        stop_voice(*voice);
}

void PlayerService::stop_play(NodeId player)
{
    assert(commands_.on_thread());
    find_player(player).stop_voices();
}

void PlayerService::stop_play(const std::string &path)
{
    assert(commands_.on_thread());
    if (path.empty())
        return;
    for (auto *voice : reader_voices_)
        if (voice->path == path)
            stop_voice(*voice);
}

void PlayerService::set_gain(float gain)
{
    assert(commands_.on_thread());
    if (!std::isfinite(gain) || gain < 0.0f)
        throw Error(RetCode::EPARAM);
    gain_ = gain;
    for (auto *voice : reader_voices_)
        if (!voice->path.empty() && voice->follow_gain)
            voice->target_gain.store(gain, std::memory_order_release);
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
    std::size_t next = 0;
    std::unique_lock<std::mutex> lock(reader_mutex_);
    while (!stopping_)
    {
        bool pending = false;
        Voice *selected = nullptr;
        const auto count = reader_voices_.size();
        for (std::size_t i = 0; i < count; ++i)
        {
            if (next >= count)
                next = 0;
            auto *voice = reader_voices_[next++];
            if (!voice->scheduled)
                continue;
            pending = true;
            if (voice->can_pump())
            {
                selected = voice;
                break;
            }
        }
        if (!selected)
        {
            if (pending)
                reader_cv_.wait_for(lock, refill_interval);
            else
                reader_cv_.wait(lock);
            continue;
        }

        // Removal waits for this slice before unregistering the voice. No registry iterator escapes the lock.
        reading_ = selected;
        lock.unlock();
        const auto finished = selected->pump();
        lock.lock();
        reading_ = nullptr;
        if (!selected->scheduled)
            reader_cv_.notify_one();
        else if (finished)
            selected->scheduled = false;
    }
}

} // namespace aereborn
