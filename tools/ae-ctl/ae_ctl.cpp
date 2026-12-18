#include "diag/diag_commands.h"
#include "backend/backend.h"
#include "diag/diag_transport.h"
#include "diag_format.h"
#include "diag_view.h"
#include "graph_edits.h"
#include "term_input.h"
#include "term_ui.h"
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <initializer_list>
#include <iomanip>
#include <iostream>
#include <limits>
#include <locale>
#include <memory>
#include <sstream>
#include <string>
#include <utility>

#ifdef _WIN32
#include <cstdio>
#include <fcntl.h>
#include <io.h>
#endif

#ifndef AEREBORN_VERSION
#define AEREBORN_VERSION "dev"
#endif

using namespace aereborn;
namespace meter = aereborn::meter_command;
namespace control = aereborn::control_command;

namespace
{

struct Target
{
    NodeId id;
    std::string name;
    std::size_t port = 0;

    explicit operator bool() const { return id || !name.empty(); }
    std::string label() const
    {
        if (id)
            return "#" + std::to_string(id.node());
        std::ostringstream out;
        out << '@' << std::quoted(terminal_text(name));
        return out.str();
    }
};

/// @brief Interactive TCP diagnostics shell.
class AeCtl
{
  public:
    explicit AeCtl(UiMode mode) : ui_(std::cout, mode), err_ui_(std::cerr, mode)
    {
        set_terminal_utf8(mode == UiMode::Rich);
    }
    void run(const std::string &ip, std::uint16_t initial_port);
    int run_once(const std::string &ip, std::uint16_t initial_port, const std::string &command);
    void help();

  private:
    enum class Command
    {
        Connect, Disconnect, Help, Quit, Dump, Log, Status, Net, Nodes, Node, Find,
        Backends, Graph, Plan, Devices, Watch, Gain, Imute, Omute, Play, StopPlay,
        Link, Unlink, Pause, Diff, Commit, Discard,
        Meters, Meter, Unmeter, MeterReset, Clear
    };

    struct CommandSpec
    {
        Command command;
        std::initializer_list<const char *> names;
        const char *arguments;
        const char *description;
        const char *section = nullptr;
        bool watchable = false;
    };
    struct WatchFrame
    {
        std::string label;
        int interval_ms;
        std::uint64_t number = 0;
        bool paused = false;
    };
    static const CommandSpec commands_[];

    static const CommandSpec *find_command(const std::string &name);
    static LineEditor::Completion complete(const std::string &prefix);
    bool dispatch(const std::string &line, bool interactive = true);
    bool request(std::string &reply, const std::string &control = {}, const std::string &name = {},
                 std::string *err_out = nullptr);
    bool send_control(const Target &target, const char *verb, const std::string &command);
    static Target read_target(std::istream &input, bool allow_port = false);
    void edit_command(const CommandSpec &spec, std::istream &input);
    void commit_edits();
    void discard_edits();
    bool lookup(const std::string &name, NodeId &id);
    void meter_command(Command command, std::istream &input);
    void meter_attach(const Target &from, bool has_extra);
    void meter_detach(const std::string &arg, bool has_extra);
    void meter_reset(const std::string &arg, bool has_extra);
    void gain_command(std::istream &input);
    void port_mute_command(bool is_input, std::istream &input);
    void play_command(std::istream &input);
    void stop_play_command(std::istream &input);
    void watch_command(std::istream &input);
    static void write_watch_header(UiWriter &target, const WatchFrame &frame);
    static bool render_view(UiWriter &target, const DiagView &view, Command command, const std::string &filter = {},
                            std::uint64_t id = 0);
    bool render_to(UiWriter &target, Command command, const std::string &filter, std::uint64_t id,
                   std::string &err_out);
    void render(Command command, const std::string &filter = {}, std::uint64_t id = 0);
    bool connect(const std::string &ip, std::uint16_t port, bool quiet = false);
    void dump(const std::string &path);
    void save_file(const std::string &path, const std::string &data);
    bool read_journal(Json &doc, std::string &err, const std::string &command = control::log);
    void log_command(std::istream &input);
    void print_banner();
    void error(const std::string &message);

    UiWriter ui_;
    UiWriter err_ui_;
    DiagTransport client_;
    std::unique_ptr<GraphEdits> edits_;
    std::string endpoint_;
    bool failed_ = false;
};

std::string strip_hash_prefix(const std::string &text)
{
    return !text.empty() && text.front() == '#' ? text.substr(1) : text;
}

bool parse_endpoint(const std::string &text, std::string &ip, std::uint16_t &port)
{
    const auto colon = text.find(':');
    if (colon == 0)
        return false;
    ip = colon == std::string::npos ? "127.0.0.1" : text.substr(0, colon);
    return parse_diag_u16_port(colon == std::string::npos ? text : text.substr(colon + 1), port);
}

bool parse_gain_arg(const std::string &text, float &value)
{
    if (text.size() > 2 && lower(text.substr(text.size() - 2)) == "db")
    {
        double db = 0.0;
        if (!parse_diag_double(text.substr(0, text.size() - 2), db))
            return false;
        const double linear = std::pow(10.0, db / 20.0);
        if (!std::isfinite(linear) || linear > static_cast<double>(std::numeric_limits<float>::max()))
            return false;
        value = static_cast<float>(linear);
        return true;
    }
    return parse_diag_float(text, value);
}

std::string format_gain(float value)
{
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::defaultfloat << std::setprecision(6) << (value == 0.0f ? 0.0f : value);
    return out.str();
}

void AeCtl::print_banner()
{
    const auto version = std::string("ae-ctl v") + AEREBORN_VERSION + " (" + __DATE__ + ")";
    if (ui_.mode() == UiMode::Rich)
    {
        ui_.line(StyledText(u8"\u2588\u2580\u2580\u2588 \u2588\u2580\u2580\u2580", Style::Accent) +
                 StyledText(u8" \u2588\u2580\u2580\u2588 \u2588\u2580\u2580\u2580 \u2588\u2580\u2580\u2584 \u2588\u2580\u2580\u2588 \u2588\u2580\u2580\u2588 \u2588\u2584 \u2588", Style::Bold));
        ui_.line(StyledText(u8"\u2588\u2584\u2584\u2588 \u2588\u2580\u2580 ", Style::Accent) +
                 StyledText(u8" \u2588\u2580\u2580\u2584 \u2588\u2580\u2580  \u2588\u2580\u2580\u2584 \u2588  \u2588 \u2588\u2580\u2580\u2584 \u2588 \u2580\u2588", Style::Bold));
        ui_.line(StyledText(u8"\u2588  \u2588 \u2588\u2584\u2584\u2584", Style::Accent) +
                 StyledText(u8" \u2588  \u2588 \u2588\u2584\u2584\u2584 \u2588\u2584\u2584\u2580 \u2588\u2584\u2584\u2588 \u2588  \u2588 \u2588  \u2588", Style::Bold));
        ui_.line(StyledText(std::string(u8"Audio Engine Diagnostics \u00b7 ") + version, Style::Dim));
    }
    else
    {
        ui_.line(R"(   _     ___   ___   ___   ___    ___    ___   _   _)");
        ui_.line(R"(  /_\   | __| | _ \ | __| | _ )  / _ \  | _ \ | \ | |)");
        ui_.line(R"( / _ \  | _|  |   / | _|  | _ \ | (_) | |   / |  \| |)");
        ui_.line(R"(/_/ \_\ |___| |_|_\ |___| |___/  \___/  |_|_\ |_| \_|)");
        ui_.line(StyledText("Audio Engine Diagnostics - " + version, Style::Dim));
    }
    ui_.blank();
}

void AeCtl::run(const std::string &ip, std::uint16_t initial_port)
{
    if (stdin_is_tty() && stdout_is_tty())
        print_banner();
    if (initial_port)
        connect(ip, initial_port);
    else
        ui_.line("Use connect <port> or connect <ip>:<port>, devices for local audio devices, or help.");
    LineEditor editor(&AeCtl::complete);
    std::string line;
    for (;;)
    {
        ui_.refresh_width();
        if (ui_.has_content() || err_ui_.has_content())
        {
            const bool draw_rule = ui_.line_count() + err_ui_.line_count() > 2;
            ui_.blank();
            if (draw_rule)
                ui_.rule();
        }
        const auto port = client_.port();
        auto prompt = port ? StyledText("ae:" + std::to_string(port) + (edits_ ? "*>" : ">"), Style::Accent)
                           : StyledText("ae>", Style::Dim);
        prompt += " ";
        if (!editor.read_line(ui_, prompt, line))
            break;
        ui_.begin_page();
        err_ui_.begin_page();
        if (!dispatch(line))
            break;
    }
    discard_edits();
}

int AeCtl::run_once(const std::string &ip, std::uint16_t initial_port, const std::string &command)
{
    failed_ = false;
    if (initial_port && !connect(ip, initial_port, true))
        return 1;
    dispatch(command, false);
    ui_.flush();
    return failed_ ? 1 : 0;
}

void AeCtl::error(const std::string &message)
{
    failed_ = true;
    err_ui_.line(StyledText(message, Style::Error));
    err_ui_.flush();
}

bool AeCtl::request(std::string &reply, const std::string &control, const std::string &name,
                    std::string *err_out)
{
    const auto port = client_.port();
    std::string detail;
    const auto result = control.empty() ? client_.dump(reply, detail)
                      : name.empty() ? client_.exec(control, reply, detail)
                                     : client_.exec_named(name, control, reply, detail);
    if (result)
        return true;
    if (!port && result == RetCode::ESTATE)
        detail += ". Run connect <port> or connect <ip>:<port> first.";
    auto msg = detail.empty() ? "diagnostics request failed" : terminal_text(detail);
    if (port && !client_.port())
    {
        discard_edits();
        msg = "Disconnected from " + endpoint_ + ". " + msg;
    }
    if (err_out)
        *err_out = msg;
    else
        error(msg);
    return false;
}

bool AeCtl::connect(const std::string &ip, std::uint16_t port, bool quiet)
{
    std::string detail;
    const auto endpoint = terminal_text(ip) + ":" + std::to_string(port);
    const auto result = client_.connect(ip, port, detail);
    // Invalid addresses are rejected before the transport closes the old session.
    if (result || !client_.port())
        discard_edits();
    if (!result)
    {
        error("Connect to " + endpoint + " failed: " + terminal_text(detail));
        return false;
    }
    endpoint_ = endpoint;
    if (!quiet)
    {
        ui_.line("Connected " + endpoint_);
        render(Command::Connect);
    }
    return true;
}

static void render_devices(UiWriter &ui, const std::vector<DeviceInfo> &devices);

bool AeCtl::render_view(UiWriter &target, const DiagView &view, Command command, const std::string &filter,
                        std::uint64_t id)
{
    switch (command)
    {
    case Command::Connect:
        view.render_status(target, false);
        target.line(StyledText("Try status, nodes, node <id>, graph or help.", Style::Dim));
        return true;
    case Command::Status:   view.render_status(target); return true;
    case Command::Net:      view.render_net(target); return true;
    case Command::Nodes:    view.render_nodes(target, filter); return true;
    case Command::Backends: view.render_backends(target); return true;
    case Command::Graph:    view.render_graph(target); return true;
    case Command::Plan:     view.render_plan(target); return true;
    case Command::Meters:   view.render_meters(target); return true;
    case Command::Node:     return view.render_node(target, id);
    default:
        return false;
    }
}

static constexpr const char *journal_modules[] = {"graph", "device", "net", "player", "wav", "diag"};

static std::string format_uptime(std::uint64_t ms)
{
    std::ostringstream uptime;
    uptime.imbue(std::locale::classic());
    const auto hours = ms / 3600000;
    uptime << '+' << std::setfill('0');
    if (hours >= 24)
        uptime << hours / 24 << "d ";
    if (hours)
        uptime << std::setw(2) << hours % 24 << ':';
    uptime << std::setw(2) << ms / 60000 % 60 << ':' << std::setw(2) << ms / 1000 % 60;
    if (!hours)
        uptime << '.' << std::setw(3) << ms % 1000;
    return uptime.str();
}

static bool matches_journal_filter(const Json &entry, const std::string &filter)
{
    return filter.empty() || (filter == "err" && text(entry, "level") != "info") ||
           filter == text(entry, "module") || filter == "#" + std::to_string(number(entry, "node"));
}

static StyledText styled_journal_level(const std::string &level)
{
    return level == "error" ? StyledText("ERR", Style::Error)
         : level == "warn"  ? StyledText("WRN", Style::Warn)
                            : StyledText("INF", Style::Dim);
}

static Style journal_code_style(const std::string &code, const std::string &level)
{
    if (code == "OK")
        return Style::Dim;
    return level == "error" ? Style::Error : level == "warn" ? Style::Warn : Style::Plain;
}

static bool parse_journal_filter(std::string &filter)
{
    if (filter.empty() || filter == "err")
        return true;
    if (filter.front() == '#')
    {
        const auto id = parse_diag_node_id(filter.substr(1));
        if (!id)
            return false;
        filter = "#" + std::to_string(id.node());
        return true;
    }
    for (const auto *module : journal_modules)
        if (filter == module)
            return true;
    return false;
}

struct JournalColumns
{
    std::size_t seq = 4;
    std::size_t uptime = 14;
    std::size_t lvl = 3;
    std::size_t module = 6;
    std::size_t node = 4;
    std::size_t code = 9;
};

static void render_journal(UiWriter &ui, const Json &doc, const std::string &filter, std::uint64_t limit,
                           bool hide_empty = false, JournalColumns *fixed_columns = nullptr)
{
    const auto &entries = array_field(doc, "entries");
    std::vector<const Json *> matches;
    for (const auto &entry : entries)
        if (matches_journal_filter(entry, filter))
            matches.push_back(&entry);
    if (hide_empty && matches.empty())
        return;
    const auto skip = matches.size() > limit ? matches.size() - limit : 0;
    if (fixed_columns)
    {
        for (auto i = skip; i < matches.size(); ++i)
        {
            const auto &e = *matches[i];
            const auto node = number(e, "node");
            fixed_columns->seq = std::max(fixed_columns->seq, std::to_string(number(e, "seq")).size());
            fixed_columns->uptime = std::max(fixed_columns->uptime, format_uptime(number(e, "uptime_ms")).size());
            fixed_columns->module = std::max(fixed_columns->module, utf8_display_width(text(e, "module")));
            fixed_columns->node = std::max(fixed_columns->node, node ? std::to_string(node).size() + 1 : std::size_t{1});
            fixed_columns->code = std::max(fixed_columns->code, utf8_display_width(text(e, "code")));
        }
    }
    ui.section("Journal", "(showing " + std::to_string(matches.size() - skip) + " of " +
               std::to_string(matches.size()) + ", dropped=" + fmt_count(number(doc, "dropped")) +
               ", cap=" + std::to_string(number(doc, "capacity")) + ")");
    const JournalColumns min_cols = fixed_columns ? *fixed_columns : JournalColumns{0, 0, 0, 0, 0, 0};
    Table table({{"SEQ", Table::Numeric, min_cols.seq},
                 {"UPTIME", Table::Fixed, min_cols.uptime},
                 {"LVL", Table::Fixed, min_cols.lvl},
                 {"MODULE", Table::Fixed, min_cols.module},
                 {"NODE", Table::Numeric, min_cols.node},
                 {"CODE", Table::Fixed, min_cols.code},
                 "DETAIL"});
    for (auto i = skip; i < matches.size(); ++i)
    {
        const auto &e = *matches[i];
        const auto node = number(e, "node");
        const auto level = text(e, "level");
        const auto code = text(e, "code");
        table.add_row({std::to_string(number(e, "seq")), format_uptime(number(e, "uptime_ms")),
                       styled_journal_level(level), text(e, "module"),
                       node ? StyledText("#" + std::to_string(node), Style::Accent) : StyledText("-", Style::Dim),
                       StyledText(code, journal_code_style(code, level)), text(e, "detail")});
    }
    if (table.size() || fixed_columns)
        table.render(ui, 2);
}

static void render_journal_stream_row(UiWriter &ui, const Json &e, const JournalColumns &cols)
{
    const auto pad = [](const std::string &value, std::size_t width, bool right) {
        const auto w = utf8_display_width(value);
        if (w >= width)
            return value;
        const std::string spaces(width - w, ' ');
        return right ? value + spaces : spaces + value;
    };
    const auto level = text(e, "level");
    const auto node = number(e, "node");
    const auto code = text(e, "code");
    auto line = StyledText("  " + pad(std::to_string(number(e, "seq")), cols.seq, false) + "  " +
                           pad(format_uptime(number(e, "uptime_ms")), cols.uptime, true) + "  ") +
                styled_journal_level(level) + "  " + pad(text(e, "module"), cols.module, true) + "  " +
                StyledText(pad(node ? "#" + std::to_string(node) : "-", cols.node, false),
                           node ? Style::Accent : Style::Dim) +
                "  " + StyledText(pad(code, cols.code, true), journal_code_style(code, level)) +
                "  " + text(e, "detail");
    const std::size_t detail_indent =
        2 + cols.seq + 2 + cols.uptime + 2 + cols.lvl + 2 + cols.module + 2 + cols.node + 2 + cols.code + 2;
    ui.wrapped(line, detail_indent + 12 <= ui.width() ? detail_indent : 2);
}

// Both exports take the rest of the line as a path, including spaces and Windows separators.
static bool read_output_path(std::istream &input, std::string &path)
{
    std::getline(input >> std::ws, path);
    path.erase(path.find_last_not_of(" \t\r\n") + 1);
    if (path.empty())
        return true;
    if (path.front() == '"' || path.front() == '\'')
    {
        if (path.size() < 3 || path.back() != path.front())
            return false;
        path = path.substr(1, path.size() - 2);
        return true;
    }
    // Reject option-like tokens instead of silently creating a file with a flag in its name.
    return path.compare(0, 2, "--") != 0 && path.find(" --") == std::string::npos &&
           path.find("\t--") == std::string::npos;
}

static bool parse_journal(const std::string &raw, Json &doc)
{
    doc = Json::parse(raw, nullptr, false);
    return field(doc, "entries").is_array() && number(doc, "next_seq");
}

bool AeCtl::read_journal(Json &doc, std::string &err, const std::string &command)
{
    std::string raw;
    if (!request(raw, command, {}, &err))
        return false;
    if (parse_journal(raw, doc))
        return true;
    err = "Invalid journal response";
    return false;
}

void AeCtl::log_command(std::istream &input)
{
    constexpr auto usage = "Usage: log [err|#id|module] [count] | log follow [err|#id|module] | log save <file_path> | log clear";
    std::string filter, second, extra;
    input >> filter;
    filter = lower(filter);
    if (filter == "save")
    {
        std::string path, raw;
        if (!read_output_path(input, path) || path.empty())
            return error("Usage: log save <file_path>");
        if (!request(raw, control::log))
            return;
        Json doc;
        if (!parse_journal(raw, doc))
            return error("Invalid journal response");
        return save_file(path, raw);
    }
    input >> second >> extra;
    if (!extra.empty())
        return error(usage);
    if (filter == "clear")
    {
        if (!second.empty())
            return error(usage);
        std::string reply;
        if (!request(reply, control::log_clear))
            return;
        if (reply == control::ok)
            ui_.line("Journal cleared");
        else
            error("Invalid log clear response");
        return;
    }

    const bool follow = filter == "follow";
    std::uint64_t limit = 50;
    if (follow)
        filter = lower(second);
    else if (second.empty() && parse_diag_decimal(filter, limit))
        filter.clear();
    if (!parse_journal_filter(filter) || (!follow && !second.empty() && !parse_diag_decimal(second, limit)) || !limit)
        return error(usage);

    Json doc;
    std::string err;
    if (!read_journal(doc, err))
        return error(err);
    JournalColumns follow_cols;
    render_journal(ui_, doc, filter, limit, false, follow ? &follow_cols : nullptr);
    if (!follow)
        return;

    WatchSession session;
    ui_.flush();
    while (session.wait(500, std::cin) != WatchAction::Stop)
    {
        const auto next = number(doc, "next_seq");
        if (!read_journal(doc, err, "log " + std::to_string(next - 1)))
            return error(err);
        const auto &entries = array_field(doc, "entries");
        if (entries.empty())
            continue;
        bool emitted = false;
        if (number(entries.front(), "seq") > next)
        {
            ui_.line(StyledText("  Journal gap (entries cleared or overwritten)", Style::Warn));
            emitted = true;
        }
        for (const auto &entry : entries)
        {
            if (!matches_journal_filter(entry, filter))
                continue;
            render_journal_stream_row(ui_, entry, follow_cols);
            emitted = true;
        }
        if (emitted)
            ui_.flush();
    }
}

bool AeCtl::render_to(UiWriter &target, Command command, const std::string &filter, std::uint64_t id,
                      std::string &err_out)
{
    try
    {
        if (command == Command::Devices)
        {
            render_devices(target, enumerate_devices());
            return true;
        }

        std::string raw;
        if (!request(raw, {}, {}, &err_out))
            return false;
        const DiagView view(raw);
        if (command == Command::Node && !filter.empty())
        {
            id = view.find_node(filter);
            if (!id)
            {
                err_out = "ENODE node name not found";
                return false;
            }
        }
        if (!render_view(target, view, command, filter, id))
        {
            err_out = "No node #" + std::to_string(id);
            return false;
        }
        if (command == Command::Node && &target == &ui_ && view.has_journal())
        {
            Json doc;
            if (!read_journal(doc, err_out))
                return false;
            render_journal(target, doc, "#" + std::to_string(id), 5, true);
        }
        return true;
    }
    catch (const Error &failure)
    {
        const auto *prefix = command == Command::Devices ? "Could not list hardware audio devices: " : "";
        err_out = prefix + terminal_text(failure.what());
        return false;
    }
}

void AeCtl::render(Command command, const std::string &filter, std::uint64_t id)
{
    std::string err;
    if (!render_to(ui_, command, filter, id, err))
        error(err);
}

void AeCtl::write_watch_header(UiWriter &target, const WatchFrame &frame)
{
    auto heading = StyledText("Watching  ", Style::Bold) + StyledText(frame.label, Style::Accent) +
                   StyledText("  every " + std::to_string(frame.interval_ms) + " ms  #" +
                                  std::to_string(frame.number),
                              Style::Dim);
    if (frame.paused)
        heading += "  " + StyledText("[PAUSED]", Style::Warn) +
                   StyledText("  (Space resume, q/Ctrl-C stop)", Style::Dim);
    else
        heading += StyledText("  (Space pause, q/Ctrl-C stop)", Style::Dim);
    target.line(heading);
    target.rule(target.width());
}

void AeCtl::dump(const std::string &path)
{
    std::string raw;
    if (!request(raw))
        return;
    if (path.empty())
    {
        ui_.raw(raw);
        return;
    }
    const auto dot = path.rfind('.');
    const auto ext = dot == std::string::npos ? std::string{} : lower(path.substr(dot));
    if (ext == ".svg")
    {
        try
        {
            raw = DiagView(raw).graph_svg();
        }
        catch (const std::exception &failure)
        {
            error("Could not render SVG: " + terminal_text(failure.what()));
            return;
        }
    }
    save_file(path, raw);
}

void AeCtl::save_file(const std::string &path, const std::string &data)
{
    std::ofstream file(path, std::ios::binary);
    file.write(data.data(), static_cast<std::streamsize>(data.size()));
    file.close();
    if (!file)
        error("Could not write " + terminal_text(path));
    else
        ui_.line("Wrote " + std::to_string(data.size()) + " bytes to " + terminal_text(path));
}

static void render_devices(UiWriter &ui, const std::vector<DeviceInfo> &devices)
{
    Table table({"DIRECTION", "DEVICE", "SELECTOR"});
    for (const auto &device : devices)
    {
        const auto *direction = device.capture && device.playback ? "Capture / Playback"
                              : device.capture ? "Capture" : "Playback";
        const auto dir_style = device.capture && device.playback ? Style::Accent
                             : device.capture ? Style::Warn : Style::Ok;
        table.add_row({StyledText(direction, dir_style),
                       device.description.empty() ? "-" : terminal_text(device.description),
                       terminal_text(device.name)});
    }
    table.render(ui, 0, false);
    if (devices.empty())
        ui.line("No hardware audio devices found.");
}

bool AeCtl::lookup(const std::string &name, NodeId &id)
{
    if (name.empty())
    {
        error("Expected a non-empty node name");
        return false;
    }
    std::string reply;
    if (!request(reply, control::find_request(name)))
        return false;
    id = parse_id_reply(reply);
    if (!id)
        error("Invalid find response");
    return static_cast<bool>(id);
}

Target AeCtl::read_target(std::istream &input, bool allow_port)
{
    input >> std::ws;
    const bool named = input.peek() == '@';
    if (named)
        input.get();
    std::string arg, suffix;
    if (named && input.peek() == '"')
    {
        if (!(input >> std::quoted(arg)))
            return {};
        if (input.peek() == ':')
            input >> suffix;
        else if (!input.eof() && !std::isspace(static_cast<unsigned char>(input.peek())))
            return {};
    }
    else
    {
        input >> arg;
        if (!named || allow_port)
        {
            const auto colon = named ? arg.rfind(':') : arg.find(':');
            if (colon != std::string::npos)
            {
                suffix = arg.substr(colon);
                arg.resize(colon);
            }
        }
    }
    std::size_t port = 0;
    if (!suffix.empty() && (!allow_port || !parse_diag_port(suffix.substr(1), port)))
        return {};
    if (named)
        return {{}, std::move(arg), port};
    return {parse_diag_node_id(strip_hash_prefix(arg)), {}, port};
}

void AeCtl::discard_edits()
{
    if (edits_)
    {
        edits_.reset();
        ui_.line(StyledText("Discarded pending changes.", Style::Warn));
    }
}

void AeCtl::commit_edits()
{
    std::string reply;
    if (!request(reply, edits_->request()))
    {
        if (!client_.port())
            error("Commit result unknown. Reconnect and check graph before retrying.");
        return;
    }
    edits_.reset();
    std::uint64_t plan;
    if (!parse_reply_number(reply, control::plan_prefix, plan))
        error("Invalid commit response. Check graph before retrying.");
    else
        ui_.line("Committed plan " + std::to_string(plan));
}

void AeCtl::edit_command(const CommandSpec &spec, std::istream &input)
{
    const bool link = spec.command == Command::Link;
    const bool pause = spec.command == Command::Pause;
    const auto from = link ? read_target(input, true) : Target{};
    const auto target = read_target(input, !pause);
    std::string state, extra;
    bool paused = false;
    if (pause)
        input >> state;
    if (!target || (link && !from) || (pause && !control::parse_switch(lower(state), paused)) || input >> extra)
    {
        error(std::string("Usage: ") + *spec.names.begin() + ' ' + spec.arguments);
        return;
    }
    try
    {
        if (!edits_)
        {
            std::string raw;
            if (!request(raw))
                return;
            edits_ = std::make_unique<GraphEdits>(raw);
        }
        const auto id = edits_->resolve(target.id, target.name);
        if (pause)
            edits_->pause(id, paused);
        else
        {
            const auto source = link ? edits_->resolve(from.id, from.name)[from.port] : NodeId{};
            edits_->set_input(id[target.port], source);
        }
        const auto count = edits_->size();
        ui_.line(count ? "Pending changes: " + std::to_string(count) : "No pending changes.");
    }
    catch (const Error &failure)
    {
        error(terminal_text(failure.what()));
    }
    if (edits_ && !edits_->size())
        edits_.reset();
}

void AeCtl::meter_command(Command command, std::istream &input)
{
    std::string arg, extra;
    if (command == Command::Meter)
    {
        input >> std::ws;
        if (input.peek() != 'r' && input.peek() != 'R')
        {
            const auto from = read_target(input, true);
            meter_attach(from, static_cast<bool>(input >> extra));
            return;
        }
        input >> arg;
        if (lower(arg) != "reset")
        {
            meter_attach({}, false);
            return;
        }
        arg.clear();
    }
    input >> arg;
    const bool has_extra = static_cast<bool>(input >> extra);
    if (command == Command::Unmeter)
        meter_detach(arg, has_extra);
    else
        meter_reset(arg, has_extra);
}

void AeCtl::meter_attach(const Target &from, bool has_extra)
{
    std::string reply;
    if (has_extra || !from)
    {
        error("Usage: meter <node_id>[:<output_port>] or meter reset <meter_id>");
        return;
    }
    if (request(reply, diag_verb(meter::attach, from.id) + ' ' + std::to_string(from.port), from.name))
    {
        if (const auto id = parse_id_reply(reply))
            ui_.line("Meter #" + std::to_string(id.node()) + " attached to " + from.label() + ':' +
                     std::to_string(from.port));
        else
            error("Invalid meter response");
    }
}

void AeCtl::meter_detach(const std::string &arg, bool has_extra)
{
    const auto lowered = lower(arg);
    const auto id = parse_diag_node_id(strip_hash_prefix(arg));
    if (has_extra || (!id && lowered != meter::all))
    {
        error("Usage: unmeter <meter_id>|all");
        return;
    }
    std::string reply;
    if (!request(reply, meter::detach_request(id)))
        return;
    std::uint64_t removed = 0;
    if (parse_reply_number(reply, meter::count_prefix, removed))
        ui_.line("Removed " + std::to_string(removed) + " meter(s)");
    else
        error("Invalid unmeter response");
}

void AeCtl::meter_reset(const std::string &arg, bool has_extra)
{
    const auto id = parse_diag_node_id(strip_hash_prefix(arg));
    if (has_extra || !id)
    {
        error("Usage: meter reset <meter_id>");
        return;
    }
    std::string reply;
    if (!request(reply, diag_verb(meter::reset, id)))
        return;
    if (reply == meter::ok)
        ui_.line(reply);
    else
        error("Invalid meter reset response");
}

bool AeCtl::send_control(const Target &target, const char *verb, const std::string &command)
{
    std::string reply;
    if (!request(reply, command, target.name))
        return false;
    if (reply == control::ok)
        return true;
    error(std::string("Invalid ") + verb + " response");
    return false;
}

void AeCtl::gain_command(std::istream &input)
{
    std::string value_text, extra;
    const auto target = read_target(input);
    input >> value_text >> extra;
    float gain = 0.0f;
    if (!target || value_text.empty() || !extra.empty() || !parse_gain_arg(value_text, gain))
    {
        error("Usage: gain <node_id> <linear|dB>");
        return;
    }
    if (!send_control(target, "gain", control::gain_request(gain, target.id)))
        return;
    auto line = StyledText("Matrix " + target.label() + " gain=" + format_gain(gain));
    if (gain == 0.0f)
        line += " " + styled_badge("MUTE", Style::Warn);
    ui_.line(std::move(line));
}

void AeCtl::port_mute_command(bool is_input, std::istream &input)
{
    const auto *verb = is_input ? control::imute : control::omute;
    const auto usage = std::string("Usage: ") + verb + " <node_id>[:<" + (is_input ? "input" : "output") +
                       "_port>] on|off";
    std::string state_text, extra;
    const auto target = read_target(input, true);
    input >> state_text >> extra;
    bool muted = false;
    if (!target || !control::parse_switch(lower(state_text), muted) || !extra.empty())
    {
        error(usage);
        return;
    }
    if (!send_control(target, verb, control::port_mute_request(verb, target.port, muted, target.id)))
        return;
    ui_.line("Node " + target.label() + (is_input ? " I[" : " O[") +
             std::to_string(target.port) + (muted ? "] muted" : "] unmuted"));
}

// Treat backslashes literally, including the leading pair of a UNC path.
static bool read_path(std::istream &input, std::string &path, bool optional = false)
{
    input >> std::ws;
    if (input.eof())
        return optional;
    if (input.peek() != '"')
        return static_cast<bool>(input >> path);
    input.get();
    if (!std::getline(input, path, '"') || input.eof() || path.empty())
        return false;
    const auto next = input.peek();
    return next == std::char_traits<char>::eof() || std::isspace(static_cast<unsigned char>(next));
}

void AeCtl::play_command(std::istream &input)
{
    constexpr auto usage = "Usage: play <player_id> <path> [repeat=<n>] [high] [gain=<linear|dB>]";
    const auto target = read_target(input);
    std::string path;
    if (!target || !read_path(input, path))
    {
        error(usage);
        return;
    }
    int repeat = 0;
    bool high_priority = false;
    float gain = 1.0f;
    bool has_repeat = false, has_high = false, has_gain = false;
    std::string option;
    while (input >> option)
    {
        const auto separator = option.find('=');
        const auto key = lower(option.substr(0, separator));
        const auto value = separator == std::string::npos ? "" : option.substr(separator + 1);
        if (key == "high" && !has_high &&
            control::parse_switch(separator == std::string::npos ? control::on : lower(value), high_priority))
            has_high = true;
        else if (key == "repeat" && !has_repeat && parse_diag_int(value, repeat))
            has_repeat = true;
        else if (key == "gain" && !has_gain && parse_gain_arg(value, gain) && gain >= 0.0f)
            has_gain = true;
        else
        {
            error(usage);
            return;
        }
    }
    if (!send_control(target, "play", control::play_request(repeat, high_priority, gain, path, target.id)))
        return;
    auto line = StyledText("Player " + target.label() + " playing " + terminal_text(path));
    if (repeat < 0)
        line += " repeat=loop";
    else if (repeat > 0)
        line += " repeat=" + std::to_string(repeat);
    if (high_priority)
        line += " " + styled_badge("HIGH", Style::Accent);
    if (gain != 1.0f)
        line += " gain=" + format_gain(gain);
    ui_.line(std::move(line));
}

void AeCtl::stop_play_command(std::istream &input)
{
    constexpr auto usage = "Usage: stop <player_id> [path]";
    const auto target = read_target(input);
    std::string path, extra;
    if (!target || !read_path(input, path, true) || (input >> extra))
    {
        error(usage);
        return;
    }
    if (!send_control(target, "stop", control::stop_play_request(path, target.id)))
        return;
    if (path.empty())
        ui_.line("Player " + target.label() + " stopped all voices");
    else
        ui_.line("Player " + target.label() + " stopped " + terminal_text(path));
}

const AeCtl::CommandSpec AeCtl::commands_[] = {
    {Command::Connect, {"connect", "c"}, "[ip:]<port>", "Connect to a diagnostics service", "Session"},
    {Command::Disconnect, {"disconnect", "dc"}, "", "Disconnect"},
    {Command::Devices, {"devices", "dev"}, "", "List local audio devices, even when disconnected", nullptr, true},
    {Command::Status, {"status", "st"}, "", "Show engine health, alerts and active voices", "Inspect", true},
    {Command::Net, {"net"}, "", "Show network audio and receive buffers", nullptr, true},
    {Command::Nodes, {"nodes", "ls"}, "[filter]", "List nodes (by type, net, in-plan, off-plan, paused, alerts)", nullptr, true},
    {Command::Find, {"find"}, "<name>", "Look up an ID. Targets accept @name or @\"name with spaces\""},
    {Command::Node, {"node", "n"}, "<id>", "Inspect one node", nullptr, true},
    {Command::Backends, {"backends", "b"}, "", "List bound and detached backends", nullptr, true},
    {Command::Graph, {"graph", "g"}, "", "Show execution order and routes", nullptr, true},
    {Command::Plan, {"plan"}, "", "Show published steps, buffer reuse and compile cost", nullptr, true},
    {Command::Watch, {"watch", "w"}, "[ms] <cmd>", "Refresh a view periodically (Space pause, q/Ctrl-C stop)"},
    {Command::Log, {"log", "lg"}, "[err|#id|module] [count]", "Show recent events (default 50), log follow or log clear"},
    {Command::Log, {"log save"}, "<file_path>", "Save the full journal as JSON"},
    {Command::Dump, {"dump"}, "[file_path]", "Print JSON or save a .json or .svg file"},
    {Command::Gain, {"gain"}, "<id> <value>", "Set Matrix gain (linear or dB)", "Control"},
    {Command::Imute, {"imute"}, "<id>[:port] on|off", "Mute or unmute a node input port"},
    {Command::Omute, {"omute"}, "<id>[:port] on|off", "Mute or unmute a node output port"},
    {Command::Play, {"play"}, "<id> <path> [repeat=<n>] [high] [gain=<v>]", "Play a server-side WAV file on a Player node"},
    {Command::StopPlay, {"stop", "stopplay"}, "<id> [path]", "Stop one or all voices on a Player node"},
    {Command::Link, {"link"}, "<from>[:port] <to>[:port]", "Stage a route to an empty input", "Graph edits"},
    {Command::Unlink, {"unlink"}, "<to>[:port]", "Stage removal of an input route"},
    {Command::Pause, {"pause"}, "<id> on|off", "Stage node pause or resume"},
    {Command::Diff, {"diff"}, "", "Show pending changes in this session"},
    {Command::Commit, {"commit"}, "", "Publish all pending changes together"},
    {Command::Discard, {"discard"}, "", "Drop pending changes in this session"},
    {Command::Meters, {"meters", "ms"}, "", "List attached meters and live levels", "Meters", true},
    {Command::Meter, {"meter", "m"}, "<id>[:port]", "Attach to an active F32P output"},
    {Command::Unmeter, {"unmeter", "um"}, "<id>|all", "Remove diagnostic meters"},
    {Command::MeterReset, {"meter reset", "mr"}, "<id>", "Clear peak hold and anomaly counters"},
    {Command::Clear, {"clear", "cls"}, "", "Clear the terminal in rich mode", "Shell"},
    {Command::Help, {"help", "?"}, "", "Show commands"},
    {Command::Quit, {"quit", "q", "exit"}, "", "Exit"}
};

void AeCtl::watch_command(std::istream &input)
{
    constexpr auto usage = "Usage: watch [interval_ms (100-60000)] <command>";
    std::string token;
    if (!(input >> token))
    {
        error(usage);
        return;
    }
    int interval_ms = 1000;
    std::uint64_t parsed_ms = 0;
    if (parse_diag_decimal(token, parsed_ms))
    {
        if (parsed_ms < 100 || parsed_ms > 60000 || !(input >> token))
        {
            error(usage);
            return;
        }
        interval_ms = static_cast<int>(parsed_ms);
    }

    const auto *spec = find_command(token);
    if (!spec || !spec->watchable)
    {
        std::string supported;
        for (const auto &entry : commands_)
        {
            if (!entry.watchable)
                continue;
            std::string name = *entry.names.begin();
            if (entry.command == Command::Node)
                name += ' ' + std::string(entry.arguments);
            append(supported, name, ", ");
        }
        error("Watch supports: " + supported);
        return;
    }

    const auto command = spec->command;
    std::string arg, extra;
    Target target;
    if (command == Command::Node)
    {
        target = read_target(input);
        arg = target.name;
        if (!target || input >> extra)
        {
            error("Usage: watch [interval_ms] node <id|@name>");
            return;
        }
    }
    else
    {
        input >> arg >> extra;
        if (command == Command::Nodes ? !extra.empty() : !arg.empty())
        {
            error("Unexpected arguments for watch " + token);
            return;
        }
    }

    WatchFrame frame{lower(token), interval_ms};
    if (command == Command::Node)
        frame.label += " " + target.label();
    else if (command == Command::Nodes && !arg.empty())
        frame.label += ' ' + terminal_text(arg);

    const bool fullscreen = ui_.mode() == UiMode::Rich && stdout_is_tty();
    WatchSession session;
    WatchScreen screen(std::cout);
    std::string last_body;
    bool pause_changed = false;
    for (;;)
    {
        const auto size = ui_.refresh_width();
        if (!frame.paused)
        {
            std::ostringstream body_buf;
            UiWriter body_ui(body_buf, ui_.mode(), ui_.width());
            std::string err;
            if (!render_to(body_ui, command, arg, target.id.node(), err))
            {
                screen.leave();
                error(err);
                return;
            }
            ++frame.number;
            last_body = body_buf.str();
        }

        if (fullscreen)
        {
            if (!frame.paused || pause_changed || screen.resized(size))
            {
                std::ostringstream header;
                UiWriter writer(header, ui_.mode(), ui_.width());
                write_watch_header(writer, frame);
                screen.present(header.str() + last_body, size);
            }
        }
        else if (!frame.paused)
        {
            if (ui_.mode() == UiMode::Rich)
                ui_.clear();
            else if (frame.number > 1)
            {
                ui_.blank();
                ui_.rule();
            }
            write_watch_header(ui_, frame);
            ui_.raw(last_body);
            ui_.flush();
        }

        const auto action = session.wait(frame.paused ? 100 : interval_ms, std::cin);
        if (action == WatchAction::Stop)
            break;
        pause_changed = action == WatchAction::TogglePause;
        if (pause_changed)
            frame.paused = !frame.paused;
    }

    if (fullscreen)
    {
        screen.leave();
        ui_.line(StyledText("Stopped watching " + frame.label + " (" + std::to_string(frame.number) +
                                (frame.number == 1 ? " frame)." : " frames)."),
                            Style::Dim));
        ui_.flush();
    }
}

void AeCtl::help()
{
    Table table(2);
    for (const auto &entry : commands_)
    {
        if (entry.section)
        {
            if (table.size())
                table.render(ui_, 2);
            ui_.section(entry.section);
            table = Table(2);
        }
        std::string syntax = *entry.names.begin();
        if (*entry.arguments)
            syntax += ' ' + std::string(entry.arguments);
        std::string aliases;
        for (auto name = entry.names.begin() + 1; name != entry.names.end(); ++name)
        {
            if (!aliases.empty())
                aliases += ", ";
            aliases += *name;
        }
        auto label = StyledText(syntax, Style::Accent);
        if (!aliases.empty())
            label += StyledText(" (" + aliases + ")", Style::Dim);
        table.add_row({std::move(label), entry.description});
    }
    table.render(ui_, 2);
}

const AeCtl::CommandSpec *AeCtl::find_command(const std::string &name)
{
    const auto lowered = lower(name);
    for (const auto &entry : commands_)
        for (const auto *spelling : entry.names)
            if (lowered == spelling)
                return &entry;
    return nullptr;
}

LineEditor::Completion AeCtl::complete(const std::string &prefix)
{
    LineEditor::Completion result;
    const auto first = prefix.find_first_not_of(" \t");
    const auto space = first == std::string::npos ? first : prefix.find_first_of(" \t", first);
    if (space == std::string::npos)
    {
        result.replace_from = first == std::string::npos ? prefix.size() : first;
        const auto token = lower(prefix.substr(result.replace_from));
        for (const auto &entry : commands_)
        {
            const std::string primary = *entry.names.begin();
            if (primary.find(' ') == std::string::npos && primary.compare(0, token.size(), token) == 0)
                result.candidates.push_back(primary);
        }
        return result;
    }

    const auto *spec = find_command(prefix.substr(first, space - first));
    if (!spec)
        return result;
    const auto cmd = spec->command;
    const auto arg_start = prefix.find_first_not_of(" \t", space);
    const std::string arg = arg_start == std::string::npos ? std::string{} : prefix.substr(arg_start);
    if (arg.find_first_of(" \t") != std::string::npos)
        return result;
    result.replace_from = arg_start == std::string::npos ? prefix.size() : arg_start;
    const auto needle = lower(arg);

    const auto add_match = [&](const char *option) {
        if (lower(option).compare(0, needle.size(), needle) == 0)
            result.candidates.emplace_back(option);
    };
    if (cmd == Command::Nodes)
    {
        for (const auto *option : {"net", "in-plan", "off-plan", "paused", "alerts", "Capture", "Playback", "Mixer",
                                   "Matrix", "Convert", "Nlms", "Player", "NetTx", "NetRx", "Meter"})
            add_match(option);
    }
    else if (cmd == Command::Meter)
        add_match("reset");
    else if (cmd == Command::Unmeter)
        add_match("all");
    else if (cmd == Command::Log)
    {
        for (const auto *option : {"err", "follow", "save", "clear"})
            add_match(option);
        for (const auto *module : journal_modules)
            add_match(module);
    }
    else if (cmd == Command::Watch)
    {
        for (const auto &entry : commands_)
            if (entry.watchable)
                add_match(*entry.names.begin());
    }
    return result;
}

bool AeCtl::dispatch(const std::string &line, bool interactive)
{
    std::istringstream input(line);
    std::string name, arg, extra;
    if (!(input >> name))
    {
        if (!interactive)
            error("Command must not be empty.");
        return true;
    }

    const auto *spec = find_command(name);
    if (!spec)
    {
        error("Unknown command: " + terminal_text(name) + ". Type help for commands.");
        return true;
    }
    const auto command = spec->command;
    const bool stage = command == Command::Link || command == Command::Unlink || command == Command::Pause;
    if (stage || command == Command::Diff || command == Command::Commit || command == Command::Discard)
    {
        if (!interactive)
            error("Graph edits require a single interactive session. Run ae-ctl without -c.");
        else if (stage)
            edit_command(*spec, input);
        else if (input >> extra)
            error("Unexpected arguments for " + name);
        else if (!edits_)
            ui_.line("No pending changes.");
        else if (command == Command::Diff)
            edits_->diff(ui_);
        else if (command == Command::Commit)
            commit_edits();
        else
            discard_edits();
        return true;
    }
    if (command == Command::Log)
    {
        log_command(input);
        return true;
    }
    if (command == Command::Dump)
    {
        if (read_output_path(input, arg))
            dump(arg);
        else
            error("Usage: dump [file_path]");
        return true;
    }
    if (command == Command::Watch)
    {
        watch_command(input);
        return true;
    }
    if (command == Command::Meter || command == Command::Unmeter || command == Command::MeterReset)
    {
        meter_command(command, input);
        return true;
    }
    if (command == Command::Gain)
    {
        gain_command(input);
        return true;
    }
    if (command == Command::Imute || command == Command::Omute)
    {
        port_mute_command(command == Command::Imute, input);
        return true;
    }
    if (command == Command::Play)
    {
        play_command(input);
        return true;
    }
    if (command == Command::StopPlay)
    {
        stop_play_command(input);
        return true;
    }

    if (command == Command::Find)
    {
        NodeId id;
        if (!(input >> std::quoted(arg)) || input >> extra)
            error("Usage: find <name> (quote names containing spaces)");
        else if (lookup(arg, id))
            ui_.line("#" + std::to_string(id.node()) + " " + terminal_text(arg));
        return true;
    }
    if (command == Command::Node)
    {
        const auto target = read_target(input);
        if (target && !(input >> extra))
            render(command, target.name, target.id.node());
        else
            error("Usage: node <id|@name>");
        return true;
    }

    input >> arg >> extra;
    if (command == Command::Connect)
    {
        std::string ip;
        std::uint16_t port;
        if (extra.empty() && parse_endpoint(arg, ip, port))
            connect(ip, port);
        else
            error("Usage: connect <port> or connect <ip>:<port> (1-65535)");
        return true;
    }

    if (command == Command::Nodes ? !extra.empty() : !arg.empty())
        error("Unexpected arguments for " + name);
    else if (command == Command::Quit)
        return false;
    else if (command == Command::Help)
        help();
    else if (command == Command::Disconnect)
    {
        if (client_.port())
        {
            client_.disconnect();
            discard_edits();
            ui_.line("Disconnected.");
        }
        else
            ui_.line(StyledText("Not connected.", Style::Dim));
    }
    else if (command == Command::Clear)
        ui_.clear();
    else
        render(command, arg);
    return true;
}

} // namespace

int main(int argc, char **argv)
{
    try
    {
        constexpr auto usage = "Usage: ae-ctl [-r|--rich|--color=auto|always|never] [-c|--cmd <command>] [[ip:]port]\n";
        UiMode mode = UiMode::Plain;
        std::string ip;
        std::uint16_t port = 0;
        bool show_help = false;
        bool has_cmd = false;
        std::string one_shot;
        for (int i = 1; i < argc; ++i)
        {
            const std::string arg = argv[i];
            if (arg == "-r" || arg == "--rich" || arg == "--color=always")
                mode = UiMode::Rich;
            else if (arg == "--color=never")
                mode = UiMode::Plain;
            else if (arg == "--color=auto")
            {
                const char *no_color = std::getenv("NO_COLOR");
                const bool disable = no_color && *no_color;
                mode = stdout_is_tty() && !disable ? UiMode::Rich : UiMode::Plain;
            }
            else if (arg == "-h" || arg == "--help")
                show_help = true;
            else if (arg == "-c" || arg == "--cmd")
            {
                if (has_cmd || i + 1 >= argc)
                {
                    std::cerr << usage;
                    return 1;
                }
                has_cmd = true;
                one_shot = argv[++i];
            }
            else if (port || !parse_endpoint(arg, ip, port))
            {
                std::cerr << usage;
                return 1;
            }
        }
#ifdef _WIN32
        if (mode == UiMode::Rich)
            configure_rich_console();
#endif
        if (show_help)
        {
            std::cout << usage;
            AeCtl(mode).help();
            return 0;
        }
#ifdef _WIN32
        // Preserve raw dump bytes when stdout goes to a pipe or file.
        const auto output = ::_fileno(stdout);
        if (output >= 0 && !::_isatty(output) && ::_setmode(output, _O_BINARY) == -1)
        {
            std::cerr << "ae-ctl: could not configure standard output\n";
            return 1;
        }
#endif
        AeCtl app(mode);
        if (has_cmd)
            return app.run_once(ip, port, one_shot);
        app.run(ip, port);
        return 0;
    }
    catch (const std::exception &error)
    {
        std::cerr << "ae-ctl: " << aereborn::terminal_text(error.what()) << '\n';
        return 1;
    }
}
