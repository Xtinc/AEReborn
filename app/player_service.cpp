#include "player_service.h"
#include "core/audio_message.h"
#include "backend/wav_file.h"
#include "core/command_queue.h"
#include "core/sinc_resampler.h"
#include "graph_service.h"
#include "plugins/player.h"
#include <algorithm>
#include <cmath>
#include <deque>
#include <utility>

namespace aereborn
{
namespace
{
constexpr std::chrono::milliseconds refill_interval{2};
constexpr auto micros_per_second = 1000000u;
constexpr std::chrono::microseconds max_chunk_period = std::chrono::milliseconds(10);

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
    Voice(const Player &player, Player::Slot &slot) noexcept : player(player), slot(slot) {}

    enum class Phase { Idle, Priming, Playing, Draining };

    void prepare_stream(PortSpec source);
    bool can_pump() const noexcept { return slot.available() <= refill_threshold; }
    bool at_end() const noexcept { return !repeat && file.tell() == file.frame_count(); }
    Result<std::size_t> read_frames() noexcept;
    bool pump(const std::atomic<float> &default_gain) noexcept;
    void finish_slice(bool finished) noexcept;
    void reset_stream() noexcept;

    const Player &player;
    Player::Slot &slot;
    // The reader mutex protects phase. A borrowed voice can finish one slice before stop resets it.
    Phase phase = Phase::Idle;
    std::string path;
    WavFile file;
    bool high_priority = false;
    int repeat = 0;
    std::size_t tail_remaining = 0;
    float requested_gain = -1.0f;
    float applied_gain = 1.0f;
    BandWidth cached_rate = BandWidth::Unknown;
    SincResampler resampler;
    std::vector<std::uint8_t> pcm;
    Buffer input;
    Buffer output;
    std::size_t chunk_input = 0;
    std::size_t chunk_output = 0;
    std::size_t refill_threshold = 0;
};

void PlayerService::Voice::prepare_stream(PortSpec source)
{
    if (source.bandwidth == cached_rate)
        resampler.reset();
    else
    {
        cached_rate = BandWidth::Unknown;
        const auto dest = player.spec();
        const auto period = std::min(player.io_period(), max_chunk_period);
        const auto rate = static_cast<std::uint32_t>(source.bandwidth);
        chunk_input = std::max<std::size_t>(1, period.count() * rate / micros_per_second);
        chunk_output = SincResampler::max_output_frames(source.bandwidth, dest.bandwidth, chunk_input);
        resampler.prepare(dest.channels, source.bandwidth, dest.bandwidth);
        if (resampler.needs_fir())
            input.resize(source.channels, chunk_input);
        output.resize(dest.channels, chunk_output);
        const auto fill_cap = std::min(player.capacity(), std::max(3 * chunk_output, 4 * player.max_block_frames()));
        assert(chunk_output <= fill_cap);
        refill_threshold = fill_cap - chunk_output;
        cached_rate = source.bandwidth;
    }
    const auto bytes = chunk_input * source.channels * sample_bytes(source.format);
    if (pcm.size() < bytes)
        pcm.resize(bytes);
    tail_remaining = 0;
}

Result<std::size_t> PlayerService::Voice::read_frames() noexcept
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
    const auto read = file.read_looping({pcm.data(), spec, chunk_input}, repeat);
    if (!read)
    {
        AUDIO_ERROR_PRINT("path=\"%s\" read failed: %s", path.c_str(), read.ret_code().what());
        return read;
    }
    const auto frames = read.value();
    decode_pcm({pcm.data(), spec, frames}, resampler.needs_fir() ? input.block(frames) : output.block(frames));
    if (at_end())
        tail_remaining = resampler.tail_frames();
    return frames;
}

bool PlayerService::Voice::pump(const std::atomic<float> &default_gain) noexcept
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
        const auto target = requested_gain < 0.0f ? default_gain.load(std::memory_order_relaxed) : requested_gain;
        const auto block = output.block(frames);
        apply_gain(block, applied_gain, target);
        applied_gain = target;
        const auto written = slot.write(block);
        assert(written == frames);
        (void)written;
    }

    const bool finished = !read || (at_end() && !tail_remaining);
    if (finished)
        file.close();
    return finished;
}

void PlayerService::Voice::finish_slice(bool finished) noexcept
{
    if (phase == Phase::Priming)
    {
        // Short sounds can start as soon as their final frames are buffered.
        const auto queued = slot.available();
        if (queued >= player.max_block_frames() || (finished && queued))
        {
            slot.open(high_priority);
            phase = Phase::Playing;
        }
    }
    if (finished)
        phase = Phase::Draining;
}

void PlayerService::Voice::reset_stream() noexcept
{
    file.close();
    slot.close();
    path.clear();
}

struct PlayerService::PlayerBinding final : NodeBinding
{
    explicit PlayerBinding(PlayerService &service) : service(service) {}

    void bind(Node &node) override
    {
        assert(dynamic_cast<Player *>(&node));
        auto &endpoint = static_cast<Player &>(node);
        for (std::size_t i = 0; i < endpoint.voice_count(); ++i)
            voices.emplace_back(endpoint, endpoint.slot(i));
        const std::lock_guard<std::mutex> lock(service.reader_mutex_);
        service.reader_players_.push_back(this);
        endpoint.attach_producer();
        player = &endpoint;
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
        stop_voices(std::move(lock));
    }

    void stop_voices(std::unique_lock<std::mutex> lock) noexcept
    {
        using Phase = Voice::Phase;
        for (auto &voice : voices)
            voice.phase = Phase::Idle;
        service.reader_cv_.wait(lock, [&] { return !service.reading_ || &service.reading_->player != player; });
        lock.unlock();
        for (auto &voice : voices)
            if (!voice.path.empty())
                voice.reset_stream();
    }

    void stop_path(const std::string &path) noexcept
    {
        for (auto &voice : voices)
            if (voice.path == path)
            {
                service.stop_voice(voice);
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
        // Only a slice already in progress can still borrow this player's voices.
        stop_voices(std::move(lock));
        voices.clear();
        player->detach_producer();
        player = nullptr;
    }

    PlayerService &service;
    Player *player = nullptr;
    std::deque<Voice> voices;
    // The control thread writes under reader_mutex_; the reader only inspects online players' voices.
    bool online = false;
};

PlayerService::PlayerService(CommandQueue &commands) : commands_(commands) {}

NodeId PlayerService::create_player(GraphService &graph, BandWidth bandwidth, std::size_t channels, std::size_t voices,
                                    std::chrono::microseconds io_period)
{
    assert(commands_.on_thread());
    return graph.add_endpoint(std::make_unique<Player>(bandwidth, channels, voices, io_period),
                              std::make_shared<PlayerBinding>(*this));
}

PlayerService::PlayerBinding &PlayerService::find_player(GraphService &graph, NodeId player)
{
    if (auto *found = dynamic_cast<PlayerBinding *>(graph.binding(player)))
        return *found;
    throw Error(RetCode::ETYPE);
}

void PlayerService::play(GraphService &graph, NodeId player, const std::string &path, int repeat, bool high_priority,
                         float gain)
{
    assert(commands_.on_thread());
    auto &binding = find_player(graph, player);
    if (path.empty() || path.find('\0') != std::string::npos || !std::isfinite(gain))
        throw Error(RetCode::EPARAM);
    if (!binding.online)
        throw Error(RetCode::ESTATE);

    auto &voice = find_free_voice(binding, path);
    throw_if_error(voice.file.open_read(path));
    auto rollback = make_scope_exit([&voice]() noexcept {
        voice.file.close();
        voice.path.clear();
    });
    const auto spec = voice.file.spec();
    if (spec.channels != binding.player->spec().channels)
        throw Error(RetCode::INVFMT);
    if (!voice.file.frame_count())
        return;

    voice.prepare_stream(spec);
    voice.path = path;
    voice.high_priority = high_priority;
    voice.repeat = repeat;
    voice.requested_gain = gain;
    voice.applied_gain = gain < 0.0f ? gain_.load(std::memory_order_relaxed) : gain;
    if (!reader_.joinable())
        reader_ = std::thread(&PlayerService::read_loop, this);

    {
        const std::lock_guard<std::mutex> lock(reader_mutex_);
        voice.phase = Voice::Phase::Priming;
    }
    rollback.dismiss();
    AUDIO_INFO_PRINT("player=%llu path=\"%s\" repeat=%d high=%d",
                     static_cast<unsigned long long>(player.node()), path.c_str(), repeat, high_priority);
    reader_cv_.notify_one();
}

PlayerService::Voice &PlayerService::find_free_voice(PlayerBinding &binding, const std::string &path)
{
    using Phase = Voice::Phase;
    const std::lock_guard<std::mutex> lock(reader_mutex_);
    Voice *free = nullptr;
    for (auto &voice : binding.voices)
    {
        if (voice.phase == Phase::Draining && !voice.slot.available())
        {
            voice.reset_stream();
            voice.phase = Phase::Idle;
        }
        if (voice.path == path)
            throw Error(RetCode::BUSY);
        if (voice.phase == Phase::Idle && !free)
            free = &voice;
    }
    if (!free)
        throw Error(RetCode::BUSY);
    return *free;
}

void PlayerService::stop_voice(Voice &voice) noexcept
{
    using Phase = Voice::Phase;
    {
        std::unique_lock<std::mutex> lock(reader_mutex_);
        // Cancel refills. The control thread can reuse the voice once reset_stream() returns.
        voice.phase = Phase::Idle;
        reader_cv_.wait(lock, [&] { return reading_ != &voice; });
    }
    voice.reset_stream();
}

void PlayerService::stop_play(GraphService &graph, NodeId player, const std::string &path)
{
    assert(commands_.on_thread());
    auto &binding = find_player(graph, player);
    if (!path.empty())
        binding.stop_path(path);
}

void PlayerService::stop_play(GraphService &graph, NodeId player)
{
    assert(commands_.on_thread());
    auto &binding = find_player(graph, player);
    binding.stop_voices(std::unique_lock<std::mutex>(reader_mutex_));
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
    using Phase = Voice::Phase;
    std::size_t next_player = 0;
    std::size_t next_voice = 0;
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
            if (!first.online || next_voice >= first.voices.size())
                next_voice = 0;
            const auto start_player = next_player;
            const auto start_voice = next_voice;
            do
            {
                auto &binding = *reader_players_[next_player];
                auto *voice = binding.online ? &binding.voices[next_voice] : nullptr;
                if (!voice || ++next_voice == binding.voices.size())
                {
                    if (++next_player == count)
                        next_player = 0;
                    next_voice = 0;
                }
                if (!voice || (voice->phase != Phase::Priming && voice->phase != Phase::Playing))
                    continue;
                pending = true;
                if (voice->can_pump())
                {
                    reading_ = voice;
                    break;
                }
            } while (next_player != start_player || next_voice != start_voice);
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
        auto &voice = *reading_;
        lock.unlock();
        const auto finished = voice.pump(gain_);
        lock.lock();
        const bool cancelled = voice.phase == Phase::Idle;
        if (!cancelled)
            voice.finish_slice(finished);
        reading_ = nullptr;
        if (cancelled)
            reader_cv_.notify_one();
    }
}

} // namespace aereborn
