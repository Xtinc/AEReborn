#ifndef AEREBORN_NET_IP_ADDRESS_H
#define AEREBORN_NET_IP_ADDRESS_H

#include <asio/ip/address_v4.hpp>
#include <string>

namespace aereborn
{

inline bool parse_ipv4(const std::string &ip, asio::ip::address_v4 &address) noexcept
{
    if (ip.empty() || ip.find('\0') != std::string::npos)
        return false;
    asio::error_code error;
    address = asio::ip::make_address_v4(ip, error);
    return !error;
}

inline bool valid_source_ipv4(const std::string &ip, const char *wildcard = "") noexcept
{
    asio::ip::address_v4 address;
    return ip == wildcard || parse_ipv4(ip, address);
}

inline bool is_unicast(const asio::ip::address_v4 &address) noexcept
{
    return !address.is_unspecified() && !address.is_multicast() && address != asio::ip::address_v4::broadcast();
}

} // namespace aereborn

#endif
