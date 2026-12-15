#include "app/audio_center.h"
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

NodeId create_onet(AudioCenter &center, std::uint8_t send_token, BandWidth bandwidth, std::size_t channels,
                   NetCodec codec)
{
    return center.commands.sync([&] {
        const auto spec = net_spec(bandwidth, channels);
        return center.net().create_tx(*center.graph, send_token, spec, codec);
    });
}

NodeId create_inet(AudioCenter &center, std::uint8_t recv_token, BandWidth bandwidth, std::size_t channels)
{
    return center.commands.sync([&] {
        const auto spec = net_spec(bandwidth, channels);
        return center.net().create_rx(*center.graph, recv_token, spec);
    });
}

RetCode add_net_destination(AudioCenter &center, NodeId sender, const NetDestination &dest)
{
    return center.status([&] {
        NetService::add_destination(*center.graph, sender, dest);
    });
}

RetCode remove_net_destination(AudioCenter &center, NodeId sender, const NetDestination &dest)
{
    return center.status([&] {
        NetService::remove_destination(*center.graph, sender, dest);
    });
}

RetCode clear_net_destinations(AudioCenter &center, NodeId sender)
{
    return center.status([&] {
        NetService::clear_destinations(*center.graph, sender);
    });
}

RetCode set_net_priority(AudioCenter &center, NodeId sender, bool high)
{
    return center.status([&] {
        NetService::set_high_priority(*center.graph, sender, high);
    });
}

RetCode set_net_muted(AudioCenter &center, NodeId receiver, const NetSourceId &source, bool muted)
{
    return center.status([&] {
        NetService::set_muted(*center.graph, receiver, source, muted);
    });
}

} // namespace aereborn
