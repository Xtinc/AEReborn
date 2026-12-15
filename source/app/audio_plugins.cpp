#include "app/audio_center.h"
#include "plugins/dsp_nodes.h"
#include <algorithm>
#include <cmath>
#include <utility>

namespace aereborn
{

namespace
{
std::size_t map_size(ae_map map)
{
    if (!map.inputs || !map.outputs || (!map.weights && map.inputs != map.outputs))
        throw Error(RetCode::EPARAM);
    if (map.outputs > std::vector<float>().max_size() / map.inputs)
        throw Error(RetCode::TOOLARGE);
    return map.inputs * map.outputs;
}
} // namespace

DeviceMap::DeviceMap(ae_map map) : inputs(map.inputs), outputs(map.outputs)
{
    const auto count = map_size(map);
    if (map.weights)
    {
        weights.assign(map.weights, map.weights + count);
        if (!std::all_of(weights.begin(), weights.end(), [](float w) { return std::isfinite(w); }))
            throw Error(RetCode::EPARAM);
    }
    else
    {
        weights.resize(count);
        for (std::size_t i = 0; i < inputs; ++i)
            weights[i * inputs + i] = 1.0f;
    }
}

NodeId create_idev(AudioCenter &center, DevConfig config)
{
    return center.commands.sync([&] {
        return center.devices->create_idev(*center.graph, std::move(config));
    });
}

NodeId create_odev(AudioCenter &center, DevConfig config)
{
    return center.commands.sync([&] {
        return center.devices->create_odev(*center.graph, std::move(config));
    });
}

void set_device_callback(AudioCenter &center, ae_device_callback callback, void *user_data)
{
    center.commands.sync([&] { center.devices->set_callback(callback, user_data); });
}

NodeId create_player(AudioCenter &center, BandWidth bandwidth, std::size_t channels)
{
    return center.commands.sync([&] {
        return center.player.create_player(*center.graph, bandwidth, channels);
    });
}

RetCode play(AudioCenter &center, NodeId player, const std::string &path, int repeat, bool high_priority, float gain)
{
    return center.status([&] {
        PlayerService::play(*center.graph, player, path, repeat, high_priority, gain);
    });
}

RetCode stop_play(AudioCenter &center, NodeId player, const std::string &path)
{
    return center.status([&] {
        PlayerService::stop_play(*center.graph, player, path);
    });
}

NodeId create_mixer(AudioCenter &center, BandWidth bandwidth, std::size_t channels, std::size_t inputs)
{
    return center.commands.sync([&] {
        return center.graph->add_node(std::make_unique<Mixer>(bandwidth, channels, inputs));
    });
}

NodeId create_matrix(AudioCenter &center, BandWidth bandwidth, ae_map map, float gain)
{
    const auto count = map_size(map);
    return center.commands.sync([&] {
        if (!map.weights)
            return center.graph->add_node(std::make_unique<Matrix>(bandwidth, map.inputs, gain));
        return center.graph->add_node(std::make_unique<Matrix>(
            bandwidth, map.inputs, map.outputs, View<const float>{map.weights, count}, gain));
    });
}

NodeId create_convert(AudioCenter &center, BandWidth from, BandWidth to, std::size_t channels)
{
    return center.commands.sync([&] {
        const PortSpec input{from, channels, SampleFormat::F32P};
        const PortSpec output{to, channels, SampleFormat::F32P};
        return center.graph->add_node(std::make_unique<Convert>(input, output));
    });
}

NodeId create_nlms(AudioCenter &center, BandWidth bandwidth, std::size_t channels, std::size_t filter_length)
{
    return center.commands.sync([&] {
        return center.graph->add_node(std::make_unique<Nlms>(bandwidth, channels, filter_length));
    });
}

RetCode set_gain(AudioCenter &center, NodeId matrix, float gain)
{
    return center.status([&] {
        center.graph->node<Matrix>(matrix).set_gain(gain);
    });
}

RetCode set_imute(AudioCenter &center, NodeId input, bool muted)
{
    return center.status([&] {
        center.graph->set_imute(input, muted);
    });
}

RetCode set_omute(AudioCenter &center, NodeId output, bool muted)
{
    return center.status([&] {
        center.graph->set_omute(output, muted);
    });
}

RetCode set_high_priority(AudioCenter &center, NodeId mixer_port, bool high)
{
    return center.status([&] {
        center.graph->node<Mixer>(mixer_port.base()).set_high_priority(mixer_port.port(), high);
    });
}

} // namespace aereborn
