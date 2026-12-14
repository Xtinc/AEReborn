#include "aereborn_cpp.h"
#include "center_access.h"
#include "net_service.h"

namespace
{
using namespace aereborn;

PortSpec net_spec(BandWidth bandwidth, std::size_t channels)
{
    if (!is_bandwidth(bandwidth) || channels == 0 || channels > net_max_channels)
        throw Error(RetCode::EPARAM);
    return {bandwidth, channels, SampleFormat::F32P};
}

} // namespace

namespace aereborn
{

std::uint16_t configure_network(AudioCenter &center, std::uint16_t listen_port, const std::string &session_ip)
{
    return CenterAccess::sync(center, [&](auto &state) { return state.configure_net(listen_port, session_ip); });
}

NodeId create_onet(AudioCenter &center, std::uint8_t send_token, BandWidth bandwidth, std::size_t channels,
                   NetCodec codec, const std::string &name)
{
    return CenterAccess::sync(center, [&](auto &state) {
        const auto spec = net_spec(bandwidth, channels);
        return state.net().create_tx(*state.graph, send_token, spec, codec, name);
    });
}

NodeId create_inet(AudioCenter &center, std::uint8_t recv_token, BandWidth bandwidth, std::size_t channels,
                   const std::string &name)
{
    return CenterAccess::sync(center, [&](auto &state) {
        const auto spec = net_spec(bandwidth, channels);
        return state.net().create_rx(*state.graph, recv_token, spec, name);
    });
}

RetCode add_net_destination(AudioCenter &center, NodeId sender, const NetDestination &dest)
{
    return CenterAccess::status(center, [&](auto &state) {
        NetService::add_destination(*state.graph, sender, dest);
    });
}

RetCode remove_net_destination(AudioCenter &center, NodeId sender, const NetDestination &dest)
{
    return CenterAccess::status(center, [&](auto &state) {
        NetService::remove_destination(*state.graph, sender, dest);
    });
}

RetCode clear_net_destinations(AudioCenter &center, NodeId sender)
{
    return CenterAccess::status(center, [&](auto &state) {
        NetService::clear_destinations(*state.graph, sender);
    });
}

RetCode set_net_priority(AudioCenter &center, NodeId sender, bool high)
{
    return CenterAccess::status(center, [&](auto &state) {
        NetService::set_high_priority(*state.graph, sender, high);
    });
}

RetCode set_net_muted(AudioCenter &center, NodeId receiver, const NetSourceId &source, bool muted)
{
    return CenterAccess::status(center, [&](auto &state) {
        NetService::set_muted(*state.graph, receiver, source, muted);
    });
}

} // namespace aereborn
