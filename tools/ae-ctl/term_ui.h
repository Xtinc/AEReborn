#ifndef AEREBORN_AE_CTL_TERM_UI_H
#define AEREBORN_AE_CTL_TERM_UI_H

#include "core/audio_primitives.h"
#include <cstddef>
#include <initializer_list>
#include <iosfwd>
#include <string>
#include <vector>

namespace aereborn
{

enum class UiMode { Plain, Rich };
enum class Style { Plain, Bold, Header, Dim, Accent, Ok, Warn, Error };
constexpr std::size_t terminal_width = 105;

struct TerminalSize
{
    std::size_t columns = 0;
    std::size_t rows = 0;
};

struct Glyphs
{
    const char *rule;
    const char *bar_open;
    const char *bar_close;
    const char *bar_fill;
    const char *bar_empty;
    const char *bar_hold;
};

/// @brief Configure whether terminal_text preserves valid printable UTF-8 by default.
void set_terminal_utf8(bool enabled) noexcept;

/// @brief Display untrusted snapshot fields and command arguments without emitting control bytes.
std::string terminal_text(const std::string &text);

/// @brief Return the terminal display column width of a UTF-8 string.
std::size_t utf8_display_width(const std::string &text) noexcept;

/// @brief Truncate a UTF-8 string in the middle to fit max_columns without splitting code points.
std::string utf8_truncate_middle(const std::string &value, std::size_t max_columns);

class StyledText
{
  public:
    StyledText() = default;
    StyledText(const char *text);
    StyledText(std::string text, Style style = Style::Plain);

    StyledText &add(const StyledText &text);
    StyledText &repeat(const char *glyph, std::size_t count, Style style);
    StyledText &operator+=(const StyledText &text) { return add(text); }
    bool empty() const { return spans_.empty(); }
    std::size_t width() const { return width_; }

  private:
    friend class UiWriter;
    friend class Table;
    struct Span
    {
        std::string text;
        Style style;
        std::size_t width;
    };

    StyledText &add(std::string text, Style style, std::size_t width);
    // One byte per display column: ASCII bytes stay literal, non-ASCII cells use '*',
    // and the trailing cell of a 2-column wide character uses '\x01'.
    std::string columns() const;
    void append_slice(const StyledText &source, std::size_t first, std::size_t last);
    void trim_right();
    std::vector<Span> spans_;
    std::size_t width_ = 0;
};

inline StyledText operator+(StyledText left, const StyledText &right)
{
    left += right;
    return left;
}

class UiWriter
{
  public:
    explicit UiWriter(std::ostream &out, UiMode mode = UiMode::Plain, std::size_t width = 0);

    UiMode mode() const noexcept { return mode_; }
    std::size_t width() const noexcept { return width_; }
    TerminalSize refresh_width() noexcept;
    const Glyphs &glyphs() const;
    void begin_page() { has_content_ = line_open_ = false; line_count_ = 0; }
    bool has_content() const { return has_content_; }
    std::size_t line_count() const noexcept { return line_count_; }
    void section(const std::string &title, const std::string &meta = {});
    void line(const StyledText &text);
    void blank();
    void rule(std::size_t width = 0);
    void wrapped(const StyledText &text, std::size_t continuation = 6, std::size_t width = 0);
    void write_inline(const StyledText &text);
    void raw(const std::string &bytes);
    void flush();
    void clear();

  private:
    void newline();
    std::ostream &out_;
    UiMode mode_;
    std::size_t fixed_width_ = 0;
    std::size_t width_ = terminal_width;
    bool has_content_ = false;
    bool line_open_ = false;
    std::size_t line_count_ = 0;
};

class Table
{
  public:
    enum Column { Text, Numeric, Fixed, WrapFirst };

    struct ColumnSpec
    {
        ColumnSpec(const char *heading, Column layout = Text, std::size_t min_width = 0)
            : heading(heading), layout(layout), min_width(min_width) {}
        const char *heading; // nullptr omits this column from the table layout.
        Column layout;
        std::size_t min_width;
    };

    using Row = std::vector<StyledText>;
    Table(std::initializer_list<ColumnSpec> columns);
    Table(std::initializer_list<Column> layout) : layout_(layout), min_widths_(layout.size(), 0) {}
    explicit Table(std::size_t columns) : layout_(columns, Text), min_widths_(columns, 0) {}

    void set_header(Row headings);
    void right_align(std::size_t index) { layout_[index] = Numeric; }
    Row make_row() const;
    void add_row(Row row);
    std::size_t size() const { return rows_.size(); }
    void render(UiWriter &ui, std::size_t indent = 0, bool limit_width = true,
                const std::string &empty_label = {}) const;

  private:
    std::vector<std::size_t> compute_widths(std::size_t indent, bool limit_width, std::size_t max_width) const;
    void render_row(UiWriter &ui, const Row &row, const std::vector<std::size_t> &widths,
                    std::vector<std::size_t> &starts, std::size_t indent) const;

    std::vector<Column> layout_;
    std::vector<std::size_t> min_widths_;
    Row header_;
    std::vector<Row> rows_;
};

/// @brief Flicker-free alternate-screen presenter with line-level diff and DEC Mode 2026 sync output.
class WatchScreen
{
  public:
    explicit WatchScreen(std::ostream &out) noexcept;
    ~WatchScreen() noexcept;

    WatchScreen(const WatchScreen &) = delete;
    WatchScreen &operator=(const WatchScreen &) = delete;

    bool resized(TerminalSize size) const noexcept
    {
        return size.columns != size_.columns || size.rows != size_.rows;
    }
    void present(const std::string &frame, TerminalSize size);
    void leave() noexcept;

  private:
    std::ostream &out_;
    bool active_ = false;
    TerminalSize size_;
    std::vector<std::string> prev_lines_;
};

} // namespace aereborn

#endif // AEREBORN_AE_CTL_TERM_UI_H
