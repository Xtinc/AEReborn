#ifndef AEREBORN_AE_CTL_TERM_INPUT_H
#define AEREBORN_AE_CTL_TERM_INPUT_H

#include "term_ui.h"
#include <cstddef>
#include <functional>
#include <iosfwd>
#include <string>
#include <vector>

namespace aereborn
{

#ifdef _WIN32
void configure_rich_console() noexcept;
#endif

/// @brief Return whether standard input is connected to an interactive terminal.
bool stdin_is_tty() noexcept;

/// @brief Return whether standard output is connected to an interactive terminal.
bool stdout_is_tty() noexcept;

/// @brief Query both terminal dimensions, with zero for unavailable values.
TerminalSize terminal_size() noexcept;

/// @brief Outcome of waiting between watch frames.
enum class WatchAction { Continue, TogglePause, Stop };

/// @brief Scoped terminal and Ctrl-C guard for live watch polling.
class WatchSession
{
  public:
    WatchSession() noexcept;
    ~WatchSession() noexcept;

    WatchSession(const WatchSession &) = delete;
    WatchSession &operator=(const WatchSession &) = delete;

    /// @brief Wait up to interval_ms for a control key, Ctrl-C, or queued piped input.
    WatchAction wait(int interval_ms, std::istream &input) noexcept;

  private:
    struct Impl;
    Impl *impl_ = nullptr;
};

/// @brief Interactive single-line editor with history and tab completion when connected to a TTY.
class LineEditor
{
  public:
    struct Completion
    {
        std::size_t replace_from = 0;
        std::vector<std::string> candidates;
    };

    using Completer = std::function<Completion(const std::string &prefix)>;

    explicit LineEditor(Completer completer = {});

    /// @brief Display prompt and read one line. Falls back to std::getline when not connected to a TTY.
    /// @return False on EOF (or Ctrl-D on an empty line).
    bool read_line(UiWriter &ui, const StyledText &prompt, std::string &line);

    /// @brief Record a non-empty command line in history.
    void add_history(const std::string &line);

  private:
    Completer completer_;
    std::vector<std::string> history_;
};

} // namespace aereborn

#endif // AEREBORN_AE_CTL_TERM_INPUT_H
