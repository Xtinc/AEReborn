#include "aereborn_cpp.h"
#include "center_access.h"
#include "plugins/dsp_nodes.h"

namespace aereborn
{

NodeId create_idev(AudioCenter &center, const DevConfig &config)
{
    return CenterAccess::sync(center, [&](auto &state) {
        return state.devices->create_idev(*state.graph, config);
    });
}

NodeId create_odev(AudioCenter &center, const DevConfig &config)
{
    return CenterAccess::sync(center, [&](auto &state) {
        return state.devices->create_odev(*state.graph, config);
    });
}

void set_device_callback(AudioCenter &center, DeviceNotifyCallback callback, void *user_data)
{
    CenterAccess::sync(center, [&](auto &state) { state.devices->set_callback(callback, user_data); });
}

NodeId create_player(AudioCenter &center, BandWidth bandwidth, std::size_t channels, const std::string &name)
{
    return CenterAccess::sync(center, [&](auto &state) {
        return state.player.create_player(*state.graph, bandwidth, channels, name);
    });
}

RetCode play(AudioCenter &center, NodeId player, const std::string &path, int repeat, bool high_priority, float gain)
{
    return CenterAccess::status(center, [&](auto &state) {
        state.player.play(*state.graph, player, path, repeat, high_priority, gain);
    });
}

RetCode stop_play(AudioCenter &center, NodeId player, const std::string &path)
{
    return CenterAccess::status(center, [&](auto &state) {
        state.player.stop_play(*state.graph, player, path);
    });
}

NodeId create_mixer(AudioCenter &center, BandWidth bandwidth, std::size_t channels, std::size_t inputs,
                    const std::string &name)
{
    return CenterAccess::sync(center, [&](auto &state) {
        return state.graph->add_node(std::make_unique<Mixer>(bandwidth, channels, inputs), name);
    });
}

NodeId create_matrix(AudioCenter &center, BandWidth bandwidth, const ChannelMap &map, float gain,
                     const std::string &name)
{
    return CenterAccess::sync(center, [&](auto &state) {
        const auto &coefficients = map.coefficients();
        return state.graph->add_node(std::make_unique<Matrix>(
            bandwidth, map.input_channels(), map.output_channels(),
            View<const float>{coefficients.data(), coefficients.size()}, gain), name);
    });
}

NodeId create_convert(AudioCenter &center, BandWidth from, BandWidth to, std::size_t channels,
                      const std::string &name)
{
    return CenterAccess::sync(center, [&](auto &state) {
        const PortSpec input{from, channels, SampleFormat::F32P};
        const PortSpec output{to, channels, SampleFormat::F32P};
        return state.graph->add_node(std::make_unique<Convert>(input, output), name);
    });
}

NodeId create_nlms(AudioCenter &center, BandWidth bandwidth, std::size_t channels, std::size_t filter_length,
                   const std::string &name)
{
    return CenterAccess::sync(center, [&](auto &state) {
        return state.graph->add_node(std::make_unique<Nlms>(bandwidth, channels, filter_length), name);
    });
}

RetCode set_gain(AudioCenter &center, NodeId matrix, float gain)
{
    return CenterAccess::status(center, [&](CenterAccess::State &state) {
        state.graph->node<Matrix>(matrix).set_gain(gain);
    });
}

RetCode set_imute(AudioCenter &center, NodeId input, bool muted)
{
    return CenterAccess::status(center, [&](CenterAccess::State &state) {
        state.graph->set_imute(input, muted);
    });
}

RetCode set_omute(AudioCenter &center, NodeId output, bool muted)
{
    return CenterAccess::status(center, [&](CenterAccess::State &state) {
        state.graph->set_omute(output, muted);
    });
}

RetCode set_high_priority(AudioCenter &center, NodeId mixer_port, bool high)
{
    return CenterAccess::status(center, [&](CenterAccess::State &state) {
        state.graph->node<Mixer>(mixer_port.base()).set_high_priority(mixer_port.port(), high);
    });
}

} // namespace aereborn
