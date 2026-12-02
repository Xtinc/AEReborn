#ifndef AEREBORN_AE_CTL_AE_CTL_H
#define AEREBORN_AE_CTL_AE_CTL_H

#include "diag_client.h"
#include <cstdint>
#include <istream>
#include <ostream>
#include <string>

namespace aereborn
{

/// @brief Parse a decimal port in the range 1 to 65535. Return zero on failure.
std::uint16_t parse_port(const std::string &text);

/// @brief Interactive loopback diagnostics shell.
class AeCtl
{
  public:
    AeCtl(std::istream &in, std::ostream &out, std::ostream &err);
    /// @brief Read commands until exit or EOF, optionally connecting before the first prompt.
    int run(std::uint16_t initial_port = 0);

  private:
    enum class Command { Unknown, Connect, Disconnect, Help, Quit, Dump, Summary, Status, Net, Nodes, Node, Backends, Graph };

    bool dispatch(const std::string &line);
    bool fetch(std::string &raw);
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
