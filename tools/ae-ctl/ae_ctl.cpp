#include "diag/diag_commands.h"
#include "aereborn_cpp.h"
#include "diag_client.h"
#include "diag_view.h"
#include "term_ui.h"
#include <cstdint>
#include <exception>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <cstdio>
#include <fcntl.h>
#include <io.h>
#include <windows.h>

static void configure_output(aereborn::UiMode mode)
{
    if (mode != aereborn::UiMode::Rich)
        return;
    for (const auto target : {STD_OUTPUT_HANDLE, STD_ERROR_HANDLE})
    {
        const auto handle = ::GetStdHandle(target);
        DWORD flags = 0;
        if (::GetConsoleMode(handle, &flags))
            ::SetConsoleMode(handle, flags | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    }
    ::SetConsoleOutputCP(CP_UTF8);
}
#endif

using namespace aereborn;
namespace meter = aereborn::meter_command;

namespace
{

/// @brief Interactive loopback diagnostics shell.
class AeCtl
{
  public:
    explicit AeCtl(UiMode mode) : ui_(std::cout, mode), err_ui_(std::cerr, mode) {}
    void run(std::uint16_t initial_port);
    void help();

  private:
    enum class Command
    {
        Unknown, Connect, Disconnect, Help, Quit, Dump, Status, Net, Nodes, Node,
        Backends, Graph, Devices, Meter, Unmeter, MeterReset, Clear
    };

    struct CommandSpec
    {
        Command command;
        std::initializer_list<const char *> names;
        const char *arguments;
        const char *description;
        const char *section = nullptr;
    };
    static const CommandSpec commands_[];

    static Command parse_command(const std::string &name);
    void list_devices();
    bool dispatch(const std::string &line);
    bool request(std::string &reply, const std::string &control = {});
    void meter_command(Command command, std::istream &input);
    void meter_attach(const std::string &arg, bool has_extra);
    void meter_detach(const std::string &arg, bool has_extra);
    void meter_reset(const std::string &arg, bool has_extra);
    void render(Command command, const std::string &filter = {}, std::uint64_t id = 0);
    void connect(std::uint16_t port);
    void dump(const std::string &path);
    void error(const std::string &message);

    UiWriter ui_;
    UiWriter err_ui_;
    DiagClient client_;
};

std::uint64_t parse_id(const std::string &text)
{
    std::uint64_t value = 0;
    return parse_diag_decimal(text, value) ? value : 0;
}

std::uint16_t parse_port(const std::string &text)
{
    const auto port = parse_id(text);
    return port <= std::numeric_limits<std::uint16_t>::max() ? static_cast<std::uint16_t>(port) : 0;
}

void AeCtl::run(std::uint16_t initial_port)
{
    if (initial_port)
        connect(initial_port);
    else
    {
        ui_.line(StyledText("AEReborn diagnostics", Style::Bold));
        ui_.line("Use connect <port> to inspect an engine, devices to list local audio devices, or help.");
    }
    std::string line;
    for (;;)
    {
        if (ui_.has_content() || err_ui_.has_content())
        {
            ui_.blank();
            ui_.rule();
        }
        const auto port = client_.port();
        auto prompt = port ? StyledText("ae:" + std::to_string(port) + '>', Style::Accent)
                           : StyledText("ae>", Style::Dim);
        prompt += " ";
        ui_.write_inline(prompt);
        ui_.flush();
        ui_.begin_page();
        err_ui_.begin_page();
        if (!std::getline(std::cin, line) || !dispatch(line))
            return;
    }
}

void AeCtl::error(const std::string &message)
{
    err_ui_.line(StyledText(message, Style::Error));
    err_ui_.flush();
}

bool AeCtl::request(std::string &reply, const std::string &control)
{
    const auto port = client_.port();
    std::string detail;
    const auto result = control.empty() ? client_.dump(reply, detail) : client_.exec(control, reply, detail);
    if (result)
        return true;
    const auto disconnected = port && !client_.port() ? "Disconnected from 127.0.0.1:" + std::to_string(port) + ". " : "";
    error(disconnected + (detail.empty() ? "diagnostics request failed" : terminal_text(detail)));
    return false;
}

void AeCtl::connect(std::uint16_t port)
{
    std::string detail;
    if (!client_.connect(port, detail))
    {
        error("Connect to 127.0.0.1:" + std::to_string(port) + " failed: " + terminal_text(detail));
        return;
    }
    ui_.line("Connected 127.0.0.1:" + std::to_string(port));
    render(Command::Connect);
}

void AeCtl::render(Command command, const std::string &filter, std::uint64_t id)
{
    std::string raw;
    if (!request(raw))
        return;
    try
    {
        const DiagView view(raw);
        switch (command)
        {
        case Command::Connect:
            view.render_summary(ui_);
            ui_.line(StyledText("Try status, nodes, node <id>, graph or help.", Style::Dim));
            break;
        case Command::Status:   view.render_status(ui_); break;
        case Command::Net:      view.render_net(ui_); break;
        case Command::Nodes:    view.render_nodes(ui_, filter); break;
        case Command::Backends: view.render_backends(ui_); break;
        case Command::Graph:    view.render_graph(ui_); break;
        case Command::Node:
            if (!view.render_node(ui_, id))
                error("No node #" + std::to_string(id));
            break;
        default: break;
        }
    }
    catch (const Error &failure)
    {
        error(terminal_text(failure.what()));
    }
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
    std::ofstream file(path, std::ios::binary);
    file.write(raw.data(), static_cast<std::streamsize>(raw.size()));
    file.close();
    if (!file)
        error("Could not write " + terminal_text(path));
    else
        ui_.line("Wrote " + std::to_string(raw.size()) + " bytes to " + terminal_text(path));
}

void render_devices(UiWriter &ui, const std::vector<DeviceInfo> &devices)
{
    Table table({"DIRECTION", "DEVICE", "SELECTOR"});
    for (const auto &device : devices)
    {
        const auto *direction = device.capture && device.playback ? "Capture / Playback"
                              : device.capture ? "Capture" : "Playback";
        table.add_row({direction, device.description.empty() ? "-" : terminal_text(device.description),
                              terminal_text(device.name)});
    }
    table.render(ui, 0, false);
    if (devices.empty())
        ui.line("No hardware audio devices found.");
}

void AeCtl::list_devices()
{
    try
    {
        render_devices(ui_, enumerate_devices());
    }
    catch (const Error &failure)
    {
        error("Could not list hardware audio devices: " + terminal_text(failure.what()));
    }
}

void AeCtl::meter_command(Command command, std::istream &input)
{
    std::string arg, extra;
    input >> arg;
    if (command == Command::Meter && arg == "reset")
    {
        command = Command::MeterReset;
        input >> arg;
    }
    const bool has_extra = static_cast<bool>(input >> extra);
    switch (command)
    {
    case Command::Meter: meter_attach(arg, has_extra); break;
    case Command::Unmeter: meter_detach(arg, has_extra); break;
    case Command::MeterReset: meter_reset(arg, has_extra); break;
    default: break;
    }
}

void AeCtl::meter_attach(const std::string &arg, bool has_extra)
{
    std::string reply;
    const auto colon = arg.find(':');
    const auto from = parse_diag_node_id(arg.substr(0, colon));
    std::size_t port = 0;
    if (has_extra || !from ||
        (colon != std::string::npos && !parse_diag_output_port(arg.substr(colon + 1), port)))
    {
        error("Usage: meter <node_id>[:<output_port>] or meter reset <meter_id>");
        return;
    }
    if (request(reply, meter::attach_request(from[port])))
    {
        std::uint64_t id = 0;
        if (meter::reply_number(reply, meter::id_prefix, id) && NodeId::make(id))
            ui_.line("Meter #" + std::to_string(id) + " attached to #" + std::to_string(from.node()) + ':' +
                     std::to_string(port));
        else
            error("Invalid meter response");
    }
}

void AeCtl::meter_detach(const std::string &arg, bool has_extra)
{
    const auto id = parse_diag_node_id(arg);
    if (has_extra || (!id && arg != meter::all))
    {
        error("Usage: unmeter <meter_id>|all");
        return;
    }
    std::string reply;
    if (!request(reply, meter::detach_request(id)))
        return;
    std::uint64_t removed = 0;
    if (meter::reply_number(reply, meter::count_prefix, removed))
        ui_.line("Removed " + std::to_string(removed) + " meter(s)");
    else
        error("Invalid unmeter response");
}

void AeCtl::meter_reset(const std::string &arg, bool has_extra)
{
    const auto id = parse_diag_node_id(arg);
    if (has_extra || !id)
    {
        error("Usage: meter reset <meter_id>");
        return;
    }
    std::string reply;
    if (!request(reply, meter::request(meter::reset, id)))
        return;
    if (reply == meter::ok)
        ui_.line(reply);
    else
        error("Invalid meter reset response");
}

const AeCtl::CommandSpec AeCtl::commands_[] = {
    {Command::Connect, {"connect", "c"}, "<port>", "Connect to a local diagnostics port", "Session"},
    {Command::Disconnect, {"disconnect", "dc"}, "", "Disconnect"},
    {Command::Devices, {"devices", "dev"}, "", "List local audio devices, even when disconnected"},
    {Command::Status, {"status", "st"}, "", "Show engine health, alerts and active voices", "Inspect"},
    {Command::Net, {"net"}, "", "Show network audio and receive buffers"},
    {Command::Nodes, {"nodes", "ls"}, "[type]", "List nodes, optionally filtered by type"},
    {Command::Node, {"node", "n"}, "<id>", "Inspect one node"},
    {Command::Backends, {"backends", "b"}, "", "List bound and detached backends"},
    {Command::Graph, {"graph", "g"}, "", "Show execution order and routes"},
    {Command::Dump, {"dump"}, "[file_path]", "Print or save the original JSON"},
    {Command::Meter, {"meter", "m"}, "<id>[:port]", "Attach to an active F32P output", "Meters"},
    {Command::Unmeter, {"unmeter", "um"}, "<id>|all", "Remove diagnostic meters"},
    {Command::MeterReset, {"meter reset", "mr"}, "<id>", "Clear peak hold and anomaly counters"},
    {Command::Clear, {"clear", "cls"}, "", "Clear the terminal in rich mode", "Shell"},
    {Command::Help, {"help", "?"}, "", "Show commands"},
    {Command::Quit, {"quit", "q", "exit"}, "", "Exit"}
};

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

AeCtl::Command AeCtl::parse_command(const std::string &name)
{
    for (const auto &entry : commands_)
        for (const auto *spelling : entry.names)
            if (name == spelling)
                return entry.command;
    return Command::Unknown;
}

bool AeCtl::dispatch(const std::string &line)
{
    std::istringstream input(line);
    std::string name, arg, extra;
    if (!(input >> name))
        return true;

    const auto command = parse_command(name);
    if (command == Command::Unknown)
    {
        error("Unknown command: " + terminal_text(name) + ". Type help for commands.");
        return true;
    }
    if (command == Command::Dump)
    {
        std::getline(input >> std::ws, arg);
        if (!arg.empty())
        {
            arg.resize(arg.find_last_not_of(" \t\r\n") + 1);
            if (arg.size() >= 2 && (arg.front() == '"' || arg.front() == '\'') && arg.back() == arg.front())
                arg = arg.substr(1, arg.size() - 2);
            if (arg.empty())
            {
                error("Usage: dump [file_path]");
                return true;
            }
        }
        dump(arg);
        return true;
    }
    if (command == Command::Meter || command == Command::Unmeter || command == Command::MeterReset)
    {
        meter_command(command, input);
        return true;
    }

    input >> arg >> extra;
    if (command == Command::Connect)
    {
        const auto port = parse_port(arg);
        if (port && extra.empty())
            connect(port);
        else
            error("Usage: connect <port> (1-65535)");
        return true;
    }

    if (command == Command::Node)
    {
        const auto id = parse_id(arg);
        if (id && extra.empty())
            render(command, {}, id);
        else
            error("Usage: node <id> (positive decimal node ID)");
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
        client_.disconnect();
        ui_.line("Disconnected.");
    }
    else if (command == Command::Clear)
        ui_.clear();
    else if (command == Command::Devices)
        list_devices();
    else
        render(command, arg);
    return true;
}

} // namespace

int main(int argc, char **argv)
{
    try
    {
        constexpr auto usage = "Usage: ae-ctl [-r|--rich] [port]\n";
        UiMode mode = UiMode::Plain;
        std::uint16_t port = 0;
        for (int i = 1; i < argc; ++i)
        {
            const std::string arg = argv[i];
            if (arg == "-r" || arg == "--rich")
                mode = UiMode::Rich;
            else if (arg == "--help" && argc == 2)
            {
                std::cout << usage;
                AeCtl(mode).help();
                return 0;
            }
            else
            {
                const auto parsed = parse_port(arg);
                if (port || !parsed)
                {
                    std::cerr << usage;
                    return 1;
                }
                port = parsed;
            }
        }
#ifdef _WIN32
        // Preserve raw dump bytes when stdout goes to a pipe or file.
        const auto output = ::_fileno(stdout);
        if (output >= 0 && !::_isatty(output) && ::_setmode(output, _O_BINARY) == -1)
        {
            std::cerr << "ae-ctl: could not configure standard output\n";
            return 1;
        }
        configure_output(mode);
#endif
        AeCtl(mode).run(port);
        return 0;
    }
    catch (const std::exception &error)
    {
        std::cerr << "ae-ctl: " << aereborn::terminal_text(error.what()) << '\n';
        return 1;
    }
}
