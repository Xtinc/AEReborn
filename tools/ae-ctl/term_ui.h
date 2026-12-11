#ifndef AEREBORN_AE_CTL_TERM_UI_H
#define AEREBORN_AE_CTL_TERM_UI_H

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

struct Glyphs
{
    const char *rule;
    const char *bar_open;
    const char *bar_close;
    const char *bar_fill;
    const char *bar_empty;
};

// Display untrusted snapshot fields and command arguments without emitting control bytes.
std::string terminal_text(const std::string &text);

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
    // One byte per display column for finding ASCII separators. Explicit glyphs stay intact.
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
    explicit UiWriter(std::ostream &out, UiMode mode = UiMode::Plain) : out_(out), mode_(mode) {}

    const Glyphs &glyphs() const;
    void begin_page() { has_content_ = line_open_ = false; }
    bool has_content() const { return has_content_; }
    void section(const std::string &title, const std::string &meta = {});
    void line(const StyledText &text);
    void blank();
    void rule(std::size_t width = 72);
    void wrapped(const StyledText &text, std::size_t continuation = 6, std::size_t width = terminal_width);
    void write_inline(const StyledText &text);
    void raw(const std::string &bytes);
    void flush();
    void clear();

  private:
    void newline();
    std::ostream &out_;
    UiMode mode_;
    bool has_content_ = false;
    bool line_open_ = false;
};

class Table
{
  public:
    enum Column { Text, Numeric, Fixed, WrapFirst };

    struct ColumnSpec
    {
        ColumnSpec(const char *heading, Column layout = Text) : heading(heading), layout(layout) {}
        const char *heading;
        Column layout;
    };

    using Row = std::vector<StyledText>;
    Table(std::initializer_list<ColumnSpec> columns);
    Table(std::initializer_list<Column> layout) : layout_(layout) {}
    explicit Table(std::size_t columns) : layout_(columns, Text) {}

    void set_header(Row headings);
    void right_align(std::size_t index) { layout_[index] = Numeric; }
    void add_row(Row row);
    std::size_t size() const { return rows_.size(); }
    void render(UiWriter &ui, std::size_t indent = 0, bool limit_width = true,
                const std::string &empty_label = {}) const;

  private:
    std::vector<std::size_t> compute_widths(std::size_t indent, bool limit_width) const;
    void render_row(UiWriter &ui, const Row &row, const std::vector<std::size_t> &widths,
                    std::vector<std::size_t> &starts, std::size_t indent) const;

    std::vector<Column> layout_;
    Row header_;
    std::vector<Row> rows_;
};

} // namespace aereborn

#endif // AEREBORN_AE_CTL_TERM_UI_H
