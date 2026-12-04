#ifndef AEREBORN_AE_CTL_AE_CTL_H
#define AEREBORN_AE_CTL_AE_CTL_H

#include "diag_client.h"
#include <cstdint>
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
    static int run(int argc, const char *const *argv, std::istream &in, std::ostream &out, std::ostream &err);

  private:
    enum class Command
    {
        Unknown, Connect, Disconnect, Help, Quit, Dump, Summary, Status, Net, Nodes, Node,
        Backends, Graph, Devices, Meter, Unmeter, MeterReset
    };

    AeCtl(std::istream &in, std::ostream &out, std::ostream &err);
    static Command parse_command(const std::string &name);
    static int list_devices(std::ostream &out, std::ostream &err);
    int run_shell(std::uint16_t initial_port);
    bool dispatch(const std::string &line);
    bool request(std::string &reply, const std::string &control = {});
    void meter_command(Command command, std::istream &input);
    void render(Command command, const std::string &filter = {}, std::uint64_t id = 0);
    void connect(std::uint16_t port);
    void dump(const std::string &path);
    void help() const;

    std::istream &in_;
    std::ostream &out_;
    std::ostream &err_;
    DiagClient client_;
};

} // namespace aereborn

#endif // AEREBORN_AE_CTL_AE_CTL_H
