#ifndef AEREBORN_AE_CTL_AE_CTL_H
#define AEREBORN_AE_CTL_AE_CTL_H

#include "diag_client.h"
#include "term_ui.h"
#include <cstdint>
#include <initializer_list>
#include <istream>
#include <ostream>
#include <string>

namespace aereborn
{

/// @brief Interactive loopback diagnostics shell.
class AeCtl
{
  public:
    /// @brief Run the shell or list local hardware audio devices according to the command-line arguments.
    static int run(int argc, const char *const *argv, std::istream &in, std::ostream &out, std::ostream &err,
                   void (*configure_output)(UiMode) = nullptr);

  private:
    enum class Command
    {
        Unknown, Connect, Disconnect, Help, Quit, Dump, Summary, Status, Net, Nodes, Node,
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

} // namespace aereborn

#endif // AEREBORN_AE_CTL_AE_CTL_H
