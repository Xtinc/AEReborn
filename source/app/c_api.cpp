#include "aereborn.h"
#include "aereborn_cpp.h"
#include "core/c_api_guard.h"
#include "audio_io.h"
#include "center_access.h"

using namespace aereborn;

struct ae_center
{
    ae_center(uint16_t diag_port, BlockPeriod period) : audio(diag_port, period) {}

    // Both updates and notifications run on the center's control thread.
    ae_device_callback notify = nullptr;
    void *user = nullptr;
    AudioCenter audio;
};

namespace
{

static_assert(AE_F32P == uint32_t(SampleFormat::F32P) && AE_S16LE == uint32_t(SampleFormat::S16LE) &&
              AE_S24_3LE == uint32_t(SampleFormat::S24_3LE) && AE_S24LE == uint32_t(SampleFormat::S24LE) &&
              AE_S32LE == uint32_t(SampleFormat::S32LE) && AE_F32LE == uint32_t(SampleFormat::F32LE),
              "C PCM formats must match SampleFormat");
static_assert(AE_PCM == uint8_t(NetCodec::Pcm) && AE_OPUS == uint8_t(NetCodec::Opus), "C codec mismatch");
static_assert(AE_RECOVERSOFT == uint32_t(DevFlags::RECOVERSOFT) && AE_RECOVERHARD == uint32_t(DevFlags::RECOVERHARD) &&
              AE_MEMCPY == uint32_t(DevFlags::MEMCPY) && AE_HOTPLUG == uint32_t(DevFlags::HOTPLUG), "C flag mismatch");

template <class Fn> ae_status control(ae_center *audio, Fn fn) noexcept
{
    if (!audio)
        return AE_EPARAM;
    return guarded([&] { return fn(audio->audio); });
}

template <class Fn> ae_status create_node(ae_center *audio, ae_node *out, Fn fn) noexcept
{
    if (!out)
        return AE_EPARAM;
    return control(audio, [&](AudioCenter &center) {
        *out = fn(center).raw;
        return RetCode::OK;
    });
}

PortSpec pcm(ae_spec spec)
{
    return {BandWidth(spec.rate), spec.channels, SampleFormat(spec.format)};
}

ae_spec describe(PortSpec spec)
{
    return {uint32_t(spec.bandwidth), spec.channels, uint32_t(spec.format)};
}

ChannelMap channel_map(ae_map map)
{
    if (!map.weights)
    {
        if (map.inputs != map.outputs)
            throw Error(RetCode::EPARAM);
        return ChannelMap::identity(map.inputs);
    }
    ChannelMap result(map.inputs, map.outputs);
    for (size_t to = 0; to < map.outputs; ++to)
        for (size_t from = 0; from < map.inputs; ++from)
            result.route(from, to, map.weights[to * map.inputs + from]);
    return result;
}

DevConfig device_config(const ae_dev_config *config)
{
    DevConfig result;
    if (!config)
        return result;
    if (config->name)
        result.name = config->name;
    if (config->rate)
        result.bandwidth = BandWidth(config->rate);
    result.channels = config->channels;
    result.flags = DevFlags(config->flags);
    if (config->primary_map)
        result.primary_map = channel_map(*config->primary_map);
    if (config->secondary_map)
        result.secondary_map = channel_map(*config->secondary_map);
    return result;
}

void notify_device(NodeId id, const char *name, bool online, RetCode error, void *context)
{
    const auto &audio = *static_cast<ae_center *>(context);
    audio.notify(id.raw, name, online, error.code(), audio.user);
}

template <class Callback> auto transfer(Callback callback, void *user)
{
    if (!callback)
        throw Error(RetCode::EPARAM);
    return [callback, user](auto block) noexcept {
        callback(block.byte_view().data(), block.frames(), describe(block.spec()), user);
    };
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

ae_status ae_create(uint16_t diag_port, uint32_t period_ms, ae_center **out)
{
    if (!out)
        return AE_EPARAM;
    return guarded([&] {
        *out = new ae_center(diag_port, period_ms ? BlockPeriod(period_ms) : BlockPeriod::INR_10MS);
        return RetCode::OK;
    });
}

void ae_destroy(ae_center *audio)
{
    delete audio;
}

uint16_t ae_diag_port(const ae_center *audio)
{
    return audio ? audio->audio.diag_port() : 0;
}

ae_status ae_start(ae_center *audio)
{
    return control(audio, [](AudioCenter &a) {
        a.start();
        return RetCode::OK;
    });
}

void ae_stop(ae_center *audio)
{
    if (audio)
        audio->audio.stop();
}

ae_status ae_commit(ae_center *audio)
{
    return control(audio, [](AudioCenter &a) {
        a.commit();
        return RetCode::OK;
    });
}

ae_status ae_find_node(const ae_center *audio, const char *name, ae_node *out)
{
    if (!audio || !name || !out)
        return AE_EPARAM;
    return guarded([&] {
        *out = audio->audio.find_node(name).raw;
        return RetCode::OK;
    });
}

ae_status ae_output_spec(const ae_center *audio, ae_node output, ae_spec *out)
{
    if (!audio || !out)
        return AE_EPARAM;
    return guarded([&] {
        *out = describe(audio->audio.output_spec({output}));
        return RetCode::OK;
    });
}

ae_status ae_connect(ae_center *audio, ae_node from, ae_node to)
{
    return control(audio, [&](AudioCenter &a) {
        a.connect({from}, {to});
        return RetCode::OK;
    });
}

ae_status ae_disconnect(ae_center *audio, ae_node input)
{
    return control(audio, [&](AudioCenter &a) {
        a.disconnect({input});
        return RetCode::OK;
    });
}

ae_status ae_remove(ae_center *audio, ae_node node)
{
    return control(audio, [&](AudioCenter &a) {
        a.remove({node});
        return RetCode::OK;
    });
}

ae_status ae_set_paused(ae_center *audio, ae_node node, bool paused)
{
    return control(audio, [&](AudioCenter &a) {
        a.set_paused({node}, paused);
        return RetCode::OK;
    });
}

ae_status ae_create_mixer(ae_center *audio, uint32_t rate, size_t channels, size_t inputs,
                          const char *name, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) {
        return create_mixer(a, BandWidth(rate), channels, inputs, optional(name));
    });
}

ae_status ae_create_matrix(ae_center *audio, uint32_t rate, ae_map map, float gain, const char *name, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) {
        return create_matrix(a, BandWidth(rate), channel_map(map), gain, optional(name));
    });
}

ae_status ae_create_convert(ae_center *audio, uint32_t from_rate, uint32_t to_rate, size_t channels,
                            const char *name, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) {
        return create_convert(a, BandWidth(from_rate), BandWidth(to_rate), channels, optional(name));
    });
}

ae_status ae_create_nlms(ae_center *audio, uint32_t rate, size_t channels, size_t filter_length,
                         const char *name, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) {
        return create_nlms(a, BandWidth(rate), channels, filter_length, optional(name));
    });
}

ae_status ae_set_gain(ae_center *audio, ae_node matrix, float gain)
{
    return control(audio, [&](AudioCenter &a) { return set_gain(a, {matrix}, gain); });
}

ae_status ae_set_imute(ae_center *audio, ae_node input, bool muted)
{
    return control(audio, [&](AudioCenter &a) { return set_imute(a, {input}, muted); });
}

ae_status ae_set_omute(ae_center *audio, ae_node output, bool muted)
{
    return control(audio, [&](AudioCenter &a) { return set_omute(a, {output}, muted); });
}

ae_status ae_set_high_priority(ae_center *audio, ae_node input, bool high)
{
    return control(audio, [&](AudioCenter &a) { return set_high_priority(a, {input}, high); });
}

ae_status ae_create_idev(ae_center *audio, const ae_dev_config *config, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) {
        return create_idev(a, device_config(config));
    });
}

ae_status ae_create_odev(ae_center *audio, const ae_dev_config *config, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) {
        return create_odev(a, device_config(config));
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
        CenterAccess::sync(a, [&](auto &state) {
            audio->notify = callback;
            audio->user = user;
            state.devices->set_callback(callback ? notify_device : nullptr, audio);
        });
        return RetCode::OK;
    });
}

ae_status ae_create_ipush(ae_center *audio, ae_spec spec, const char *name, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) {
        return create_ipush(a, pcm(spec), optional(name));
    });
}

ae_status ae_create_opull(ae_center *audio, ae_spec spec, const char *name, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) {
        return create_opull(a, pcm(spec), optional(name));
    });
}

size_t ae_push(ae_center *audio, ae_node node, const void *data, size_t frames)
{
    return audio ? push(audio->audio, {node}, data, frames) : 0;
}

size_t ae_pull(ae_center *audio, ae_node node, void *data, size_t frames)
{
    return audio ? pull(audio->audio, {node}, data, frames) : 0;
}

ae_status ae_create_icallback(ae_center *audio, ae_spec spec, ae_icallback callback, void *user,
                              size_t batch, const char *name, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) {
        return add_icallback(a, pcm(spec), transfer(callback, user), batch, optional(name));
    });
}

ae_status ae_create_ocallback(ae_center *audio, ae_spec spec, ae_ocallback callback, void *user,
                              size_t batch, const char *name, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) {
        return add_ocallback(a, pcm(spec), transfer(callback, user), batch, optional(name));
    });
}

ae_status ae_create_iwav(ae_center *audio, const char *path, int repeat, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) {
        return create_iwav(a, required(path), repeat);
    });
}

ae_status ae_create_owav(ae_center *audio, const char *path, ae_spec spec, uint32_t segment_seconds, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) {
        return create_owav(a, required(path), pcm(spec), std::chrono::seconds(segment_seconds));
    });
}

ae_status ae_create_player(ae_center *audio, uint32_t rate, size_t channels, const char *name, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) {
        return create_player(a, BandWidth(rate), channels, optional(name));
    });
}

ae_status ae_play(ae_center *audio, ae_node player, const char *path, int repeat, bool high, float gain)
{
    return control(audio, [&](AudioCenter &a) { return play(a, {player}, required(path), repeat, high, gain); });
}

ae_status ae_stop_play(ae_center *audio, ae_node player, const char *path)
{
    return control(audio, [&](AudioCenter &a) { return stop_play(a, {player}, optional(path)); });
}

ae_status ae_configure_network(ae_center *audio, uint16_t port, const char *session_ip, uint16_t *bound_port)
{
    return control(audio, [&](AudioCenter &a) {
        const auto bound = configure_network(a, port, required(session_ip));
        if (bound_port)
            *bound_port = bound;
        return RetCode::OK;
    });
}

ae_status ae_create_onet(ae_center *audio, uint8_t token, uint32_t rate, size_t channels, uint8_t codec,
                         const char *name, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) {
        return create_onet(a, token, BandWidth(rate), channels, NetCodec(codec), optional(name));
    });
}

ae_status ae_create_inet(ae_center *audio, uint8_t token, uint32_t rate, size_t channels,
                         const char *name, ae_node *out)
{
    return create_node(audio, out, [&](AudioCenter &a) {
        return create_inet(a, token, BandWidth(rate), channels, optional(name));
    });
}

ae_status ae_add_net_destination(ae_center *audio, ae_node sender, const char *ip, uint16_t port, uint8_t recv_token)
{
    return control(audio, [&](AudioCenter &a) { return add_net_destination(a, {sender}, {required(ip), port, recv_token}); });
}

ae_status ae_remove_net_destination(ae_center *audio, ae_node sender, const char *ip, uint16_t port, uint8_t recv_token)
{
    return control(audio, [&](AudioCenter &a) { return remove_net_destination(a, {sender}, {required(ip), port, recv_token}); });
}

ae_status ae_clear_net_destinations(ae_center *audio, ae_node sender)
{
    return control(audio, [&](AudioCenter &a) { return clear_net_destinations(a, {sender}); });
}

ae_status ae_set_net_priority(ae_center *audio, ae_node sender, bool high)
{
    return control(audio, [&](AudioCenter &a) { return set_net_priority(a, {sender}, high); });
}

ae_status ae_set_net_muted(ae_center *audio, ae_node receiver, const char *session_ip,
                           const char *gateway_ip, uint8_t send_token, bool muted)
{
    return control(audio, [&](AudioCenter &a) {
        return set_net_muted(a, {receiver}, {optional(session_ip), optional(gateway_ip), send_token}, muted);
    });
}

} // extern "C"
