#ifndef AEREBORN_DIAG_DIAG_JOURNAL_H
#define AEREBORN_DIAG_DIAG_JOURNAL_H

#include "core/graph_node.h"
#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <mutex>

namespace aereborn
{

enum class JournalLevel { Info, Warn, Error };

// Shared by control and background workers only. Never call from the render thread.
class DiagJournal
{
    using Clock = std::chrono::steady_clock;
    struct Entry
    {
        std::uint64_t seq;
        std::int64_t uptime_ms;
        std::uint64_t node;
        RetCode::Code code;
        JournalLevel level;
        char module[12];
        char detail[128];
    };

  public:
    static constexpr std::size_t capacity = 256;

    void record(JournalLevel level, const char *module, NodeId node, RetCode code, const char *format, ...) noexcept
    {
        Entry entry{};
        entry.level = level;
        entry.node = node.node();
        entry.code = code.code();
        std::snprintf(entry.module, sizeof(entry.module), "%s", module);
        va_list args;
        va_start(args, format);
        std::vsnprintf(entry.detail, sizeof(entry.detail), format, args);
        va_end(args);

        const std::lock_guard<std::mutex> lock(mutex_);
        entry.uptime_ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started_).count();
        entry.seq = next_++;
        auto &slot = ring_[(entry.seq - 1) % capacity];
        if (count_ == capacity)
        {
            ++dropped_;
            errors_ -= slot.level == JournalLevel::Error;
        }
        else
            ++count_;
        slot = entry;
        errors_ += level == JournalLevel::Error;
    }

    void clear() noexcept
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        count_ = errors_ = dropped_ = 0;
    }

    struct Summary { std::uint64_t seq, errors; };
    Summary summary() const noexcept
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        return {next_ - 1, errors_};
    }

    void dump_json(DiagWriter &out, std::uint64_t since) const
    {
        // Release writers before formatting or calling any virtual methods.
        std::array<Entry, capacity> copy;
        std::size_t size = 0;
        std::uint64_t next, dropped;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            next = next_;
            dropped = dropped_;
            // Clamp before adding one so even UINT64_MAX is a valid cursor.
            const auto first = since >= next ? next : std::max(next - count_, since + 1);
            for (auto seq = first; seq < next; ++seq)
                copy[size++] = ring_[(seq - 1) % capacity];
        }
        out.begin_object();
        out.field_uint("capacity", capacity);
        out.field_uint("next_seq", next);
        out.field_uint("dropped", dropped);
        out.begin_array("entries");
        for (std::size_t i = 0; i < size; ++i)
        {
            const auto &e = copy[i];
            out.begin_object();
            out.field_uint("seq", e.seq);
            out.field_int("uptime_ms", e.uptime_ms);
            out.field_string("level", e.level == JournalLevel::Info ? "info" :
                                      e.level == JournalLevel::Warn ? "warn" : "error");
            out.field_string("module", e.module);
            out.field_uint("node", e.node);
            out.field_string("code", ret_code_name(e.code));
            // Device names and file paths may contain invalid or truncated UTF-8.
            std::string detail(e.detail);
            for (std::size_t pos = 0; pos < detail.size();)
            {
                std::uint32_t cp;
                std::size_t length;
                if (decode_utf8(detail, pos, cp, length))
                    pos += length;
                else
                    detail[pos++] = '?';
            }
            out.field_string("detail", detail.c_str());
            out.end_object();
        }
        out.end_array();
        out.end_object();
    }

  private:
    const Clock::time_point started_ = Clock::now();
    mutable std::mutex mutex_;
    std::array<Entry, capacity> ring_{};
    std::uint64_t next_ = 1, count_ = 0, errors_ = 0, dropped_ = 0;
};

} // namespace aereborn

#endif
