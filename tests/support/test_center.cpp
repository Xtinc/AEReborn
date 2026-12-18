#include "test_center.h"
#include "app/net_service.h"

using namespace aereborn;

std::uint16_t TestCenter::configure_network(std::uint16_t port, const std::string &ip)
{
    return commands.sync([&] { return AudioCenter::configure_network(port, ip); });
}

void TestCenter::set_name(NodeId node, const std::string &name)
{
    commands.sync([&] { graph->set_name(node, name); });
}

NodeId TestCenter::find_node(const std::string &name) const
{
    return commands.sync([&] { return graph->lookup(name); });
}

PortSpec TestCenter::output_spec(NodeId port) const
{
    return commands.sync([&] { return graph->output_spec(port); });
}

void TestCenter::connect(NodeId from, NodeId to)
{
    commands.sync([&] { graph->connect(from, to); });
}

void TestCenter::disconnect(NodeId to)
{
    commands.sync([&] { graph->disconnect(to); });
}

void TestCenter::remove(NodeId node)
{
    commands.sync([&] { graph->remove(node); });
}

void TestCenter::commit()
{
    commands.sync([&] { graph->commit(); });
}

void TestCenter::start()
{
    commands.sync([&] { graph->start(); });
}

void TestCenter::stop() noexcept
{
    commands.sync([&]() noexcept { graph->stop(); });
}

void TestCenter::set_paused(NodeId node, bool paused)
{
    commands.sync([&] { graph->set_paused(node, paused); });
}

namespace aereborn
{

NodeId create_iwav(TestCenter &center, const std::string &path, int repeat)
{
    return center.commands.sync([&] { return io::create_iwav(*center.graph, path, repeat); });
}

NodeId create_owav(TestCenter &center, const std::string &path, PortSpec spec, std::chrono::seconds segment_duration)
{
    return center.commands.sync([&] { return io::create_owav(*center.graph, path, spec, segment_duration); });
}

NodeId create_icallback(TestCenter &center, PortSpec spec, ae_icallback callback, void *user_data, std::size_t frames)
{
    return center.commands.sync([&] { return io::create_icallback(*center.graph, spec, callback, user_data, frames); });
}

NodeId create_ocallback(TestCenter &center, PortSpec spec, ae_ocallback callback, void *user_data, std::size_t frames)
{
    return center.commands.sync([&] { return io::create_ocallback(*center.graph, spec, callback, user_data, frames); });
}

NodeId create_ipush(TestCenter &center, PortSpec spec)
{
    return center.commands.sync([&] { return io::create_ipush(*center.graph, spec); });
}

NodeId create_opull(TestCenter &center, PortSpec spec)
{
    return center.commands.sync([&] { return io::create_opull(*center.graph, spec); });
}

NodeId create_idev(TestCenter &center, DevConfig config)
{
    return center.commands.sync([&] {
        return center.devices->create_idev(*center.graph, std::move(config));
    });
}

NodeId create_odev(TestCenter &center, DevConfig config)
{
    return center.commands.sync([&] {
        return center.devices->create_odev(*center.graph, std::move(config));
    });
}

void set_device_callback(TestCenter &center, ae_device_callback callback, void *user_data)
{
    center.commands.sync([&] { center.devices->set_callback(callback, user_data); });
}

NodeId create_player(TestCenter &center, BandWidth bandwidth, std::size_t channels)
{
    return center.commands.sync([&] {
        return center.player.create_player(*center.graph, bandwidth, channels);
    });
}

RetCode play(TestCenter &center, NodeId player, const std::string &path, int repeat, bool high_priority, float gain)
{
    return center.control([&] { PlayerService::play(*center.graph, player, path, repeat, high_priority, gain); });
}

RetCode stop_play(TestCenter &center, NodeId player, const std::string &path)
{
    return center.control([&] { PlayerService::stop_play(*center.graph, player, path); });
}

NodeId create_mixer(TestCenter &center, BandWidth bandwidth, std::size_t channels, std::size_t inputs)
{
    return add_test_node<Mixer>(center, bandwidth, channels, inputs);
}

NodeId create_matrix(TestCenter &center, BandWidth bandwidth, ae_map map, float gain)
{
    return add_test_node<Matrix>(center, bandwidth, map, gain);
}

NodeId create_convert(TestCenter &center, BandWidth from, BandWidth to, std::size_t channels)
{
    return add_test_node<Convert>(center, from, to, channels);
}

NodeId create_nlms(TestCenter &center, BandWidth bandwidth, std::size_t channels, std::size_t filter_length)
{
    return add_test_node<Nlms>(center, bandwidth, channels, filter_length);
}

RetCode set_gain(TestCenter &center, NodeId matrix, float gain)
{
    return center.control([&] { center.graph->set_gain(matrix, gain); });
}

RetCode set_imute(TestCenter &center, NodeId input, bool muted)
{
    return center.control([&] { center.graph->set_imute(input, muted); });
}

RetCode set_omute(TestCenter &center, NodeId output, bool muted)
{
    return center.control([&] { center.graph->set_omute(output, muted); });
}

RetCode set_high_priority(TestCenter &center, NodeId mixer_port, bool high)
{
    return center.control([&] { center.graph->set_high_priority(mixer_port, high); });
}

NodeId create_onet(TestCenter &center, std::uint8_t send_token, BandWidth bandwidth, std::size_t channels,
                   NetCodec codec)
{
    return center.commands.sync([&] { return center.create_onet(send_token, bandwidth, channels, codec); });
}

NodeId create_inet(TestCenter &center, std::uint8_t recv_token, BandWidth bandwidth, std::size_t channels)
{
    return center.commands.sync([&] { return center.create_inet(recv_token, bandwidth, channels); });
}

RetCode add_net_destination(TestCenter &center, NodeId sender, const NetDestination &dest)
{
    return center.control([&] { NetService::add_destination(*center.graph, sender, dest); });
}

RetCode remove_net_destination(TestCenter &center, NodeId sender, const NetDestination &dest)
{
    return center.control([&] { NetService::remove_destination(*center.graph, sender, dest); });
}

RetCode clear_net_destinations(TestCenter &center, NodeId sender)
{
    return center.control([&] { NetService::clear_destinations(*center.graph, sender); });
}

RetCode set_net_priority(TestCenter &center, NodeId sender, bool high)
{
    return center.control([&] { NetService::set_high_priority(*center.graph, sender, high); });
}

RetCode set_net_muted(TestCenter &center, NodeId receiver, const NetSourceId &source, bool muted)
{
    return center.control([&] { NetService::set_muted(*center.graph, receiver, source, muted); });
}

} // namespace aereborn
