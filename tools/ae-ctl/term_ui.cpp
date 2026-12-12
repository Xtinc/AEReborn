#include "term_ui.h"

#include <algorithm>
#include <cassert>
#include <ostream>
#include <utility>

namespace aereborn
{

std::string terminal_text(const std::string &text)
{
    constexpr char hex[] = "0123456789ABCDEF";
    std::string result;
    for (const unsigned char ch : text)
    {
        if (ch >= 0x20 && ch <= 0x7e)
            result += static_cast<char>(ch);
        else
        {
            result += "\\x";
            result += hex[ch >> 4];
            result += hex[ch & 0xf];
        }
    }
    return result;
}

StyledText::StyledText(const char *text) : StyledText(std::string(text)) {}

StyledText::StyledText(std::string text, Style style)
{
    const auto width = text.size();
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
    if (unit.size() == 1)
        return add(std::string(count, unit[0]), style, count);
    std::string text;
    text.reserve(count * unit.size());
    for (std::size_t i = 0; i < count; ++i)
        text += unit;
    return add(std::move(text), style, count);
}

std::string StyledText::columns() const
{
    std::string result;
    result.reserve(width_);
    for (const auto &span : spans_)
    {
        if (span.text.size() == span.width)
            result += span.text;
        else
            result.append(span.width, '*');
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
            // A repeated glyph is one display column and can occupy several bytes.
            const auto stride = span.text.size() / span.width;
            const auto from = std::max(first, start);
            const auto size = std::min(last, end) - from;
            add(span.text.substr((from - start) * stride, size * stride), span.style, size);
        }
        start = end;
    }
}

void StyledText::trim_right()
{
    while (!spans_.empty())
    {
        auto &span = spans_.back();
        if (span.text.size() != span.width)
            return;
        const auto last = span.text.find_last_not_of(' ');
        if (last != std::string::npos)
        {
            const auto end = last + 1;
            width_ -= span.width - end;
            span.text.resize(end);
            span.width = end;
            return;
        }
        width_ -= span.width;
        spans_.pop_back();
    }
}

const Glyphs &UiWriter::glyphs() const
{
    static const Glyphs plain{"-", "[", "]", "#", "-"};
    static const Glyphs rich{u8"\u2500", "", "", u8"\u2588", u8"\u2591"};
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

std::vector<std::size_t> Table::compute_widths(std::size_t indent, bool limit_width) const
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
            if (total > terminal_width && widths[column] > minimum && can_wrap(column))
            {
                const auto reduction = std::min(total - terminal_width, widths[column] - minimum);
                widths[column] -= reduction;
                total -= reduction;
            }
        };
        shrink(columns - 1, 12);
        for (std::size_t i = 0; i < columns; ++i)
            if (layout_[i] == WrapFirst)
                shrink(i, header_.empty() ? 12 : 10);

        if (total > terminal_width)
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
    const auto widths = compute_widths(indent, limit_width);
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

} // namespace aereborn
