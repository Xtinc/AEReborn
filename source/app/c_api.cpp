#include "aereborn.h"
#include "c_api.h"
#include "audio_center.h"
#include "audio_io.h"
#include "net_service.h"
#include "plugins/dsp_nodes.h"
#include "plugins/user_dsp.h"
#include "backend/backend.h"

using namespace aereborn;

struct ae_center final : AudioCenter
{
    using AudioCenter::AudioCenter;
};

namespace
{

template <class Fn> ae_status control(const ae_center *audio, Fn fn) noexcept
{
    if (!audio)
        return AE_EPARAM;
    if (UserDsp::on_worker())
        return AE_BUSY;
    return audio->control(fn);
}

template <class Fn> ae_status create_node(ae_center *audio, ae_node *out, Fn fn) noexcept
{
    if (!out)
        return AE_EPARAM;
    return control(audio, [&] { *out = fn().raw; });
}

BandWidth bandwidth(uint32_t rate)
{
    return rate ? BandWidth(rate) : default_pcm.bandwidth;
}

size_t channel_count(size_t channels)
{
    return channels ? channels : default_pcm.channels;
}

PortSpec pcm(ae_spec spec)
{
    return {bandwidth(spec.rate), channel_count(spec.channels),
            spec.format ? SampleFormat(spec.format) : default_pcm.format};
}

DevConfig device_config(const ae_dev_config *config)
{
    DevConfig result;
    if (!config)
        return result;
    result.name = optional(config->name);
    result.bandwidth = bandwidth(config->rate);
    result.channels = config->channels;
    result.flags = DevFlags(config->flags);
    if (config->primary_map)
        result.primary_map = DeviceMap(*config->primary_map);
    if (config->secondary_map)
        result.secondary_map = DeviceMap(*config->secondary_map);
    result.format = SampleFormat(config->format);
    return result;
}

} // namespace

extern "C" {

const char *ae_strerror(ae_status status)
{
    return RetCode(RetCode::Code(status)).what();
}

ae_status ae_create(const char *diag_ip, uint16_t diag_port, uint32_t period_ms, ae_center **out)
{
    if (!out)
        return AE_EPARAM;
    return guarded([&] {
        *out = new ae_center(optional(diag_ip), diag_port, period_ms ? BlockPeriod(period_ms) : BlockPeriod::INR_10MS);
        return RetCode::OK;
    });
}

void ae_destroy(ae_center *audio)
{
    if (!UserDsp::on_worker())
        delete audio;
}

uint16_t ae_diag_port(const ae_center *audio)
{
    return audio ? audio->diag_port() : 0;
}

ae_status ae_start(ae_center *audio)
{
    return control(audio, [&] { audio->graph->start(); });
}

void ae_stop(ae_center *audio)
{
    control(audio, [&] { audio->graph->stop(); });
}

ae_status ae_commit(ae_center *audio)
{
    return control(audio, [&] { audio->graph->commit(); });
}

ae_status ae_set_name(ae_center *audio, ae_node node, const char *name)
{
    return control(audio, [&] { audio->graph->set_name({node}, optional(name)); });
}

ae_status ae_find_node(const ae_center *audio, const char *name, ae_node *out)
{
    if (!name || !out)
        return AE_EPARAM;
    return control(audio, [&] { *out = audio->graph->lookup(name).raw; });
}

ae_status ae_output_spec(const ae_center *audio, ae_node output, ae_spec *out)
{
    if (!out)
        return AE_EPARAM;
    return control(audio, [&] { *out = describe(audio->graph->output_spec({output})); });
}

ae_status ae_connect(ae_center *audio, ae_node from, ae_node to)
{
    return control(audio, [&] { audio->graph->connect({from}, {to}); });
}

ae_status ae_disconnect(ae_center *audio, ae_node input)
{
    return control(audio, [&] { audio->graph->disconnect({input}); });
}

ae_status ae_remove(ae_center *audio, ae_node node)
{
    return control(audio, [&] { audio->graph->remove({node}); });
}

ae_status ae_set_paused(ae_center *audio, ae_node node, bool paused)
{
    return control(audio, [&] { audio->graph->set_paused({node}, paused); });
}

ae_status ae_create_mixer(ae_center *audio, uint32_t rate, size_t channels, size_t inputs, ae_node *out)
{
    return create_node(audio, out, [&] {
        const auto ports = inputs ? inputs : Mixer::default_inputs;
        return audio->graph->add_node(std::make_unique<Mixer>(bandwidth(rate), channel_count(channels), ports));
    });
}

ae_status ae_create_matrix(ae_center *audio, uint32_t rate, const ae_map *map, float gain, ae_node *out)
{
    if (!map)
        return ae_create_gain(audio, rate, 0, gain, out);
    return create_node(audio, out, [&] {
        return audio->graph->add_node(std::make_unique<Matrix>(bandwidth(rate), *map, gain));
    });
}

ae_status ae_create_gain(ae_center *audio, uint32_t rate, size_t channels, float gain, ae_node *out)
{
    return create_node(audio, out, [&] {
        return audio->graph->add_node(std::make_unique<Matrix>(bandwidth(rate), channel_count(channels), gain));
    });
}

ae_status ae_create_delay(ae_center *audio, uint32_t delay_ms, ae_node *out)
{
    return create_node(audio, out, [&] { return audio->graph->add_node(std::make_unique<Delay>(delay_ms)); });
}

ae_status ae_create_convert(ae_center *audio, uint32_t from_rate, uint32_t to_rate, size_t channels, ae_node *out)
{
    return create_node(audio, out, [&] {
        return audio->graph->add_node(std::make_unique<Convert>(
            bandwidth(from_rate), bandwidth(to_rate), channel_count(channels)));
    });
}

ae_status ae_create_nlms(ae_center *audio, uint32_t rate, size_t channels, size_t filter_length, ae_node *out)
{
    return create_node(audio, out, [&] {
        const auto taps = filter_length ? filter_length : Nlms::default_taps;
        return audio->graph->add_node(std::make_unique<Nlms>(bandwidth(rate), channel_count(channels), taps));
    });
}

ae_status ae_create_dsp(ae_center *audio, const char *name, uint32_t rate, size_t input_channels,
                        size_t output_channels, uint32_t format, uint32_t period_multiplier,
                        ae_dsp_callback callback, void *user, ae_node *out)
{
    return create_node(audio, out, [&] {
        return io::create_dsp(*audio->graph, required(name), pcm({rate, input_channels, format}),
                              channel_count(output_channels), period_multiplier, callback, user);
    });
}

ae_status ae_set_gain(ae_center *audio, ae_node matrix, float gain)
{
    return control(audio, [&] { audio->graph->set_gain({matrix}, gain); });
}

ae_status ae_set_imute(ae_center *audio, ae_node input, bool muted)
{
    return control(audio, [&] { audio->graph->set_imute({input}, muted); });
}

ae_status ae_set_omute(ae_center *audio, ae_node output, bool muted)
{
    return control(audio, [&] { audio->graph->set_omute({output}, muted); });
}

ae_status ae_set_high_priority(ae_center *audio, ae_node input, bool high)
{
    return control(audio, [&] { audio->graph->set_high_priority({input}, high); });
}

ae_status ae_create_idev(ae_center *audio, const ae_dev_config *config, ae_node *out)
{
    return create_node(audio, out, [&] {
        return audio->devices->create_idev(*audio->graph, device_config(config));
    });
}

ae_status ae_create_odev(ae_center *audio, const ae_dev_config *config, ae_node *out)
{
    return create_node(audio, out, [&] {
        return audio->devices->create_odev(*audio->graph, device_config(config));
    });
}

ae_status ae_enumerate_devices(ae_device_visitor visit, void *user)
{
    if (!visit)
        return AE_EPARAM;
    return guarded([&] {
        for (const auto &device : enumerate_devices())
            visit(device.name.c_str(), device.description.c_str(), device.capture, device.playback, user);
        return RetCode::OK;
    });
}

ae_status ae_set_device_callback(ae_center *audio, ae_device_callback callback, void *user)
{
    return control(audio, [&] {
        audio->devices->set_callback(callback, user);
    });
}

ae_status ae_create_ipush(ae_center *audio, ae_spec spec, ae_node *out)
{
    return create_node(audio, out, [&] { return io::create_ipush(*audio->graph, pcm(spec)); });
}

ae_status ae_create_opull(ae_center *audio, ae_spec spec, ae_node *out)
{
    return create_node(audio, out, [&] { return io::create_opull(*audio->graph, pcm(spec)); });
}

size_t ae_push(ae_center *audio, ae_node node, const void *data, size_t frames)
{
    return audio ? io::push(*audio->graph, {node}, data, frames) : 0;
}

size_t ae_pull(ae_center *audio, ae_node node, void *data, size_t frames)
{
    return audio ? io::pull(*audio->graph, {node}, data, frames) : 0;
}

ae_status ae_create_icallback(ae_center *audio, ae_spec spec, ae_icallback callback, void *user,
                              size_t batch, ae_node *out)
{
    return create_node(audio, out, [&] {
        return io::create_icallback(*audio->graph, pcm(spec), callback, user, batch);
    });
}

ae_status ae_create_ocallback(ae_center *audio, ae_spec spec, ae_ocallback callback, void *user,
                              size_t batch, ae_node *out)
{
    return create_node(audio, out, [&] {
        return io::create_ocallback(*audio->graph, pcm(spec), callback, user, batch);
    });
}

ae_status ae_create_iwav(ae_center *audio, const char *path, int repeat, ae_node *out)
{
    return create_node(audio, out, [&] {
        return io::create_iwav(*audio->graph, required(path), repeat);
    });
}

ae_status ae_create_owav(ae_center *audio, const char *path, ae_spec spec, uint32_t segment_seconds, ae_node *out)
{
    return create_node(audio, out, [&] {
        return io::create_owav(*audio->graph, required(path), pcm(spec), std::chrono::seconds(segment_seconds));
    });
}

ae_status ae_create_player(ae_center *audio, uint32_t rate, size_t channels, ae_node *out)
{
    return create_node(audio, out, [&] {
        return audio->player.create_player(*audio->graph, bandwidth(rate), channel_count(channels));
    });
}

ae_status ae_play(ae_center *audio, ae_node player, const char *path, int repeat, bool high, float gain)
{
    return control(audio, [&] {
        PlayerService::play(*audio->graph, {player}, required(path), repeat, high, gain);
    });
}

ae_status ae_stop_play(ae_center *audio, ae_node player, const char *path)
{
    return control(audio, [&] {
        PlayerService::stop_play(*audio->graph, {player}, optional(path));
    });
}

ae_status ae_configure_network(ae_center *audio, const char *session_ip, uint16_t port, uint16_t *bound_port)
{
    return control(audio, [&] {
        const auto bound = audio->configure_network(port, required(session_ip));
        if (bound_port)
            *bound_port = bound;
    });
}

ae_status ae_create_onet(ae_center *audio, uint8_t token, uint32_t rate, size_t channels, uint8_t codec, ae_node *out)
{
    return create_node(audio, out, [&] {
        return audio->create_onet(token, bandwidth(rate), channel_count(channels), NetCodec(codec));
    });
}

ae_status ae_create_inet(ae_center *audio, uint8_t token, uint32_t rate, size_t channels, ae_node *out)
{
    return create_node(audio, out, [&] {
        return audio->create_inet(token, bandwidth(rate), channel_count(channels));
    });
}

ae_status ae_add_net_destination(ae_center *audio, ae_node sender, ae_net_destination dest)
{
    return control(audio, [&] { NetService::add_destination(*audio->graph, {sender}, dest); });
}

ae_status ae_remove_net_destination(ae_center *audio, ae_node sender, ae_net_destination dest)
{
    return control(audio, [&] { NetService::remove_destination(*audio->graph, {sender}, dest); });
}

ae_status ae_clear_net_destinations(ae_center *audio, ae_node sender)
{
    return control(audio, [&] { NetService::clear_destinations(*audio->graph, {sender}); });
}

ae_status ae_set_net_priority(ae_center *audio, ae_node sender, bool high)
{
    return control(audio, [&] { NetService::set_high_priority(*audio->graph, {sender}, high); });
}

} // extern "C"
