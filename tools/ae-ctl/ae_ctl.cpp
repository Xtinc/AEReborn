#include "ae_ctl.h"

#include "audio_plugins.h"
#include "diag_view.h"
#include <fstream>
#include <limits>
#include <sstream>
#include <utility>

using namespace aereborn;

static std::uint64_t parse_id(const std::string &text)
{
    std::uint64_t value = 0;
    for (const char ch : text)
    {
        if (ch < '0' || ch > '9')
            return 0;
        const auto digit = static_cast<unsigned>(ch - '0');
        if (value > (std::numeric_limits<std::uint64_t>::max() - digit) / 10)
            return 0;
        value = value * 10 + digit;
    }
    return value;
}

static std::uint16_t parse_port(const std::string &text)
{
    const auto port = parse_id(text);
    return port <= std::numeric_limits<std::uint16_t>::max() ? static_cast<std::uint16_t>(port) : 0;
}

AeCtl::AeCtl(std::istream &in, std::ostream &out, std::ostream &err) : in_(in), out_(out), err_(err)
{
}

int AeCtl::run(int argc, const char *const *argv, std::istream &in, std::ostream &out, std::ostream &err)
{
    const std::string argument = argc == 2 ? argv[1] : "";
    if (parse_command(argument) == Command::Devices)
        return list_devices(out, err);

    const auto initial_port = parse_port(argument);
    if (argc > 2 || (argc == 2 && initial_port == 0))
    {
        err << "Usage: ae-ctl [port] (1-65535)\n"
               "       ae-ctl devices | dev\n";
        return 1;
    }
    return AeCtl(in, out, err).run_shell(initial_port);
}

int AeCtl::run_shell(std::uint16_t initial_port)
{
    if (initial_port)
        connect(initial_port);
    std::string line;
    for (;;)
    {
        out_ << "ae";
        if (client_.port())
            out_ << ':' << client_.port();
        out_ << "> " << std::flush;
        if (!std::getline(in_, line) || !dispatch(line))
            return 0;
    }
}

bool AeCtl::fetch(std::string &raw)
{
    const auto port = client_.port();
    std::string detail;
    if (client_.dump(raw, detail))
        return true;
    if (port && !client_.port())
        err_ << "Disconnected from 127.0.0.1:" << port << ". ";
    err_ << (detail.empty() ? "diagnostics request failed" : terminal_text(detail)) << '\n';
    return false;
}

void AeCtl::connect(std::uint16_t port)
{
    std::string detail;
    if (!client_.connect(port, detail))
    {
        err_ << "Connect to 127.0.0.1:" << port << " failed: " << terminal_text(detail) << '\n';
        return;
    }
    render(Command::Summary);
}

void AeCtl::render(Command command, const std::string &filter, std::uint64_t id)
{
    std::string raw;
    if (!fetch(raw))
        return;
    try
    {
        const DiagView view(raw);
        switch (command)
        {
        case Command::Summary:  view.render_summary(out_); break;
        case Command::Status:   view.render_status(out_); break;
        case Command::Net:      view.render_net(out_); break;
        case Command::Nodes:    view.render_nodes(out_, filter); break;
        case Command::Backends: view.render_backends(out_); break;
        case Command::Graph:    view.render_graph(out_); break;
        case Command::Node:
            if (!view.render_node(out_, id))
                err_ << "No node #" << id << '\n';
            break;
        default: break;
        }
    }
    catch (const Error &error)
    {
        err_ << error.what() << '\n';
    }
}

void AeCtl::dump(const std::string &path)
{
    std::string raw;
    if (!fetch(raw))
        return;
    if (path.empty())
    {
        out_.write(raw.data(), static_cast<std::streamsize>(raw.size()));
        return;
    }
    std::ofstream file(path, std::ios::binary);
    file.write(raw.data(), static_cast<std::streamsize>(raw.size()));
    file.close();
    if (!file)
        err_ << "Could not write " << terminal_text(path) << '\n';
    else
        out_ << "Wrote " << raw.size() << " bytes to " << terminal_text(path) << '\n';
}

int AeCtl::list_devices(std::ostream &out, std::ostream &err)
{
    try
    {
        render_devices(out, enumerate_devices());
        return 0;
    }
    catch (const Error &error)
    {
        err << "Could not list hardware audio devices: " << terminal_text(error.what()) << '\n';
        return 1;
    }
}

void AeCtl::help() const
{
    out_ << "connect (c) <port>     Connect to a local diagnostics port\n"
            "disconnect (dc)        Disconnect\n"
            "status (st)            Show engine health, active voices, and network summary\n"
            "net (nt)               Show network audio and receive buffers\n"
            "nodes (ls) [type]      List nodes, optionally filtered by type\n"
            "node (n) <id>          Inspect one node\n"
            "backends (b)           List bound and detached backends\n"
            "devices (dev)          List local hardware audio devices\n"
            "graph (g)              Show execution order and routes\n"
            "dump [file_path]       Print or save the original JSON\n"
            "help (?)               Show commands\n"
            "quit (q, exit)         Exit\n";
}

AeCtl::Command AeCtl::parse_command(const std::string &name)
{
    static constexpr std::pair<const char *, Command> commands[] = {
        {"connect", Command::Connect}, {"c", Command::Connect},
        {"disconnect", Command::Disconnect}, {"dc", Command::Disconnect},
        {"help", Command::Help}, {"?", Command::Help},
        {"quit", Command::Quit}, {"q", Command::Quit}, {"exit", Command::Quit},
        {"dump", Command::Dump},
        {"status", Command::Status}, {"st", Command::Status},
        {"net", Command::Net}, {"nt", Command::Net},
        {"nodes", Command::Nodes}, {"ls", Command::Nodes},
        {"node", Command::Node}, {"n", Command::Node},
        {"backends", Command::Backends}, {"b", Command::Backends},
        {"devices", Command::Devices}, {"dev", Command::Devices},
        {"graph", Command::Graph}, {"g", Command::Graph}
    };
    for (const auto &entry : commands)
        if (name == entry.first)
            return entry.second;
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
        err_ << "Unknown command: " << terminal_text(name) << ". Type help for commands.\n";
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
                err_ << "Usage: dump [file_path]\n";
                return true;
            }
        }
        dump(arg);
        return true;
    }

    input >> arg >> extra;
    if (command == Command::Connect)
    {
        const auto port = parse_port(arg);
        if (port && extra.empty())
            connect(port);
        else
            err_ << "Usage: connect <port> (1-65535)\n";
        return true;
    }

    if (command == Command::Node)
    {
        const auto id = parse_id(arg);
        if (id && extra.empty())
            render(command, {}, id);
        else
            err_ << "Usage: node <id> (positive decimal node ID)\n";
        return true;
    }
    if (command == Command::Nodes ? !extra.empty() : !arg.empty())
        err_ << "Unexpected arguments for " << name << '\n';
    else if (command == Command::Quit)
        return false;
    else if (command == Command::Help)
        help();
    else if (command == Command::Disconnect)
        client_.disconnect();
    else if (command == Command::Devices)
        list_devices(out_, err_);
    else
        render(command, arg);
    return true;
}
