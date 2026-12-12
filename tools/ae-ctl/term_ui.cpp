#include "term_ui.h"
#include "term_input.h"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <ostream>
#include <utility>

namespace aereborn
{

namespace
{

constexpr char wide_continuation = '\x01';
bool g_terminal_utf8 = false;

bool decode_utf8(const std::string &text, std::size_t pos, std::uint32_t &cp, std::size_t &len) noexcept
{
    if (pos >= text.size())
        return false;
    const auto lead = static_cast<unsigned char>(text[pos]);
    const auto length = utf8_sequence_length(lead);
    if (length == 0 || length > text.size() - pos)
        return false;
    if (length == 1)
    {
        cp = lead;
        len = length;
        return true;
    }

    auto value = static_cast<std::uint32_t>(lead & (0x7F >> length));
    for (std::size_t i = 1; i < length; ++i)
    {
        const auto byte = static_cast<unsigned char>(text[pos + i]);
        if ((byte & 0xC0) != 0x80)
            return false;
        value = (value << 6) | (byte & 0x3F);
    }
    constexpr std::uint32_t minimum[] = {0, 0, 0x80, 0x800, 0x10000};
    if (value < minimum[length] || (value >= 0xD800 && value <= 0xDFFF) || value > 0x10FFFF)
        return false;

    cp = value;
    len = length;
    return true;
}

bool is_unsafe_codepoint(std::uint32_t cp) noexcept
{
    if (cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp <= 0x9F))
        return true;
    if ((cp >= 0x202A && cp <= 0x202E) || (cp >= 0x2066 && cp <= 0x2069))
        return true;
    return false;
}

std::size_t codepoint_width(std::uint32_t cp) noexcept
{
    if (cp == 0 || (cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x1AB0 && cp <= 0x1AFF) ||
        (cp >= 0x1DC0 && cp <= 0x1DFF) || (cp >= 0x200B && cp <= 0x200F) ||
        (cp >= 0x20D0 && cp <= 0x20FF) || (cp >= 0xFE20 && cp <= 0xFE2F) || cp == 0xFEFF)
        return 0;
    if ((cp >= 0x1100 && cp <= 0x115F) || cp == 0x2329 || cp == 0x232A ||
        (cp >= 0x2E80 && cp <= 0x303E) || (cp >= 0x3040 && cp <= 0xA4CF) ||
        (cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0xFE10 && cp <= 0xFE19) || (cp >= 0xFE30 && cp <= 0xFE6F) ||
        (cp >= 0xFF00 && cp <= 0xFF60) || (cp >= 0xFFE0 && cp <= 0xFFE6) ||
        (cp >= 0x1F300 && cp <= 0x1FAFF) || (cp >= 0x20000 && cp <= 0x3FFFD))
        return 2;
    return 1;
}

void append_hex_byte(std::string &out, unsigned char ch)
{
    constexpr char hex[] = "0123456789ABCDEF";
    out += "\\x";
    out += hex[ch >> 4];
    out += hex[ch & 0x0F];
}

std::size_t adjust_wide_boundary(const std::string &cols, std::size_t start, std::size_t end) noexcept
{
    if (end < cols.size() && cols[end] == wide_continuation)
    {
        if (end > start + 1)
            return end - 1;
        // A single wide character cannot fit in 1 column; advance past it to guarantee progress.
        return end + 1;
    }
    return end;
}

} // namespace

void set_terminal_utf8(bool enabled) noexcept
{
    g_terminal_utf8 = enabled;
}

std::string terminal_text(const std::string &text)
{
    std::string result;
    result.reserve(text.size());
    for (std::size_t pos = 0; pos < text.size();)
    {
        const auto ch = static_cast<unsigned char>(text[pos]);
        std::uint32_t cp = 0;
        std::size_t len = 0;
        if (ch >= 0x20 && ch <= 0x7E)
        {
            result += static_cast<char>(ch);
            ++pos;
        }
        else if (g_terminal_utf8 && ch >= 0x80 && decode_utf8(text, pos, cp, len) && !is_unsafe_codepoint(cp))
        {
            result.append(text, pos, len);
            pos += len;
        }
        else
        {
            append_hex_byte(result, ch);
            ++pos;
        }
    }
    return result;
}

std::size_t utf8_display_width(const std::string &text) noexcept
{
    std::size_t width = 0;
    for (std::size_t pos = 0; pos < text.size();)
    {
        std::uint32_t cp = 0;
        std::size_t len = 0;
        if (decode_utf8(text, pos, cp, len))
        {
            width += codepoint_width(cp);
            pos += len;
        }
        else
        {
            ++width;
            ++pos;
        }
    }
    return width;
}

std::string utf8_truncate_middle(const std::string &value, std::size_t max_columns)
{
    if (utf8_display_width(value) <= max_columns || max_columns < 4)
        return value;

    struct Unit
    {
        std::size_t offset;
        std::size_t width;
        bool is_dot;
    };
    std::vector<Unit> units;
    units.reserve(value.size());
    for (std::size_t pos = 0; pos < value.size();)
    {
        std::uint32_t cp = 0;
        std::size_t len = 0;
        if (decode_utf8(value, pos, cp, len))
        {
            units.push_back({pos, codepoint_width(cp), cp == '.'});
            pos += len;
        }
        else
        {
            units.push_back({pos, 1, false});
            ++pos;
        }
    }

    const std::size_t left_budget = (max_columns - 3) / 2;
    std::size_t left_end = 0;
    std::size_t left_cols = 0;
    while (left_end < units.size() && left_cols + units[left_end].width <= left_budget)
    {
        left_cols += units[left_end].width;
        ++left_end;
    }
    while (left_end > 0 && units[left_end - 1].is_dot)
    {
        left_cols -= units[left_end - 1].width;
        --left_end;
    }

    const std::size_t right_budget = max_columns - 3 - left_cols;
    std::size_t right_start = units.size();
    std::size_t right_cols = 0;
    while (right_start > left_end && right_cols + units[right_start - 1].width <= right_budget)
    {
        --right_start;
        right_cols += units[right_start].width;
    }
    while (right_start < units.size() && units[right_start].is_dot)
        ++right_start;

    const std::size_t left_bytes = left_end < units.size() ? units[left_end].offset : value.size();
    const std::size_t right_bytes = right_start < units.size() ? units[right_start].offset : value.size();
    return value.substr(0, left_bytes) + "..." + value.substr(right_bytes);
}

StyledText::StyledText(const char *text) : StyledText(std::string(text)) {}

StyledText::StyledText(std::string text, Style style)
{
    const auto width = utf8_display_width(text);
    add(std::move(text), style, width);
}

StyledText &StyledText::add(std::string text, Style style, std::size_t width)
{
    if (!text.empty())
    {
        spans_.push_back({std::move(text), style, width});
        width_ += width;
    }
    return *this;
}

StyledText &StyledText::add(const StyledText &text)
{
    if (this == &text)
        return add(StyledText(text));
    spans_.insert(spans_.end(), text.spans_.begin(), text.spans_.end());
    width_ += text.width_;
    return *this;
}

StyledText &StyledText::repeat(const char *glyph, std::size_t count, Style style)
{
    if (!count || !*glyph)
        return *this;
    const std::string unit(glyph);
    const std::size_t unit_width = std::max<std::size_t>(1, utf8_display_width(unit));
    if (unit.size() == 1)
        return add(std::string(count, unit[0]), style, count * unit_width);
    std::string text;
    text.reserve(count * unit.size());
    for (std::size_t i = 0; i < count; ++i)
        text += unit;
    return add(std::move(text), style, count * unit_width);
}

std::string StyledText::columns() const
{
    std::string result;
    result.reserve(width_);
    for (const auto &span : spans_)
    {
        if (span.text.size() == span.width)
        {
            result += span.text;
            continue;
        }
        for (std::size_t pos = 0; pos < span.text.size();)
        {
            std::uint32_t cp = 0;
            std::size_t len = 0;
            if (decode_utf8(span.text, pos, cp, len))
            {
                const auto w = codepoint_width(cp);
                if (w == 1)
                    result += (cp >= 0x20 && cp <= 0x7E) ? static_cast<char>(cp) : '*';
                else if (w == 2)
                {
                    result += '*';
                    result += wide_continuation;
                }
                pos += len;
            }
            else
            {
                result += '*';
                ++pos;
            }
        }
    }
    return result;
}

void StyledText::append_slice(const StyledText &source, std::size_t first, std::size_t last)
{
    std::size_t start = 0;
    for (const auto &span : source.spans_)
    {
        if (start >= last)
            break;
        const auto end = start + span.width;
        if (end > first)
        {
            if (span.text.size() == span.width)
            {
                const auto from = std::max(first, start);
                const auto size = std::min(last, end) - from;
                add(span.text.substr(from - start, size), span.style, size);
            }
            else
            {
                std::string chunk;
                std::size_t chunk_width = 0;
                std::size_t col = start;
                for (std::size_t pos = 0; pos < span.text.size();)
                {
                    std::uint32_t cp = 0;
                    std::size_t len = 0;
                    std::size_t w = 1;
                    if (decode_utf8(span.text, pos, cp, len))
                        w = codepoint_width(cp);
                    else
                        len = 1;
                    const std::size_t next_col = col + w;
                    if (w == 0)
                    {
                        if (!chunk.empty())
                            chunk.append(span.text, pos, len);
                    }
                    else if (col >= first && next_col <= last)
                    {
                        chunk.append(span.text, pos, len);
                        chunk_width += w;
                    }
                    col = next_col;
                    pos += len;
                    if (col >= last)
                        break;
                }
                if (!chunk.empty())
                    add(std::move(chunk), span.style, chunk_width);
            }
        }
        start = end;
    }
}

void StyledText::trim_right()
{
    while (!spans_.empty())
    {
        auto &span = spans_.back();
        std::size_t spaces = 0;
        while (spaces < span.text.size() && span.text[span.text.size() - 1 - spaces] == ' ')
            ++spaces;
        if (spaces == 0)
            return;
        if (spaces < span.text.size())
        {
            span.text.resize(span.text.size() - spaces);
            span.width -= spaces;
            width_ -= spaces;
            return;
        }
        width_ -= span.width;
        spans_.pop_back();
    }
}

UiWriter::UiWriter(std::ostream &out, UiMode mode, std::size_t width)
    : out_(out), mode_(mode), fixed_width_(width), width_(width ? width : terminal_width)
{
    refresh_width();
}

TerminalSize UiWriter::refresh_width() noexcept
{
    if (fixed_width_)
        return {fixed_width_, 0};
    const auto size = terminal_size();
    width_ = size.columns ? std::max<std::size_t>(size.columns, 60) : terminal_width;
    return size;
}

const Glyphs &UiWriter::glyphs() const
{
    static const Glyphs plain{"-", "[", "]", "#", "-", "|"};
    static const Glyphs rich{u8"\u2500", "", "", u8"\u2588", u8"\u2591", u8"\u2502"};
    return mode_ == UiMode::Rich ? rich : plain;
}

void UiWriter::write_inline(const StyledText &text)
{
    static const char *const codes[] = {"", "\x1b[1m", "\x1b[36m", "\x1b[2m",
        "\x1b[1;36m", "\x1b[32m", "\x1b[33m", "\x1b[1;31m"};
    auto active_style = Style::Plain;
    for (const auto &span : text.spans_)
    {
        const auto style = mode_ == UiMode::Rich ? span.style : Style::Plain;
        if (style != active_style)
        {
            if (active_style != Style::Plain)
                out_ << "\x1b[0m";
            if (style != Style::Plain)
                out_ << codes[static_cast<std::size_t>(style)];
            active_style = style;
        }
        out_ << span.text;
    }
    if (active_style != Style::Plain)
        out_ << "\x1b[0m";
    if (!text.empty())
        has_content_ = line_open_ = true;
}

void UiWriter::newline()
{
    out_.put('\n');
    line_open_ = false;
}

void UiWriter::line(const StyledText &text)
{
    write_inline(text);
    newline();
    has_content_ = true;
}

void UiWriter::blank()
{
    if (line_open_)
        newline();
    newline();
}

void UiWriter::section(const std::string &title, const std::string &meta)
{
    if (has_content_)
        blank();
    auto heading = StyledText(title, Style::Bold);
    if (!meta.empty())
        heading += StyledText(" " + meta, Style::Dim);
    line(heading);
}

void UiWriter::rule(std::size_t width)
{
    if (width == 0)
    {
        const auto detected = terminal_size().columns;
        width = detected ? std::min<std::size_t>(width_, 96) : 72;
    }
    line(StyledText().repeat(glyphs().rule, width, Style::Dim));
}

void UiWriter::raw(const std::string &bytes)
{
    if (bytes.empty())
        return;
    out_.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    has_content_ = true;
    line_open_ = bytes.back() != '\n';
}

void UiWriter::flush()
{
    out_.flush();
}

void UiWriter::clear()
{
    if (mode_ == UiMode::Plain)
        line("Clear requires --rich.");
    else
    {
        out_ << "\x1b[2J\x1b[H";
        begin_page();
    }
}

// Keep quoted fields and other single words intact in prose, even when they exceed the line budget.
void UiWriter::wrapped(const StyledText &text, std::size_t continuation, std::size_t width)
{
    if (width == 0)
        width = width_;
    const auto visible = text.columns();
    std::size_t start = 0, indent = 0;
    while (start < visible.size())
    {
        const auto budget = width > indent ? width - indent : 0;
        auto end = visible.size();
        if (end - start > budget)
        {
            const auto limit = start + budget;
            const auto first = visible.find_first_not_of(' ', start);
            bool quoted = false;
            for (auto i = first; i < visible.size(); ++i)
            {
                if (quoted && visible[i] == '\\' && i + 1 < visible.size())
                    ++i;
                else if (visible[i] == '"')
                    quoted = !quoted;
                else if (!quoted && visible[i] == ' ')
                {
                    if (i <= limit || end == visible.size())
                        end = i;
                    if (i > limit)
                        break;
                }
            }
        }
        const auto last = visible.find_last_not_of(' ', end == visible.size() ? end : end - 1);
        auto row = StyledText(std::string(indent, ' '));
        if (last != std::string::npos && last >= start)
            row.append_slice(text, start, last + 1);
        line(row);
        start = visible.find_first_not_of(' ', end);
        if (start == std::string::npos)
            return;
        indent = continuation;
    }
    if (text.empty())
        line({});
}

Table::Table(std::initializer_list<ColumnSpec> columns)
{
    layout_.reserve(columns.size());
    Row headings;
    headings.reserve(columns.size());
    for (const auto &column : columns)
    {
        layout_.push_back(column.layout);
        headings.emplace_back(column.heading);
    }
    set_header(std::move(headings));
}

void Table::set_header(Row headings)
{
    assert(headings.size() == layout_.size());
    for (auto &heading : headings)
        for (auto &span : heading.spans_)
            span.style = Style::Header;
    header_ = std::move(headings);
}

void Table::add_row(Row row)
{
    assert(row.size() == layout_.size());
    rows_.push_back(std::move(row));
}

std::vector<std::size_t> Table::compute_widths(std::size_t indent, bool limit_width, std::size_t max_width) const
{
    const auto columns = layout_.size();
    std::vector<std::size_t> widths(columns, 0);
    if (!header_.empty())
        for (std::size_t i = 0; i < columns; ++i)
            widths[i] = header_[i].width();
    for (const auto &row : rows_)
        for (std::size_t i = 0; i < columns; ++i)
            widths[i] = std::max(widths[i], row[i].width());

    if (limit_width)
    {
        std::size_t total = indent + 2 * (columns - 1);
        for (const auto width : widths)
            total += width;
        const auto heading_width = [&](std::size_t column) {
            return header_.empty() ? 0 : header_[column].width();
        };
        const auto can_wrap = [&](std::size_t column) { return layout_[column] == Text || layout_[column] == WrapFirst; };
        const auto shrink = [&](std::size_t column, std::size_t minimum) {
            minimum = std::max(minimum, heading_width(column));
            if (total > max_width && widths[column] > minimum && can_wrap(column))
            {
                const auto reduction = std::min(total - max_width, widths[column] - minimum);
                widths[column] -= reduction;
                total -= reduction;
            }
        };
        shrink(columns - 1, 12);
        for (std::size_t i = 0; i < columns; ++i)
            if (layout_[i] == WrapFirst)
                shrink(i, header_.empty() ? 12 : 10);

        if (total > max_width)
        {
            std::vector<std::pair<std::size_t, std::size_t>> flexible;
            for (std::size_t i = 0; i < columns; ++i)
            {
                const auto heading = heading_width(i);
                if (can_wrap(i) && widths[i] > std::max<std::size_t>(12, heading))
                    flexible.emplace_back(widths[i] - heading, i);
            }
            // After a column reaches its minimum, it cannot contribute to the remaining space.
            std::stable_sort(flexible.begin(), flexible.end(),
                [](const auto &first, const auto &second) { return first.first > second.first; });
            for (const auto &entry : flexible)
                shrink(entry.second, 12);
        }
    }

    return widths;
}

void Table::render(UiWriter &ui, std::size_t indent, bool limit_width, const std::string &empty_label) const
{
    assert(!layout_.empty());
    if (rows_.empty() && !empty_label.empty())
    {
        ui.line(StyledText(std::string(indent, ' ') + empty_label, Style::Dim));
        return;
    }
    const auto widths = compute_widths(indent, limit_width, ui.width());
    std::vector<std::size_t> starts(layout_.size());
    if (!header_.empty())
        render_row(ui, header_, widths, starts, indent);
    for (const auto &row : rows_)
        render_row(ui, row, widths, starts, indent);
}

void Table::render_row(UiWriter &ui, const Row &row, const std::vector<std::size_t> &widths,
                       std::vector<std::size_t> &starts, std::size_t indent) const
{
    const auto columns = layout_.size();
    std::vector<std::string> visible;
    visible.reserve(columns);
    for (const auto &cell : row)
        visible.push_back(cell.columns());
    std::fill(starts.begin(), starts.end(), 0);
    bool remaining;
    do
    {
        auto line = StyledText(std::string(indent, ' '));
        remaining = false;
        for (std::size_t i = 0; i < columns; ++i)
        {
            if (i)
                line += "  ";
            const auto &cell = visible[i];
            const auto start = starts[i];
            auto end = cell.size();
            if (end - start > widths[i])
            {
                const auto limit = start + widths[i];
                // Prefer a complete field when values are separated by two spaces.
                end = cell.rfind("  ", limit);
                if (end == std::string::npos || end <= start + widths[i] / 2)
                    end = cell.rfind(' ', limit);
                if (end == std::string::npos || end <= start)
                {
                    const auto comma = cell.rfind(',', limit - 1);
                    end = comma != std::string::npos && comma >= start ? comma + 1 : limit;
                }
                end = adjust_wide_boundary(cell, start, end);
            }
            const auto pad = widths[i] - std::min(widths[i], end - start);
            const bool numeric = layout_[i] == Column::Numeric;
            if (numeric)
                line += std::string(pad, ' ');
            if (cell == "-" && row[i].spans_.front().style == Style::Plain)
                line += StyledText("-", Style::Dim);
            else
                line.append_slice(row[i], start, end);
            if (!numeric && i + 1 < columns)
                line += std::string(pad, ' ');
            const auto next = cell.find_first_not_of(' ', end);
            starts[i] = next == std::string::npos ? cell.size() : next;
            remaining |= starts[i] < cell.size();
        }
        line.trim_right();
        ui.line(line);
    } while (remaining);
}

WatchScreen::WatchScreen(std::ostream &out) noexcept : out_(out) {}

WatchScreen::~WatchScreen() noexcept
{
    leave();
}

void WatchScreen::present(const std::string &frame, TerminalSize size)
{
    const auto rows = size.rows;
    std::vector<std::string> lines;
    std::size_t pos = 0;
    while (pos < frame.size())
    {
        const auto nl = frame.find('\n', pos);
        if (nl == std::string::npos)
        {
            lines.push_back(frame.substr(pos));
            break;
        }
        lines.push_back(frame.substr(pos, nl - pos));
        pos = nl + 1;
    }

    if (rows > 0 && lines.size() > rows)
    {
        if (rows >= 2)
        {
            const auto hidden = lines.size() - (rows - 1);
            lines.resize(rows);
            lines.back() = "\x1b[2m... (+" + std::to_string(hidden) + " more line" +
                           (hidden == 1 ? "" : "s") + ")\x1b[0m";
        }
        else
            lines.resize(1);
    }

    const bool entering = !active_;
    const bool full_redraw = entering || resized(size);

    std::string out;
    out.reserve(frame.size() + lines.size() * 16 + 64);
    if (entering)
        out += "\x1b[?1049h\x1b[?25l\x1b[?7l";
    out += "\x1b[?2026h";
    if (!entering && full_redraw)
        out += "\x1b[2J";

    const auto prefix_size = out.size();
    for (std::size_t i = 0; i < lines.size(); ++i)
    {
        if (full_redraw || i >= prev_lines_.size() || lines[i] != prev_lines_[i])
        {
            out += "\x1b[" + std::to_string(i + 1) + ";1H";
            out += lines[i];
            out += "\x1b[K";
        }
    }
    if ((full_redraw || lines.size() < prev_lines_.size()) && (!rows || lines.size() < rows))
        out += "\x1b[" + std::to_string(lines.size() + 1) + ";1H\x1b[J";
    if (!full_redraw && out.size() == prefix_size)
        return;
    out += "\x1b[?2026l";

    out_.write(out.data(), static_cast<std::streamsize>(out.size()));
    out_.flush();

    active_ = true;
    size_ = size;
    prev_lines_ = std::move(lines);
}

void WatchScreen::leave() noexcept
{
    if (!active_)
        return;
    try
    {
        static constexpr char reset[] = "\x1b[?7h\x1b[?25h\x1b[?1049l";
        out_.write(reset, sizeof(reset) - 1);
        out_.flush();
    }
    catch (...)
    {
    }
    active_ = false;
    size_ = {};
    prev_lines_.clear();
}

} // namespace aereborn
