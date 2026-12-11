#include "app/diag_command_args.h"
#include "audio_plugins.h"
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

namespace
{

/// @brief Interactive loopback diagnostics shell.
class AeCtl
{
  public:
    /// @brief Run the shell or list local hardware audio devices according to the command-line arguments.
    static int run(int argc, const char *const *argv, std::istream &in, std::ostream &out, std::ostream &err);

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
    };
    static const CommandSpec commands_[];

    AeCtl(std::istream &in, std::ostream &out, std::ostream &err, UiMode mode);
    static Command parse_command(const std::string &name);
    int list_devices();
    int run_shell(std::uint16_t initial_port);
    bool dispatch(const std::string &line);
    bool request(std::string &reply, const std::string &control = {});
    void meter_command(Command command, std::istream &input);
    void meter_attach(const std::string &arg, bool has_extra);
    void meter_detach(const std::string &arg, bool has_extra);
    void meter_reset(const std::string &arg, bool has_extra);
    template <class Render> void with_view(Render render);
    void render(Command command, const std::string &filter = {}, std::uint64_t id = 0);
    void connect(std::uint16_t port);
    void dump(const std::string &path);
    void help();
    void error(const std::string &message);

    std::istream &in_;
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

AeCtl::AeCtl(std::istream &in, std::ostream &out, std::ostream &err, UiMode mode) : in_(in), ui_(out, mode), err_ui_(err, mode)
{
}

int AeCtl::run(int argc, const char *const *argv, std::istream &in, std::ostream &out, std::ostream &err)
{
#ifdef _WIN32
    // Preserve raw dump bytes when stdout goes to a pipe or file.
    const auto output = ::_fileno(stdout);
    if (output >= 0 && !::_isatty(output) && ::_setmode(output, _O_BINARY) == -1)
    {
        err << "ae-ctl: could not configure standard output\n";
        return 1;
    }
#endif
    auto mode = UiMode::Plain;
    std::string argument;
    std::size_t positionals = 0;
    for (int i = 1; i < argc; ++i)
    {
        const std::string option = argv[i];
        if (option == "-r" || option == "--rich")
            mode = UiMode::Rich;
        else
        {
            ++positionals;
            argument = option;
        }
    }
    const bool devices = parse_command(argument) == Command::Devices;
    const auto initial_port = parse_port(argument);
    if (positionals > 1 || (positionals && !devices && !initial_port))
    {
        err << "Usage: ae-ctl [-r|--rich] [port] (1-65535)\n"
               "       ae-ctl [-r|--rich] devices | dev\n";
        return 1;
    }
#ifdef _WIN32
    configure_output(mode);
#endif
    AeCtl shell(in, out, err, mode);
    return devices ? shell.list_devices() : shell.run_shell(initial_port);
}

int AeCtl::run_shell(std::uint16_t initial_port)
{
    if (initial_port)
        connect(initial_port);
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
        if (!std::getline(in_, line) || !dispatch(line))
            return 0;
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

template <class Render> void AeCtl::with_view(Render render)
{
    std::string raw;
    if (!request(raw))
        return;
    try
    {
        const DiagView view(raw);
        render(view);
    }
    catch (const Error &failure)
    {
        error(terminal_text(failure.what()));
    }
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
    with_view([this](const DiagView &view) { view.render_summary(ui_); });
}

void AeCtl::render(Command command, const std::string &filter, std::uint64_t id)
{
    with_view([&](const DiagView &view) {
        switch (command)
        {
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
    });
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

int AeCtl::list_devices()
{
    try
    {
        render_devices(ui_, enumerate_devices());
        return 0;
    }
    catch (const Error &failure)
    {
        error("Could not list hardware audio devices: " + terminal_text(failure.what()));
        return 1;
    }
}

bool reply_number(const std::string &reply, const std::string &prefix, std::uint64_t &value)
{
    return reply.compare(0, prefix.size(), prefix) == 0 && parse_diag_decimal(reply.substr(prefix.size()), value);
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
    if (request(reply, "meter " + std::to_string(from.node()) + ' ' + std::to_string(port)))
    {
        std::uint64_t id = 0;
        if (reply_number(reply, "id=", id) && NodeId::make(id))
            ui_.line("Meter #" + std::to_string(id) + " attached to #" + std::to_string(from.node()) + ':' +
                     std::to_string(port));
        else
            error("Invalid meter response");
    }
}

void AeCtl::meter_detach(const std::string &arg, bool has_extra)
{
    const auto id = parse_diag_node_id(arg);
    if (has_extra || (!id && arg != "all"))
    {
        error("Usage: unmeter <meter_id>|all");
        return;
    }
    std::string reply;
    if (!request(reply, "unmeter " + (id ? std::to_string(id.node()) : "all")))
        return;
    std::uint64_t removed = 0;
    if (reply_number(reply, "removed=", removed))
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
    if (!request(reply, "meter-reset " + std::to_string(id.node())))
        return;
    if (reply == "ok")
        ui_.line("ok");
    else
        error("Invalid meter reset response");
}

const AeCtl::CommandSpec AeCtl::commands_[] = {
    {Command::Connect, {"connect", "c"}, "<port>", "Connect to a local diagnostics port"},
    {Command::Disconnect, {"disconnect", "dc"}, "", "Disconnect"},
    {Command::Status, {"status", "st"}, "", "Show engine health, active voices, and network summary"},
    {Command::Net, {"net"}, "", "Show network audio and receive buffers"},
    {Command::Nodes, {"nodes", "ls"}, "[type]", "List nodes, optionally filtered by type"},
    {Command::Node, {"node", "n"}, "<id>", "Inspect one node"},
    {Command::Backends, {"backends", "b"}, "", "List bound and detached backends"},
    {Command::Devices, {"devices", "dev"}, "", "List local hardware audio devices"},
    {Command::Graph, {"graph", "g"}, "", "Show execution order and routes"},
    {Command::Meter, {"meter", "m"}, "<id>[:port]", "Attach a meter to an active F32P output"},
    {Command::Unmeter, {"unmeter", "um"}, "<id>|all", "Remove diagnostic meters"},
    {Command::MeterReset, {"meter reset", "mr"}, "<id>", "Clear peak hold and anomaly counters"},
    {Command::Dump, {"dump"}, "[file_path]", "Print or save the original JSON"},
    {Command::Clear, {"clear", "cls"}, "", "Clear the terminal in rich mode"},
    {Command::Help, {"help", "?"}, "", "Show commands"},
    {Command::Quit, {"quit", "q", "exit"}, "", "Exit"}
};

void AeCtl::help()
{
    Table table(2);
    for (const auto &entry : commands_)
    {
        auto name = entry.names.begin();
        std::string syntax(*name++);
        if (name != entry.names.end())
        {
            syntax += " (";
            for (; name != entry.names.end(); ++name)
            {
                if (name != entry.names.begin() + 1)
                    syntax += ", ";
                syntax += *name;
            }
            syntax += ')';
        }
        if (*entry.arguments)
            syntax += ' ' + std::string(entry.arguments);
        table.add_row({syntax, entry.description});
    }
    table.render(ui_, 0, false);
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
        return AeCtl::run(argc, argv, std::cin, std::cout, std::cerr);
    }
    catch (const std::exception &error)
    {
        std::cerr << "ae-ctl: " << aereborn::terminal_text(error.what()) << '\n';
        return 1;
    }
}
