#include "player_service.h"
#include "core/audio_primitives.h"
#include "backend/wav_file.h"
#include "core/sinc_resampler.h"
#include "graph_service.h"
#include "plugins/stream_nodes.h"
#include <algorithm>
#include <bitset>
#include <chrono>
#include <deque>
#include <utility>
#include <vector>

using namespace aereborn;

namespace
{

constexpr std::chrono::milliseconds read_batch_period{10};

void apply_gain(OFBlock block, float gain) noexcept
{
    if (gain == 1.0f)
        return;
    if (gain == 0.0f)
    {
        block.clear();
        return;
    }
    for (std::size_t ch = 0; ch < block.channels(); ++ch)
    {
        auto *samples = block.channel(ch);
        for (std::size_t frame = 0; frame < block.frames(); ++frame)
            samples[frame] *= gain;
    }
}
} // namespace

struct PlayerService::Voice
{
    Voice(PlayerBinding &binding, Player::Slot &slot) noexcept : binding(binding), slot(slot) {}

    enum class Phase { Idle, Priming, Playing, Draining };

    void prepare_stream(PortSpec source);
    bool at_end() const noexcept { return !repeat && file.tell() == file.frame_count(); }
    Result<std::size_t> read_frames() noexcept;
    bool pump() noexcept;
    void finish_slice(bool finished) noexcept;
    void close_stream() noexcept;

    PlayerBinding &binding;
    Player::Slot &slot;
    // The reader mutex protects phase and path transitions across the reader and control threads.
    Phase phase = Phase::Idle;
    std::string path;
    WavFile file;
    bool high_priority = false;
    int repeat = 0;
    std::size_t tail_remaining = 0;
    float gain = 1.0f;
    SincResampler resampler;
    std::vector<std::uint8_t> pcm;
    Buffer input;
    Buffer output;
    std::size_t chunk_input = 0;
    std::size_t chunk_output = 0;
    std::size_t refill_threshold = 0;
};

struct PlayerService::PlayerBinding final : NodeBinding
{
    PlayerBinding(PlayerService &service, DiagJournal &journal) : service(service), journal(journal) {}

    void bind(NodeId node_id, Node &node) override
    {
        assert(dynamic_cast<Player *>(&node));
        id = node_id;
        auto &endpoint = static_cast<Player &>(node);
        for (std::size_t i = 0; i < endpoint.voice_count(); ++i)
            voices.emplace_back(*this, endpoint.slot(i));
        const std::lock_guard<std::mutex> lock(service.reader_mutex_);
        service.players_.push_back(this);
        endpoint.attach_producer();
        player = &endpoint;
    }

    void inspect(DiagWriter &out) const override
    {
        constexpr const char *phases[] = {"idle", "priming", "playing", "draining"};
        const std::lock_guard<std::mutex> lock(service.reader_mutex_);
        out.begin_object("player_status");
        out.field_bool("online", online);
        out.begin_array("voices");
        for (const auto &voice : voices)
        {
            const bool active = voice.phase != Voice::Phase::Idle;
            out.begin_object();
            out.field_string("phase", phases[static_cast<unsigned>(voice.phase)]);
            if (active)
                out.field_string("file", voice.path.c_str() + file_name_offset(voice.path));
            else
                out.field_null("file");
            out.field_bool("high", active && voice.high_priority);
            if (active)
                out.field_double("gain", voice.gain);
            else
                out.field_null("gain");
            out.end_object();
        }
        out.end_array();
        out.end_object();
    }

    void start() noexcept override
    {
        const std::lock_guard<std::mutex> lock(service.reader_mutex_);
        online = true;
    }

    void stop() noexcept override
    {
        std::unique_lock<std::mutex> lock(service.reader_mutex_);
        online = false;
        stop_voices(lock);
    }

    void stop_voices(std::unique_lock<std::mutex> &lock) noexcept
    {
        using Phase = Voice::Phase;
        for (auto &voice : voices)
            voice.phase = Phase::Idle;
        service.reader_cv_.wait(lock, [&] { return !service.reading_ || &service.reading_->binding != this; });
        std::bitset<Player::max_voices> active;
        for (std::size_t i = 0; i < voices.size(); ++i)
            if (!voices[i].path.empty())
            {
                voices[i].path.clear();
                active[i] = true;
            }
        lock.unlock();
        for (std::size_t i = 0; i < voices.size(); ++i)
            if (active[i])
                voices[i].close_stream();
    }

    void unbind() noexcept override
    {
        if (!player)
            return;
        std::unique_lock<std::mutex> lock(service.reader_mutex_);
        auto &players = service.players_;
        auto &next = service.next_player_;
        const auto entry = std::find(players.begin(), players.end(), this);
        if (static_cast<std::size_t>(entry - players.begin()) < next)
            --next;
        players.erase(entry);
        if (next == players.size())
            next = 0;
        online = false;
        // Only the reader's current operation can still borrow this player's voices.
        stop_voices(lock);
        voices.clear();
        player->detach_producer();
        player = nullptr;
    }

    Voice &find_free_voice(const std::string &path);
    void reclaim_voice(std::unique_lock<std::mutex> &lock, Voice &voice) noexcept;

    Voice *next_readable(std::chrono::milliseconds &wait) noexcept
    {
        if (!online)
            return nullptr;
        const auto rate = player->spec().bandwidth;
        const auto start_voice = next_voice;
        do
        {
            auto &voice = voices[next_voice];
            if (++next_voice == voices.size())
                next_voice = 0;
            if (voice.phase == Voice::Phase::Idle)
                continue;
            const auto queued = voice.slot.available();
            const auto threshold = voice.phase == Voice::Phase::Draining ? 0 : voice.refill_threshold;
            if (queued <= threshold)
                return &voice;
            const auto duration = frame_duration(rate, queued - threshold);
            wait = std::min(wait, std::chrono::duration_cast<std::chrono::milliseconds>(duration));
        } while (next_voice != start_voice);
        return nullptr;
    }

    PlayerService &service;
    DiagJournal &journal;
    NodeId id;
    Player *player = nullptr;
    std::deque<Voice> voices;
    std::size_t next_voice = 0; // Reader's round-robin position for this binding.
    // The control thread writes under reader_mutex_; the reader scans voices while online.
    bool online = false;
};

void PlayerService::Voice::prepare_stream(PortSpec source)
{
    const auto dest = binding.player->spec();
    chunk_input = static_cast<std::size_t>(frames_floor(source.bandwidth, read_batch_period));
    chunk_output = SincResampler::max_output_frames(source.bandwidth, dest.bandwidth, chunk_input);
    resampler.prepare(source.channels, source.bandwidth, dest.bandwidth);
    if (resampler.needs_fir())
        input.resize(source.channels, chunk_input);
    output.resize(dest.channels, chunk_output);
    const auto capacity = binding.player->capacity();
    assert(chunk_output <= capacity);
    refill_threshold = capacity - chunk_output;
    const auto bytes = chunk_input * frame_bytes(source);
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
        binding.journal.record(JournalLevel::Error, "player", binding.id, read.ret_code(), "read failed: %s",
                               path.c_str() + file_name_offset(path));
        return read;
    }
    const auto frames = read.value();
    const auto decoded = resampler.needs_fir()
                             ? input.block(frames)
                             : output.block(frames).first_channels(spec.channels);
    decode_pcm({pcm.data(), spec, frames}, decoded);
    if (at_end())
        tail_remaining = resampler.tail_frames();
    return frames;
}

bool PlayerService::Voice::pump() noexcept
{
    const auto channels = file.spec().channels;
    const auto read = read_frames();
    auto frames = read ? read.value() : 0;
    if (frames && resampler.needs_fir())
    {
        const auto converted = output.block(chunk_output).first_channels(channels);
        const auto transfer = resampler.process(input.block(frames), converted);
        assert(transfer.consumed == frames);
        frames = transfer.produced;
    }
    if (frames)
    {
        const auto block = output.block(frames);
        if (channels == 1)
            for (std::size_t ch = 1; ch < block.channels(); ++ch)
                std::copy_n(block.channel(0), frames, block.channel(ch));
        apply_gain(block, gain);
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
        // Start with the same queue reserve used during playback. Short clips can start at EOF.
        const auto queued = slot.available();
        if (queued > refill_threshold || (finished && queued))
        {
            slot.open(high_priority);
            phase = Phase::Playing;
        }
    }
    if (finished)
        phase = Phase::Draining;
}

void PlayerService::Voice::close_stream() noexcept
{
    file.close();
    slot.close();
}

NodeId PlayerService::create_player(GraphService &graph, BandWidth bandwidth, std::size_t channels)
{
    return graph.add_endpoint(std::make_unique<Player>(bandwidth, channels, Player::default_voices, read_batch_period),
                              std::make_unique<PlayerBinding>(*this, graph.journal()));
}

void PlayerService::play(GraphService &graph, NodeId player, const std::string &path, int repeat, bool high_priority,
                         float gain)
{
    if (!valid_play_args(path, gain))
        throw Error(RetCode::EPARAM);
    auto &binding = graph.binding<PlayerBinding>(player);
    if (!binding.online)
        throw Error(RetCode::ESTATE);

    auto &voice = binding.find_free_voice(path);
    throw_if_error(voice.file.open_read(path));
    auto rollback = make_scope_exit([&voice]() noexcept {
        voice.file.close();
        voice.path.clear();
    });
    const auto spec = voice.file.spec();
    if (spec.channels != 1 && spec.channels != binding.player->spec().channels)
        throw Error(RetCode::INVFMT);
    if (!voice.file.frame_count())
        return;

    voice.prepare_stream(spec);
    voice.path = path;
    voice.high_priority = high_priority;
    voice.repeat = repeat;
    voice.gain = gain;
    auto &service = binding.service;
    if (!service.reader_.joinable())
        service.reader_ = std::thread(&PlayerService::read_loop, &service);

    {
        const std::lock_guard<std::mutex> lock(service.reader_mutex_);
        voice.phase = Voice::Phase::Priming;
    }
    rollback.dismiss();
    service.reader_cv_.notify_one();
}

PlayerService::Voice &PlayerService::PlayerBinding::find_free_voice(const std::string &path)
{
    using Phase = Voice::Phase;
    std::unique_lock<std::mutex> lock(service.reader_mutex_);
    Voice *free = nullptr;
    Voice *drained = nullptr;
    for (auto &voice : voices)
    {
        if (voice.phase == Phase::Idle)
        {
            if (!free)
                free = &voice;
            continue;
        }
        const auto ready = voice.phase == Phase::Draining && (service.reading_ == &voice || !voice.slot.available());
        if (voice.path == path)
        {
            if (!ready)
                throw Error(RetCode::BUSY);
            drained = &voice;
            free = nullptr;
            break;
        }
        if (ready && !drained)
            drained = &voice;
    }
    if (free)
        return *free;
    if (!drained)
        throw Error(RetCode::BUSY);

    reclaim_voice(lock, *drained);
    return *drained;
}

void PlayerService::PlayerBinding::reclaim_voice(std::unique_lock<std::mutex> &lock, Voice &voice) noexcept
{
    voice.phase = Voice::Phase::Idle;
    service.reader_cv_.wait(lock, [&] { return service.reading_ != &voice; });
    if (voice.path.empty())
        return;
    voice.path.clear();
    lock.unlock();
    voice.close_stream();
}

void PlayerService::stop_play(GraphService &graph, NodeId player, const std::string &path)
{
    auto &binding = graph.binding<PlayerBinding>(player);
    std::unique_lock<std::mutex> lock(binding.service.reader_mutex_);
    if (path.empty())
    {
        binding.stop_voices(lock);
        return;
    }

    auto &voices = binding.voices;
    const auto found = std::find_if(voices.begin(), voices.end(), [&](const Voice &voice) { return voice.path == path; });
    if (found == voices.end())
        return;

    binding.reclaim_voice(lock, *found);
}

PlayerService::~PlayerService()
{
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
    std::unique_lock<std::mutex> lock(reader_mutex_);
    while (!stopping_)
    {
        auto wait = std::chrono::milliseconds::max();
        for (std::size_t scanned = 0; scanned < players_.size() && !reading_; ++scanned)
        {
            reading_ = players_[next_player_]->next_readable(wait);
            if (++next_player_ == players_.size())
                next_player_ = 0;
        }
        if (!reading_)
        {
            if (wait != std::chrono::milliseconds::max())
                reader_cv_.wait_for(lock, std::max(std::chrono::milliseconds(1), wait));
            else
                reader_cv_.wait(lock);
            continue;
        }

        // Unbind clears the binding and waits for this borrow to end.
        auto &voice = *reading_;
        const auto drained = voice.phase == Phase::Draining;
        lock.unlock();
        bool finished = false;
        if (drained)
            voice.slot.close();
        else
            finished = voice.pump();
        lock.lock();
        const bool cancelled = voice.phase == Phase::Idle;
        if (drained)
        {
            voice.path.clear();
            voice.phase = Phase::Idle;
        }
        else if (!cancelled)
            voice.finish_slice(finished);
        reading_ = nullptr;
        if (cancelled)
            reader_cv_.notify_one();
    }
}
