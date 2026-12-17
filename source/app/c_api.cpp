#include "aereborn.h"
#include "app/audio_center.h"
#include "audio_io.h"
#include "net_service.h"
#include "plugins/dsp_nodes.h"
#include "backend/backend.h"

using namespace aereborn;

struct ae_center final : AudioCenter
{
    using AudioCenter::AudioCenter;
};

namespace
{

static_assert(AE_OK == int32_t(RetCode::OK) && AE_TIMEOUT == int32_t(RetCode::TIMEOUT) &&
              AE_CANCELLED == int32_t(RetCode::CANCELLED) && AE_EOS == int32_t(RetCode::EOS) &&
              AE_DEVLOST == int32_t(RetCode::DEVLOST) && AE_CYCLE == int32_t(RetCode::CYCLE) &&
              AE_DUPLICATE == int32_t(RetCode::DUPLICATE) && AE_TOOLARGE == int32_t(RetCode::TOOLARGE) &&
              AE_INVFMT == int32_t(RetCode::INVFMT) && AE_IOFAILED == int32_t(RetCode::IOFAILED) &&
              AE_ECONN == int32_t(RetCode::ECONN) && AE_ENODE == int32_t(RetCode::ENODE) &&
              AE_INPUTBUSY == int32_t(RetCode::INPUTBUSY) && AE_BUSY == int32_t(RetCode::BUSY) &&
              AE_ESTATE == int32_t(RetCode::ESTATE) && AE_ETYPE == int32_t(RetCode::ETYPE) &&
              AE_EPORT == int32_t(RetCode::EPORT) && AE_EPARAM == int32_t(RetCode::EPARAM) &&
              AE_FAILED == int32_t(RetCode::FAILED),
              "C status codes must match RetCode::Code");
static_assert(AE_F32P == uint32_t(SampleFormat::F32P) && AE_S16LE == uint32_t(SampleFormat::S16LE) &&
              AE_S24_3LE == uint32_t(SampleFormat::S24_3LE) && AE_S24LE == uint32_t(SampleFormat::S24LE) &&
              AE_S32LE == uint32_t(SampleFormat::S32LE) && AE_F32LE == uint32_t(SampleFormat::F32LE),
              "C PCM formats must match SampleFormat");
static_assert(AE_PCM == uint8_t(NetCodec::Pcm) && AE_OPUS == uint8_t(NetCodec::Opus), "C codec mismatch");
static_assert(AE_RECOVERSOFT == uint32_t(DevFlags::RECOVERSOFT) && AE_RECOVERHARD == uint32_t(DevFlags::RECOVERHARD) &&
              AE_MEMCPY == uint32_t(DevFlags::MEMCPY) && AE_HOTPLUG == uint32_t(DevFlags::HOTPLUG), "C flag mismatch");

static_assert(AE_PORT_AUTO == NodeId::auto_port, "C automatic port mismatch");

template <class Center, class Fn> ae_status control(Center *audio, Fn fn) noexcept
{
    if (!audio)
        return AE_EPARAM;
    return guarded([&] {
        audio->commands.sync([&] { fn(*audio); });
        return RetCode::OK;
    });
}

template <class Fn> ae_status create_node(ae_center *audio, ae_node *out, Fn fn) noexcept
{
    if (!out)
        return AE_EPARAM;
    return control(audio, [&](AudioCenter &center) { *out = fn(center).raw; });
}

BandWidth bandwidth(uint32_t rate)
{
    return rate ? BandWidth(rate) : BandWidth::Full;
}

size_t channel_count(size_t channels)
{
    return channels ? channels : 2;
}

PortSpec pcm(ae_spec spec)
{
    return {bandwidth(spec.rate), channel_count(spec.channels),
            spec.format ? SampleFormat(spec.format) : SampleFormat::S16LE};
}

DevConfig device_config(const ae_dev_config *config)
{
    DevConfig result;
    if (!config)
        return result;
    if (config->name)
        result.name = config->name;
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

const char *optional(const char *value) noexcept
{
    return value ? value : "";
}

const char *required(const char *value)
{
    if (!value)
        throw Error(RetCode::EPARAM);
    return value;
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
    delete audio;
}

uint16_t ae_diag_port(const ae_center *audio)
{
    return audio ? audio->diag_port() : 0;
}

ae_status ae_start(ae_center *audio)
{
    return control(audio, [](AudioCenter &a) { a.graph->start(); });
}

void ae_stop(ae_center *audio)
{
    control(audio, [](AudioCenter &a) { a.graph->stop(); });
}

ae_status ae_commit(ae_center *audio)
{
    return control(audio, [](AudioCenter &a) { a.graph->commit(); });
}

ae_status ae_set_name(ae_center *audio, ae_node node, const char *name)
{
    return control(audio, [&](AudioCenter &a) { a.graph->set_name({node}, optional(name)); });
}

ae_status ae_find_node(const ae_center *audio, const char *name, ae_node *out)
{
    if (!name || !out)
        return AE_EPARAM;
    return control(audio, [&](const AudioCenter &a) { *out = a.graph->lookup(name).raw; });
}

ae_status ae_output_spec(const ae_center *audio, ae_node output, ae_spec *out)
{
    if (!out)
        return AE_EPARAM;
    return control(audio, [&](const AudioCenter &a) { *out = describe(a.graph->output_spec({output})); });
}

ae_status ae_connect(ae_center *audio, ae_node from, ae_node to)
{
    return control(audio, [&](AudioCenter &a) { a.graph->connect({from}, {to}); });
}

ae_status ae_disconnect(ae_center *audio, ae_node input)
{
    return control(audio, [&](AudioCenter &a) { a.graph->disconnect({input}); });
}

ae_status ae_remove(ae_center *audio, ae_node node)
{
    return control(audio, [&](AudioCenter &a) { a.graph->remove({node}); });
}

ae_status ae_set_paused(ae_center *audio, ae_node node, bool paused)
{
    return control(audio, [&](AudioCenter &a) { a.graph->set_paused({node}, paused); });
}

ae_status ae_create_mixer(ae_center *audio, uint32_t rate, size_t channels, size_t inputs, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) {
        return a.graph->add_node(std::make_unique<Mixer>(bandwidth(rate), channel_count(channels), inputs ? inputs : 8));
    });
}

ae_status ae_create_matrix(ae_center *audio, uint32_t rate, const ae_map *map, float gain, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) {
        const auto layout = map ? *map : ae_map{2, 2, nullptr};
        return a.graph->add_node(std::make_unique<Matrix>(bandwidth(rate), layout, gain));
    });
}

ae_status ae_create_gain(ae_center *audio, uint32_t rate, size_t channels, float gain, ae_node *out)
{
    const auto count = channel_count(channels);
    const ae_map identity{count, count, nullptr};
    return ae_create_matrix(audio, rate, &identity, gain, out);
}

ae_status ae_create_convert(ae_center *audio, uint32_t from_rate, uint32_t to_rate, size_t channels, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) {
        const auto count = channel_count(channels);
        const PortSpec input{bandwidth(from_rate), count, SampleFormat::F32P};
        const PortSpec output{bandwidth(to_rate), count, SampleFormat::F32P};
        return a.graph->add_node(std::make_unique<Convert>(input, output));
    });
}

ae_status ae_create_nlms(ae_center *audio, uint32_t rate, size_t channels, size_t filter_length, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) {
        const auto taps = filter_length ? filter_length : Nlms::default_taps;
        return a.graph->add_node(std::make_unique<Nlms>(bandwidth(rate), channel_count(channels), taps));
    });
}

ae_status ae_set_gain(ae_center *audio, ae_node matrix, float gain)
{
    return control(audio, [&](AudioCenter &a) {
        a.graph->node<Matrix>({matrix}).set_gain(gain);
    });
}

ae_status ae_set_imute(ae_center *audio, ae_node input, bool muted)
{
    return control(audio, [&](AudioCenter &a) { a.graph->set_imute({input}, muted); });
}

ae_status ae_set_omute(ae_center *audio, ae_node output, bool muted)
{
    return control(audio, [&](AudioCenter &a) { a.graph->set_omute({output}, muted); });
}

ae_status ae_set_high_priority(ae_center *audio, ae_node input, bool high)
{
    return control(audio, [&](AudioCenter &a) {
        const NodeId port{input};
        a.graph->node<Mixer>(port.base()).set_high_priority(port.port(), high);
    });
}

ae_status ae_create_idev(ae_center *audio, const ae_dev_config *config, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) {
        return a.devices->create_idev(*a.graph, device_config(config));
    });
}

ae_status ae_create_odev(ae_center *audio, const ae_dev_config *config, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) {
        return a.devices->create_odev(*a.graph, device_config(config));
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
    return control(audio, [&](AudioCenter &a) {
        a.devices->set_callback(callback, user);
    });
}

ae_status ae_create_ipush(ae_center *audio, ae_spec spec, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) { return io::create_ipush(*a.graph, pcm(spec)); });
}

ae_status ae_create_opull(ae_center *audio, ae_spec spec, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) { return io::create_opull(*a.graph, pcm(spec)); });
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
    return create_node(audio, out, [&](AudioCenter &a) {
        return io::create_icallback(*a.graph, pcm(spec), callback, user, batch);
    });
}

ae_status ae_create_ocallback(ae_center *audio, ae_spec spec, ae_ocallback callback, void *user,
                              size_t batch, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) {
        return io::create_ocallback(*a.graph, pcm(spec), callback, user, batch);
    });
}

ae_status ae_create_iwav(ae_center *audio, const char *path, int repeat, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) {
        return io::create_iwav(*a.graph, required(path), repeat);
    });
}

ae_status ae_create_owav(ae_center *audio, const char *path, ae_spec spec, uint32_t segment_seconds, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) {
        return io::create_owav(*a.graph, required(path), pcm(spec), std::chrono::seconds(segment_seconds));
    });
}

ae_status ae_create_player(ae_center *audio, uint32_t rate, size_t channels, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) {
        return a.player.create_player(*a.graph, bandwidth(rate), channel_count(channels));
    });
}

ae_status ae_play(ae_center *audio, ae_node player, const char *path, int repeat, bool high, float gain)
{
    return control(audio, [&](AudioCenter &a) {
        PlayerService::play(*a.graph, {player}, required(path), repeat, high, gain);
    });
}

ae_status ae_stop_play(ae_center *audio, ae_node player, const char *path)
{
    return control(audio, [&](AudioCenter &a) {
        PlayerService::stop_play(*a.graph, {player}, optional(path));
    });
}

ae_status ae_configure_network(ae_center *audio, uint16_t port, const char *session_ip, uint16_t *bound_port)
{
    return control(audio, [&](AudioCenter &a) {
        const auto bound = a.configure_network(port, required(session_ip));
        if (bound_port)
            *bound_port = bound;
    });
}

ae_status ae_create_onet(ae_center *audio, uint8_t token, uint32_t rate, size_t channels, uint8_t codec, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) {
        const auto spec = net_spec(bandwidth(rate), channel_count(channels));
        return a.net().create_tx(*a.graph, token, spec, NetCodec(codec));
    });
}

ae_status ae_create_inet(ae_center *audio, uint8_t token, uint32_t rate, size_t channels, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) {
        const auto spec = net_spec(bandwidth(rate), channel_count(channels));
        return a.net().create_rx(*a.graph, token, spec);
    });
}

ae_status ae_add_net_destination(ae_center *audio, ae_node sender, const char *ip, uint16_t port, uint8_t recv_token)
{
    return control(audio, [&](AudioCenter &a) {
        NetService::add_destination(*a.graph, {sender}, {required(ip), port, recv_token});
    });
}

ae_status ae_remove_net_destination(ae_center *audio, ae_node sender, const char *ip, uint16_t port, uint8_t recv_token)
{
    return control(audio, [&](AudioCenter &a) {
        NetService::remove_destination(*a.graph, {sender}, {required(ip), port, recv_token});
    });
}

ae_status ae_clear_net_destinations(ae_center *audio, ae_node sender)
{
    return control(audio, [&](AudioCenter &a) {
        NetService::clear_destinations(*a.graph, {sender});
    });
}

ae_status ae_set_net_priority(ae_center *audio, ae_node sender, bool high)
{
    return control(audio, [&](AudioCenter &a) {
        NetService::set_high_priority(*a.graph, {sender}, high);
    });
}

ae_status ae_set_net_muted(ae_center *audio, ae_node receiver, const char *session_ip,
                           const char *gateway_ip, uint8_t send_token, bool muted)
{
    return control(audio, [&](AudioCenter &a) {
        NetService::set_muted(*a.graph, {receiver}, {optional(session_ip), optional(gateway_ip), send_token}, muted);
    });
}

} // extern "C"
