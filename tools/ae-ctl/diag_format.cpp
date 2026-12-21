#include "diag_format.h"
#include <algorithm>
#include <cmath>
#include <iomanip>
#include <locale>
#include <sstream>
#include <utility>

namespace aereborn
{

std::string text(const Json &object, const char *key, const char *fallback)
{
    const auto &value = field(object, key);
    return value.is_string() ? terminal_text(value.get_ref<const std::string &>()) : fallback;
}

bool has_node_name(const Json &node)
{
    const auto *name = field(node, "name").get_ptr<const Json::string_t *>();
    return name && !name->empty();
}

void append_node_name(Table::Row &row, const Json &node, bool show_names)
{
    if (!show_names)
        return;
    const auto name = text(node, "name", "");
    row.emplace_back(name.empty() ? "-" : name);
}

std::string name_suffix(const Json &node)
{
    const auto name = text(node, "name", "");
    if (name.empty())
        return {};
    if (name.find_first_of(" :\"\\") == std::string::npos)
        return " @" + name;
    std::ostringstream out;
    out << " @" << std::quoted(name);
    return out.str();
}

std::string node_label(const Json &node)
{
    return text(node, "type", "(removed)") + name_suffix(node);
}

std::string fmt_number(double value)
{
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << (value == 0 ? 0 : value);
    return out.str();
}

MatrixMap::MatrixMap(const Json &node, UiMode mode)
{
    const auto &weights = array_field(node, "weights");
    if (weights.empty() || field(node, "type") != "Matrix")
        return;
    const auto inputs = number(item(field(node, "inputs"), 0), "channels");
    const auto outputs = number(item(field(node, "outputs"), 0), "channels");
    if (!inputs || weights.size() / inputs != outputs || weights.size() % inputs)
        return;

    const char *multiply = mode == UiMode::Rich ? " × " : " * ";
    identity = inputs == outputs;
    rows.resize(outputs);
    for (std::size_t o = 0; o < outputs; ++o)
    {
        auto &row = rows[o];
        for (std::size_t i = 0; i < inputs; ++i)
        {
            const auto weight = weights[o * inputs + i].get<float>();
            if (weight != (i == o ? 1.f : 0.f))
                identity = false;
            if (weight == 0)
                continue;
            const auto channel = std::to_string(i + 1);
            row.label = row.expression.empty() && weight == 1 ? channel : "Mix";
            if (!row.expression.empty())
                row.expression += weight < 0 ? " - " : " + ";
            else if (weight < 0)
                row.expression += '-';
            row.expression += "In " + channel;
            const auto magnitude = std::abs(weight);
            if (magnitude != 1)
                row.expression += multiply + fmt_number(magnitude);
        }
        if (row.expression.empty())
            row = {"–", "Silence"};
    }
}

std::string fixed(double value, int digits, bool sign)
{
    std::ostringstream out;
    out.imbue(std::locale::classic());
    if (sign)
        out << std::showpos;
    out << std::fixed << std::setprecision(digits) << value;
    return out.str();
}

std::string decimal(const Json &object, const char *key, int digits, bool sign)
{
    const auto &value = field(object, key);
    return value.is_number() ? fixed(value.get<double>(), digits, sign) : "-";
}

std::string lower(std::string value)
{
    for (auto &ch : value)
        if (ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch + ('a' - 'A'));
    return value;
}

Style state_style(const std::string &state)
{
    const auto name = lower(state);
    if (name == "running" || name == "online" || name == "playing" || name == "draining")
        return Style::Ok;
    if (name == "ready")
        return Style::Accent;
    if (name == "paused" || name == "pause*" || name == "waiting" || name == "priming" || name == "prefill")
        return Style::Warn;
    if (name == "failed" || name == "devlost" || name == "fault")
        return Style::Error;
    if (name == "off-plan" || name == "offline" || name == "stopped" || name == "idle" || name == "-")
        return Style::Dim;
    return Style::Plain;
}

StyledText styled_state(const std::string &state)
{
    return StyledText(state, state_style(state));
}

StyledText styled_badge(const std::string &text, Style style)
{
    return StyledText('[' + text + ']', style);
}

StyledText styled_node_state(const Json &node, bool bracketed)
{
    const bool paused = flag(node, "paused");
    const bool in_plan = flag(node, "in_plan");
    const auto *label = paused ? (in_plan ? "PAUSE*" : "PAUSED") : (in_plan ? "IN-PLAN" : "OFF-PLAN");
    const auto style = paused ? Style::Warn : in_plan ? Style::Ok : Style::Dim;
    return (bracketed && paused) ? styled_badge(label, style) : StyledText(label, style);
}

std::string section_count(std::size_t count)
{
    return '(' + std::to_string(count) + ')';
}

static std::string rate_name(std::uint64_t rate)
{
    auto result = std::to_string(rate / 1000);
    if (const auto rest = rate % 1000)
    {
        auto digits = std::to_string(1000 + rest).substr(1);
        digits.erase(digits.find_last_not_of('0') + 1);
        result += '.' + digits;
    }
    return result + 'k';
}

std::string fmt_spec(const Json &port, bool omit_f32p)
{
    const auto rate = number(port, "rate");
    if (!rate)
        return "-";
    const auto format = text(port, "format", "");
    auto result = rate_name(rate) + '/' + std::to_string(number(port, "channels")) + "ch";
    if (!format.empty() && !(omit_f32p && format == "F32P"))
        result += ' ' + format;
    return result;
}

StyledText styled_error_count(const std::string &label, std::uint64_t count)
{
    return StyledText(label + fmt_count(count), count ? Style::Error : Style::Plain);
}

static int queue_percent(const Json &frames, std::uint64_t capacity)
{
    if (!frames.is_number_unsigned() || capacity == 0)
        return -1;
    return static_cast<int>(100.0 * (static_cast<double>(std::min(number(frames), capacity)) /
                                    static_cast<double>(capacity)) + 0.5);
}

static std::string fmt_pct(int percent)
{
    if (percent < 0)
        return "   -";
    const auto digits = std::to_string(percent);
    return std::string(3 - digits.size(), ' ') + digits + '%';
}

StyledText styled_queue_bar(const Glyphs &glyphs, const Json &frames, std::uint64_t capacity,
                                   QueueLabel label)
{
    const auto percent = queue_percent(frames, capacity);
    if (percent < 0)
        return StyledText(label == QueueLabel::WithCapacity && capacity ? "cap=" + std::to_string(capacity) + "f" : "-",
                          Style::Dim);
    const bool boundary = percent <= 10 || percent >= 90;
    const StyledText percentage(fmt_pct(percent), boundary ? Style::Warn : Style::Plain);
    if (label == QueueLabel::PercentOnly)
        return percentage;
    const auto filled = (percent + 5) / 10;
    const auto fill_style = boundary ? Style::Warn : Style::Ok;
    auto result = StyledText(glyphs.bar_open);
    result.repeat(glyphs.bar_fill, filled, fill_style).repeat(glyphs.bar_empty, 10 - filled, Style::Dim);
    result += std::string(glyphs.bar_close) + ' ';
    result += percentage;
    if (label != QueueLabel::Bar)
    {
        result += " (" + std::to_string(number(frames));
        if (label == QueueLabel::WithCapacity)
            result += '/' + std::to_string(capacity);
        result += ")";
    }
    return result;
}

StyledText styled_queue_bar(const Glyphs &glyphs, const Json &queue, QueueLabel label)
{
    return styled_queue_bar(glyphs, field(queue, "frames"), number(queue, "capacity"), label);
}

static int meter_level_cells(const Json &dbfs, int cells)
{
    if (!dbfs.is_number() || cells <= 0)
        return 0;
    const double db = dbfs.get<double>();
    if (db <= -60.0)
        return 0;
    if (db >= 0.0)
        return cells;
    return static_cast<int>((db + 60.0) * static_cast<double>(cells) / 60.0 + 0.5);
}

static Style meter_cell_style(int cell, int cells)
{
    if (cell * 12 >= 11 * cells)
        return Style::Error;
    if (cell * 12 >= 8 * cells)
        return Style::Warn;
    return Style::Ok;
}

std::string fmt_dbfs(const Json &value, const char *unit)
{
    if (!value.is_number())
        return "-inf" + std::string(unit);
    return fixed(value.get<double>(), 1) + unit;
}

StyledText styled_meter_bar(const Glyphs &glyphs, const Json &meter, int cells)
{
    if (!meter.is_object())
        return StyledText("-", Style::Dim);
    const bool active = flag(meter, "active");
    const int peak = active ? meter_level_cells(field(meter, "peak_dbfs"), cells) : 0;
    const int hold = meter_level_cells(field(meter, "hold_dbfs"), cells);
    const int hold_cell = hold > peak && hold > 0 ? hold - 1 : -1;

    auto result = StyledText(glyphs.bar_open);
    for (int i = 0; i < cells; ++i)
    {
        if (i < peak)
            result.repeat(glyphs.bar_fill, 1, meter_cell_style(i, cells));
        else if (i == hold_cell)
            result.repeat(glyphs.bar_hold, 1, meter_cell_style(i, cells));
        else
            result.repeat(glyphs.bar_empty, 1, Style::Dim);
    }
    result += glyphs.bar_close;
    return result;
}

std::string fmt_count(std::uint64_t count)
{
    if (count < 10000)
        return std::to_string(count);

    double value = static_cast<double>(count) / 1000;
    const char *unit = "kMGTPE";
    // Promote before rounding would produce a four-digit mantissa.
    while (value >= 999.5)
    {
        value /= 1000;
        ++unit;
    }
    return fixed(value, value < 9.995 ? 2 : value < 99.95 ? 1 : 0) + *unit;
}

std::string fmt_duration(std::uint64_t seconds)
{
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::setfill('0');
    if (seconds >= 86400)
        out << seconds / 86400 << "d ";
    if (seconds >= 3600)
        out << std::setw(2) << seconds / 3600 % 24 << "h ";
    if (seconds >= 60)
        out << std::setw(2) << seconds / 60 % 60 << 'm';
    if (seconds < 3600)
        out << (seconds >= 60 ? " " : "") << std::setw(2) << seconds % 60 << 's';
    return out.str();
}

std::string fmt_loss(std::uint64_t frames, std::uint64_t rate)
{
    const auto count = fmt_count(frames) + (frames < 10000 || !rate ? "f" : "");
    if (!rate)
        return count;

    const double seconds = static_cast<double>(frames) / rate;
    std::string duration;
    if (seconds >= 60)
        duration = fmt_duration(frames / rate);
    else if (seconds >= 1)
        duration = fixed(seconds, 1) + "s";
    else if (seconds < 0.001)
        duration = "<1ms";
    else
        duration = fixed(seconds * 1000, 0) + "ms";
    return duration + " (" + count + ')';
}

std::string fmt_xruns(const Json &node, bool compact)
{
    const auto &queue = field(node, "queue");
    std::string result;
    if (const auto lost = number(queue, "underrun"))
        result = (compact ? "u:" : "underrun=") + fmt_loss(lost, number(item(field(node, "outputs"), 0), "rate"));
    if (const auto lost = number(queue, "overflow"))
        append(result, (compact ? "o:" : "ovf=") + fmt_loss(lost, number(item(field(node, "inputs"), 0), "rate")),
               compact ? " " : "  ");
    return result;
}

bool active_voice(const Json &voice)
{
    const auto &phase = field(voice, "phase");
    return phase.is_string() && phase != "idle";
}

std::string hresult(const Json &backend)
{
    if (!field(backend, "hresult").is_number_unsigned())
        return {};
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << "0x" << std::hex << std::uppercase << std::setw(8) << std::setfill('0')
        << static_cast<std::uint32_t>(number(backend, "hresult"));
    return out.str();
}

const char *backend_mode(const Json &backend)
{
    if (!flag(backend, "active"))
        return "passive";
    return flag(backend, "async") ? "async" : "sync";
}

std::string backend_features(const Json &driver, bool spaced)
{
    const std::pair<const char *, const char *> features[] = {{"fir", "FIR"}, {"channel_map", "MAP"}};
    std::string result;
    for (const auto &feature : features)
    {
        if (flag(driver, feature.first))
        {
            if (spaced)
                result += result.empty() ? "  " + std::string(feature.second) : ' ' + std::string(feature.second);
            else
                result += ',' + std::string(feature.second);
        }
    }
    return result;
}

bool has_error(const Json &status)
{
    const auto &code = field(status, "error");
    return code.is_string() && code != "OK";
}

bool alert_error(const Json &status)
{
    return has_error(status) && field(status, "error") != "EOS";
}

std::string backend_error(const Json &driver)
{
    if (!has_error(driver))
        return "-";
    auto result = text(driver, "error");
    const auto native = hresult(driver);
    if (!native.empty())
        result += " (" + native + ')';
    return result;
}

StyledText styled_error(const Json &status)
{
    return StyledText(backend_error(status), has_error(status) ? Style::Error : Style::Dim);
}

const Json &backend_drift(const Json &driver)
{
    return flag(driver, "async") ? field(driver, "drift_ppm") : null_value;
}

std::string fmt_drift(const Json &drift, const char *missing)
{
    return drift.is_number() ? fixed(drift.get<double>(), 1, true) + "ppm" : missing;
}

bool large_drift(const Json &drift)
{
    return drift.is_number() && std::abs(drift.get<double>()) >= 1500.0;
}

static bool is_wasapi_id(const std::string &value)
{
    return value.size() > 18 && value.back() == '}' &&
           (value.compare(0, 7, "{0.0.0.") == 0 || value.compare(0, 7, "{0.0.1.") == 0);
}

std::string fmt_target(const std::string &value)
{
    if (is_wasapi_id(value))
        return value.substr(0, 6) + "..." + value.substr(value.size() - 9);
    constexpr std::size_t width = 26;
    return utf8_truncate_middle(value, width);
}

std::string quote_terminal(const std::string &value)
{
    std::string result(1, '"');
    for (const auto ch : value)
    {
        if (ch == '"')
            result += '\\';
        result += ch;
    }
    return result + '"';
}

std::string backend_target(const Json &node, const Json &driver)
{
    const auto file = text(driver, "file", "");
    if (!file.empty())
        return fmt_target(file);
    const auto &status = field(node, "device_status");
    if (!status.is_object())
        return {};
    const auto device = text(status, "device", "");
    return device.empty() ? std::string{} : fmt_target(device);
}

static StyledText error_tag(const Json &status)
{
    return has_error(status) ? styled_badge(text(status, "error"), Style::Error) : StyledText();
}

bool distinct_backend_error(const Json &device, const Json &driver)
{
    return field(driver, "error") != field(device, "error");
}

void append_endpoint_errors(StyledText &result, const Json &device, const Json &driver)
{
    append(result, error_tag(device), " ");
    if (distinct_backend_error(device, driver))
        append(result, error_tag(driver), " ");
}

NodeView node_view(const Json &type)
{
    if (type == "Capture" || type == "Playback")
        return NodeView::Endpoint;
    if (type == "Matrix")
        return NodeView::Matrix;
    if (type == "Mixer")
        return NodeView::Mixer;
    if (type == "Player")
        return NodeView::Player;
    if (type == "NetTx")
        return NodeView::NetTx;
    if (type == "NetRx")
        return NodeView::NetRx;
    if (type == "Meter")
        return NodeView::Meter;
    return NodeView::Generic;
}

std::string node_spec(const Json &value, bool detailed)
{
    const auto &input = item(field(value, "inputs"), 0);
    const auto &output = item(field(value, "outputs"), 0);
    const auto from = fmt_spec(input, !detailed);
    const auto to = fmt_spec(output, !detailed);
    const auto &type = field(value, "type");
    if (type == "Convert" && from == to && from != "-")
        return "passthrough";
    if (from == "-" || to == "-" || from == to)
        return from == "-" ? to : from;

    const auto rate = number(input, "rate");
    const auto in_channels = number(input, "channels");
    const auto out_channels = number(output, "channels");
    if (type == "Matrix" && rate == number(output, "rate") && in_channels != out_channels &&
        field(input, "format") == "F32P" && field(output, "format") == "F32P")
        return rate_name(rate) + (detailed ? "  " : " ") + std::to_string(in_channels) +
               (detailed ? "ch -> " : "->") + std::to_string(out_channels) + "ch";
    if (type == "Convert" && !detailed && in_channels == out_channels)
    {
        const auto format = text(output, "format", "");
        return from + " -> " + rate_name(number(output, "rate")) +
               (format.empty() || format == "F32P" ? "" : " " + format);
    }
    return from + " -> " + to;
}

std::string compact_queue(const Json &queue)
{
    return "q:" + fmt_pct(queue_percent(field(queue, "frames"), number(queue, "capacity")));
}

std::string fmt_backend_family(const std::string &type)
{
    if (type.compare(0, 6, "Wasapi") == 0)
        return "WASAPI";
    if (type.compare(0, 4, "Alsa") == 0)
        return "ALSA";
    if (type.compare(0, 3, "Wav") == 0)
        return "WAV";
    if (type.compare(0, 3, "Usr") == 0)
        return "Callback";
    if (type == "PushSource")
        return "Push";
    if (type == "PullSink")
        return "Pull";
    if (type.compare(0, 4, "Null") == 0)
        return "Null";
    return type;
}

bool hardware_drift_alert(const Json &drift, const std::string &family)
{
    return (family == "WASAPI" || family == "ALSA") && large_drift(drift);
}

std::string unavailable_device_state(const Json &device)
{
    const auto &state = field(device, "state");
    return state == "waiting" || state == "failed" ? state.get<std::string>() : "";
}

std::string endpoint_backend(const Json &driver, const std::string &unavailable, bool inline_state)
{
    if (driver.is_object())
    {
        auto type = fmt_backend_family(text(driver, "type"));
        if (inline_state && field(driver, "state").is_string() && field(driver, "state") != "Running")
            type += '(' + text(driver, "state") + ')';
        return type;
    }
    if (unavailable.empty())
        return "-";
    return inline_state ? unavailable : '(' + unavailable + ')';
}

void add_alert(Table &alerts, const std::string &source, const std::string &message)
{
    alerts.add_row({styled_badge("!", Style::Error) + " " + StyledText(source, Style::Bold), message});
}

void render_alerts(UiWriter &ui, const Table &alerts)
{
    if (!alerts.size())
        return;
    ui.section("Alerts", section_count(alerts.size()));
    alerts.render(ui, 2);
}

void append_voice_rows(Table &table, const PlayerView &player, const Glyphs &glyphs,
                              const std::string &node_prefix)
{
    const bool detailed = node_prefix.empty();
    const auto label = detailed ? QueueLabel::WithFrames : QueueLabel::Bar;
    for (std::size_t i = 0; i < player.voices.size(); ++i)
    {
        const auto &voice = player.voices[i];
        if (!active_voice(voice))
            continue;
        const auto &slot = item(player.slots, i);
        auto phase = styled_state(text(voice, "phase"));
        if (detailed && field(voice, "phase") == "playing" && field(slot, "online") == false)
            phase += StyledText(" [OFFLINE]", Style::Warn);
        auto file = text(voice, "file");
        table.add_row({node_prefix + std::to_string(i), std::move(phase),
            flag(voice, "high") ? StyledText("HIGH", Style::Warn) : StyledText("-"), decimal(voice, "gain", 2),
            styled_queue_bar(glyphs, field(slot, "frames"), player.capacity, label),
            detailed ? std::move(file) : fmt_target(file)});
    }
}

} // namespace aereborn
