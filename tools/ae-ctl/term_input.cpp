#include "term_input.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cwchar>
#include <iostream>
#include <new>
#include <thread>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <conio.h>
#include <cstdio>
#include <io.h>
#include <windows.h>
#else
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#endif

namespace aereborn
{

namespace
{

constexpr std::size_t max_history_entries = 200;
std::atomic<bool> watch_interrupted{false};

#ifdef _WIN32
BOOL WINAPI watch_ctrl_handler(DWORD event)
{
    if (event == CTRL_C_EVENT || event == CTRL_BREAK_EVENT)
    {
        watch_interrupted.store(true, std::memory_order_release);
        return TRUE;
    }
    return FALSE;
}
#else
void watch_signal_handler(int) noexcept
{
    watch_interrupted.store(true, std::memory_order_release);
}
#endif

std::size_t prev_utf8_boundary(const std::string &text, std::size_t pos) noexcept
{
    if (pos == 0)
        return 0;
    --pos;
    while (pos > 0 && (static_cast<unsigned char>(text[pos]) & 0xC0) == 0x80)
        --pos;
    return pos;
}

std::size_t next_utf8_boundary(const std::string &text, std::size_t pos) noexcept
{
    if (pos >= text.size())
        return text.size();
    ++pos;
    while (pos < text.size() && (static_cast<unsigned char>(text[pos]) & 0xC0) == 0x80)
        ++pos;
    return pos;
}

std::string longest_common_prefix(const std::vector<std::string> &items)
{
    if (items.empty())
        return {};
    std::string prefix = items.front();
    for (std::size_t i = 1; i < items.size() && !prefix.empty(); ++i)
    {
        std::size_t n = 0;
        const auto limit = std::min(prefix.size(), items[i].size());
        while (n < limit && prefix[n] == items[i][n])
            ++n;
        prefix.resize(n);
    }
    return prefix;
}

void redraw_line(UiWriter &ui, const StyledText &prompt, const std::string &buffer, std::size_t cursor)
{
    ui.raw("\r");
    ui.write_inline(prompt);
    ui.raw(buffer);
    ui.raw("\x1b[K");
    const auto tail_cols = utf8_display_width(buffer.substr(cursor));
    if (tail_cols > 0)
        ui.raw("\x1b[" + std::to_string(tail_cols) + "D");
    ui.flush();
}

enum class KeyKind
{
    None, Eof, Enter, CtrlC, CtrlD, Backspace, Delete, Tab,
    Left, Right, Up, Down, Home, End, CtrlU, CtrlK, CtrlW, Text
};

struct KeyEvent
{
    KeyKind kind = KeyKind::None;
    std::string text;
};

KeyEvent common_key(int ch)
{
    switch (ch)
    {
    case '\r':
    case '\n': return {KeyKind::Enter, {}};
    case 1: return {KeyKind::Home, {}};
    case 3: return {KeyKind::CtrlC, {}};
    case 4: return {KeyKind::CtrlD, {}};
    case 5: return {KeyKind::End, {}};
    case 8:
    case 127: return {KeyKind::Backspace, {}};
    case '\t': return {KeyKind::Tab, {}};
    case 11: return {KeyKind::CtrlK, {}};
    case 21: return {KeyKind::CtrlU, {}};
    case 23: return {KeyKind::CtrlW, {}};
    default:
        if (ch >= 0x20 && ch < 0x7F)
            return {KeyKind::Text, std::string(1, static_cast<char>(ch))};
        return {};
    }
}

#ifndef _WIN32
class TerminalInputMode
{
  public:
    void enable(bool editing) noexcept
    {
        if (::tcgetattr(STDIN_FILENO, &saved_) != 0)
            return;
        auto mode = saved_;
        mode.c_lflag &= static_cast<tcflag_t>(~(ICANON | ECHO));
        mode.c_cc[VMIN] = editing ? 1 : 0;
        mode.c_cc[VTIME] = 0;
        if (editing)
        {
            mode.c_lflag &= static_cast<tcflag_t>(~ISIG);
            mode.c_iflag &= static_cast<tcflag_t>(~(IXON | ICRNL));
        }
        active_ = ::tcsetattr(STDIN_FILENO, TCSANOW, &mode) == 0;
    }

    ~TerminalInputMode()
    {
        if (active_)
            ::tcsetattr(STDIN_FILENO, TCSANOW, &saved_);
    }

    bool active() const noexcept { return active_; }

  private:
    termios saved_{};
    bool active_ = false;
};

bool read_byte(unsigned char &out) noexcept
{
    return ::read(STDIN_FILENO, &out, 1) == 1;
}

// Return false for a lone Escape. Bound each read so incomplete sequences cannot block editing.
bool read_escape_sequence(KeyEvent &event) noexcept
{
    unsigned char byte = 0;
    auto read_next = [&](int timeout) {
        struct pollfd pfd{STDIN_FILENO, POLLIN, 0};
        return ::poll(&pfd, 1, timeout) > 0 && (pfd.revents & POLLIN) && read_byte(byte);
    };
    if (!read_next(25))
        return false;
    if (byte != '[' && byte != 'O')
        return true;

    unsigned char first = 0;
    for (int i = 0; i < 16 && read_next(5); ++i)
    {
        if (byte >= 0x40 && byte <= 0x7E)
        {
            switch (byte)
            {
            case 'A': event.kind = KeyKind::Up; break;
            case 'B': event.kind = KeyKind::Down; break;
            case 'C': event.kind = KeyKind::Right; break;
            case 'D': event.kind = KeyKind::Left; break;
            case 'H': event.kind = KeyKind::Home; break;
            case 'F': event.kind = KeyKind::End; break;
            case '~':
                if (i != 1) break;
                if (first == '1' || first == '7') event.kind = KeyKind::Home;
                if (first == '3') event.kind = KeyKind::Delete;
                if (first == '4' || first == '8') event.kind = KeyKind::End;
                break;
            }
            break;
        }
        if (!i)
            first = byte;
    }
    return true;
}

KeyEvent read_tty_key()
{
    unsigned char ch = 0;
    if (!read_byte(ch))
        return {KeyKind::Eof, {}};
    auto event = common_key(ch);
    if (event.kind != KeyKind::None)
        return event;
    if (ch == 27)
    {
        read_escape_sequence(event);
        return event;
    }
    if (ch >= 0xC0)
    {
        const auto expected = utf8_sequence_length(ch);
        std::string utf8(1, static_cast<char>(ch));
        for (std::size_t i = 1; i < expected; ++i)
        {
            unsigned char next = 0;
            if (!read_byte(next))
                break;
            utf8.push_back(static_cast<char>(next));
        }
        return {KeyKind::Text, std::move(utf8)};
    }
    return {KeyKind::None, {}};
}
#else
bool enable_win_vt(DWORD target) noexcept
{
    const auto handle = ::GetStdHandle(target);
    DWORD flags = 0;
    if (!::GetConsoleMode(handle, &flags))
        return false;
    return ::SetConsoleMode(handle, flags | ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0;
}

KeyEvent read_tty_key()
{
    const wint_t ch = ::_getwch();
    if (ch == WEOF)
        return {KeyKind::Eof, {}};
    if (ch == 0 || ch == 0xE0)
    {
        const wint_t ext = ::_getwch();
        if (ext == 72) return {KeyKind::Up, {}};
        if (ext == 80) return {KeyKind::Down, {}};
        if (ext == 75) return {KeyKind::Left, {}};
        if (ext == 77) return {KeyKind::Right, {}};
        if (ext == 71) return {KeyKind::Home, {}};
        if (ext == 79) return {KeyKind::End, {}};
        if (ext == 83) return {KeyKind::Delete, {}};
        return {KeyKind::None, {}};
    }
    if (ch < 0x80)
        return common_key(static_cast<int>(ch));
    wchar_t units[2]{static_cast<wchar_t>(ch)};
    int count = 1;
    if (ch >= 0xD800 && ch <= 0xDBFF)
        units[count++] = static_cast<wchar_t>(::_getwch());
    char utf8[4];
    const int bytes = ::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, units, count,
                                            utf8, sizeof(utf8), nullptr, nullptr);
    if (!bytes)
        return {};
    return {KeyKind::Text, std::string(utf8, bytes)};
}
#endif

} // namespace

#ifdef _WIN32
void configure_rich_console() noexcept
{
    enable_win_vt(STD_OUTPUT_HANDLE);
    enable_win_vt(STD_ERROR_HANDLE);
    ::SetConsoleOutputCP(CP_UTF8);
}
#endif

bool stdin_is_tty() noexcept
{
#ifdef _WIN32
    const auto fd = ::_fileno(stdin);
    return fd >= 0 && ::_isatty(fd) != 0;
#else
    return ::isatty(STDIN_FILENO) != 0;
#endif
}

bool stdout_is_tty() noexcept
{
#ifdef _WIN32
    const auto fd = ::_fileno(stdout);
    return fd >= 0 && ::_isatty(fd) != 0;
#else
    return ::isatty(STDOUT_FILENO) != 0;
#endif
}

TerminalSize terminal_size() noexcept
{
    if (!stdout_is_tty())
        return {};
#ifdef _WIN32
    CONSOLE_SCREEN_BUFFER_INFO info{};
    if (::GetConsoleScreenBufferInfo(::GetStdHandle(STD_OUTPUT_HANDLE), &info))
    {
        const auto width = info.srWindow.Right - info.srWindow.Left + 1;
        const auto height = info.srWindow.Bottom - info.srWindow.Top + 1;
        return {width > 0 ? static_cast<std::size_t>(width) : 0,
                height > 0 ? static_cast<std::size_t>(height) : 0};
    }
#else
    struct winsize ws{};
    if (::ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0)
        return {ws.ws_col, ws.ws_row};
#endif
    return {};
}

struct WatchSession::Impl
{
    bool tty = false;
#ifdef _WIN32
    bool handler_installed = false;
#else
    TerminalInputMode input_mode;
    void (*prev_sigint)(int) = SIG_DFL;
#endif
};

WatchSession::WatchSession() noexcept : impl_(new (std::nothrow) Impl())
{
    watch_interrupted.store(false, std::memory_order_release);
    if (!impl_)
        return;
    impl_->tty = stdin_is_tty();
#ifdef _WIN32
    impl_->handler_installed = ::SetConsoleCtrlHandler(watch_ctrl_handler, TRUE) != 0;
#else
    impl_->prev_sigint = std::signal(SIGINT, watch_signal_handler);
    if (impl_->tty)
        impl_->input_mode.enable(false);
#endif
}

WatchSession::~WatchSession() noexcept
{
    if (!impl_)
        return;
#ifdef _WIN32
    if (impl_->handler_installed)
        ::SetConsoleCtrlHandler(watch_ctrl_handler, FALSE);
#else
    if (impl_->prev_sigint != SIG_ERR)
        std::signal(SIGINT, impl_->prev_sigint);
#endif
    delete impl_;
}

static WatchAction watch_key(int ch) noexcept
{
    if (ch == 'q' || ch == 'Q' || ch == 27 || ch == 3 || ch == 4)
        return WatchAction::Stop;
    if (ch == ' ' || ch == 'p' || ch == 'P')
        return WatchAction::TogglePause;
    return WatchAction::Continue;
}

WatchAction WatchSession::wait(int interval_ms, std::istream &input) noexcept
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(interval_ms);
    const bool tty = impl_ && impl_->tty;
    for (;;)
    {
        if (watch_interrupted.load(std::memory_order_acquire))
            return WatchAction::Stop;
        if (!tty && (input.eof() || (input.rdbuf() && input.rdbuf()->in_avail() > 0)))
            return WatchAction::Stop;

        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline)
            return WatchAction::Continue;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        const int slice = static_cast<int>(remaining > 50 ? 50 : remaining);

#ifdef _WIN32
        if (tty)
        {
            const auto handle = ::GetStdHandle(STD_INPUT_HANDLE);
            if (::WaitForSingleObject(handle, static_cast<DWORD>(slice)) == WAIT_OBJECT_0)
            {
                while (::_kbhit())
                {
                    const int ch = ::_getch();
                    if (ch == 0 || ch == 0xE0)
                    {
                        if (::_kbhit())
                            ::_getch();
                        continue;
                    }
                    const auto action = watch_key(ch);
                    if (action != WatchAction::Continue)
                        return action;
                }
            }
        }
        else
            std::this_thread::sleep_for(std::chrono::milliseconds(slice));
#else
        struct pollfd pfd{};
        pfd.fd = STDIN_FILENO;
        pfd.events = POLLIN;
        const int ready = ::poll(&pfd, 1, slice);
        if (ready < 0)
        {
            if (watch_interrupted.load(std::memory_order_acquire))
                return WatchAction::Stop;
            continue;
        }
        if (ready > 0)
        {
            if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL))
                return WatchAction::Stop;
            if (!tty)
                return WatchAction::Stop;
            if (pfd.revents & POLLIN)
            {
                unsigned char ch = 0;
                const auto got = ::read(STDIN_FILENO, &ch, 1);
                if (got <= 0)
                    return WatchAction::Stop;
                if (ch == 27)
                {
                    KeyEvent ignored;
                    if (read_escape_sequence(ignored))
                        continue;
                    return WatchAction::Stop;
                }
                const auto action = watch_key(ch);
                if (action != WatchAction::Continue)
                    return action;
            }
        }
#endif
    }
}

LineEditor::LineEditor(Completer completer) : completer_(std::move(completer)) {}

void LineEditor::add_history(const std::string &line)
{
    if (line.find_first_not_of(" \t\r\n") == std::string::npos)
        return;
    if (!history_.empty() && history_.back() == line)
        return;
    if (history_.size() >= max_history_entries)
        history_.erase(history_.begin());
    history_.push_back(line);
}

bool LineEditor::read_line(UiWriter &ui, const StyledText &prompt, std::string &line)
{
    const bool interactive = stdin_is_tty() && stdout_is_tty();
#ifdef _WIN32
    const bool editing = interactive && enable_win_vt(STD_OUTPUT_HANDLE);
#else
    TerminalInputMode input_mode;
    if (interactive)
        input_mode.enable(true);
    const bool editing = input_mode.active();
#endif

    ui.write_inline(prompt);
    ui.flush();
    if (!editing)
        return static_cast<bool>(std::getline(std::cin, line));

    std::string buffer;
    std::string draft;
    std::size_t cursor = 0;
    std::size_t history_index = history_.size();

    for (;;)
    {
        const auto event = read_tty_key();
        switch (event.kind)
        {
        case KeyKind::Eof:
            ui.raw("\n");
            ui.flush();
            return false;
        case KeyKind::Enter:
            ui.raw("\n");
            ui.flush();
            line = buffer;
            add_history(line);
            return true;
        case KeyKind::CtrlC:
            ui.raw("^C\n");
            ui.flush();
            line.clear();
            return true;
        case KeyKind::CtrlD:
        case KeyKind::Delete:
            if (event.kind == KeyKind::CtrlD && buffer.empty())
            {
                ui.raw("\n");
                ui.flush();
                return false;
            }
            if (cursor < buffer.size())
            {
                const auto next = next_utf8_boundary(buffer, cursor);
                buffer.erase(cursor, next - cursor);
                redraw_line(ui, prompt, buffer, cursor);
            }
            break;
        case KeyKind::Backspace:
            if (cursor > 0)
            {
                const auto prev = prev_utf8_boundary(buffer, cursor);
                buffer.erase(prev, cursor - prev);
                cursor = prev;
                redraw_line(ui, prompt, buffer, cursor);
            }
            break;
        case KeyKind::Left:
            if (cursor > 0)
            {
                cursor = prev_utf8_boundary(buffer, cursor);
                redraw_line(ui, prompt, buffer, cursor);
            }
            break;
        case KeyKind::Right:
            if (cursor < buffer.size())
            {
                cursor = next_utf8_boundary(buffer, cursor);
                redraw_line(ui, prompt, buffer, cursor);
            }
            break;
        case KeyKind::Home:
            if (cursor != 0)
            {
                cursor = 0;
                redraw_line(ui, prompt, buffer, cursor);
            }
            break;
        case KeyKind::End:
            if (cursor != buffer.size())
            {
                cursor = buffer.size();
                redraw_line(ui, prompt, buffer, cursor);
            }
            break;
        case KeyKind::CtrlU:
            if (cursor > 0)
            {
                buffer.erase(0, cursor);
                cursor = 0;
                redraw_line(ui, prompt, buffer, cursor);
            }
            break;
        case KeyKind::CtrlK:
            if (cursor < buffer.size())
            {
                buffer.erase(cursor);
                redraw_line(ui, prompt, buffer, cursor);
            }
            break;
        case KeyKind::CtrlW:
            if (cursor > 0)
            {
                std::size_t cut = cursor;
                while (cut > 0 && buffer[cut - 1] == ' ')
                    --cut;
                while (cut > 0 && buffer[cut - 1] != ' ')
                    --cut;
                buffer.erase(cut, cursor - cut);
                cursor = cut;
                redraw_line(ui, prompt, buffer, cursor);
            }
            break;
        case KeyKind::Up:
            if (history_index > 0)
            {
                if (history_index == history_.size())
                    draft = buffer;
                --history_index;
                buffer = history_[history_index];
                cursor = buffer.size();
                redraw_line(ui, prompt, buffer, cursor);
            }
            break;
        case KeyKind::Down:
            if (history_index < history_.size())
            {
                ++history_index;
                buffer = history_index == history_.size() ? draft : history_[history_index];
                cursor = buffer.size();
                redraw_line(ui, prompt, buffer, cursor);
            }
            break;
        case KeyKind::Tab:
            if (completer_)
            {
                const auto result = completer_(buffer.substr(0, cursor));
                if (result.candidates.size() == 1)
                {
                    const auto &match = result.candidates.front();
                    const std::string suffix = (cursor == buffer.size()) ? " " : "";
                    buffer.replace(result.replace_from, cursor - result.replace_from, match + suffix);
                    cursor = result.replace_from + match.size() + suffix.size();
                    redraw_line(ui, prompt, buffer, cursor);
                }
                else if (result.candidates.size() > 1)
                {
                    const auto lcp = longest_common_prefix(result.candidates);
                    const auto current_len = cursor - result.replace_from;
                    if (lcp.size() > current_len)
                    {
                        buffer.replace(result.replace_from, current_len, lcp);
                        cursor = result.replace_from + lcp.size();
                        redraw_line(ui, prompt, buffer, cursor);
                    }
                    else
                    {
                        ui.raw("\n");
                        std::string choices;
                        for (const auto &candidate : result.candidates)
                        {
                            if (!choices.empty())
                                choices += "  ";
                            choices += candidate;
                        }
                        ui.wrapped(StyledText(choices, Style::Dim), 0);
                        redraw_line(ui, prompt, buffer, cursor);
                    }
                }
            }
            break;
        case KeyKind::Text:
            buffer.insert(cursor, event.text);
            cursor += event.text.size();
            redraw_line(ui, prompt, buffer, cursor);
            break;
        case KeyKind::None:
            break;
        }
    }
}

} // namespace aereborn
