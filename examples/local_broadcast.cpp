#include "audio_plugins.h"
#include <chrono>
#include <cstdio>
#include <iostream>
#include <thread>

using namespace aereborn;

static void on_device_status(NodeId node, const char *device, bool online, RetCode error, void * /*user_data*/)
{
    std::printf("[dev] node=%llu dev=\"%s\" %s (%s)\n", static_cast<unsigned long long>(node.node()), device,
                online ? "ONLINE" : "OFFLINE", error.what());
}

static void report_error(const char *operation, RetCode status)
{
    if (!status)
        std::cerr << operation << ": " << status.what() << '\n';
}

int main(int, char **)
{
    try
    {
        AudioCenter center(BlockPeriod::INR_05MS);
        set_device_callback(center, on_device_status);

        DevConfig desk_mic_cfg{};
        desk_mic_cfg.name = "{0.0.1.00000000}.{d091ed5e-eb40-4d23-bd73-73cbed39a959}";
        desk_mic_cfg.bandwidth = BandWidth::Full;
        desk_mic_cfg.channels = 2;
        desk_mic_cfg.flags = DevFlags::RECOVERSOFT | DevFlags::MEMCPY;
        desk_mic_cfg.secondary_map = ChannelMap::from_mono(2);
        NodeId desk_mic = create_idev(center, desk_mic_cfg);

        DevConfig headset_in_cfg{};
        headset_in_cfg.flags = DevFlags::HOTPLUG;
        headset_in_cfg.secondary_map = ChannelMap::from_mono(2);
        NodeId headset_in = create_idev(center, headset_in_cfg);

        DevConfig hall_amp_cfg{};
        hall_amp_cfg.bandwidth = BandWidth::Full;
        hall_amp_cfg.channels = 2;
        hall_amp_cfg.flags = DevFlags::HOTPLUG;
        NodeId hall_amp = create_odev(center, hall_amp_cfg);

        NodeId bgm_feed = create_iwav(center, "story_long_s16le_16000.wav", -1);
        NodeId src_conv = create_convert(center, center.output_spec(bgm_feed).bandwidth, BandWidth::Full, 2);
        center.connect(bgm_feed, src_conv);

        NodeId player = create_player(center);
        NodeId mixer = create_mixer(center);
        NodeId master_gain = create_matrix(center, BandWidth::Full, ChannelMap::identity(2), 0.25f);
        NodeId recorder = create_owav(center, "hall_broadcast.wav", PortSpec{BandWidth::Full, 2, SampleFormat::S16LE},
                                      std::chrono::seconds(60));

        center.connect(src_conv, mixer[0]);
        center.connect(player[0], mixer[1]);
        center.connect(desk_mic, mixer[2]);
        center.connect(headset_in, mixer[3]);
        center.connect(player[1], mixer[4]);

        report_error("set desk mic priority", set_high_priority(center, mixer[2], false));
        report_error("set headset priority", set_high_priority(center, mixer[3], false));
        report_error("set announcement priority", set_high_priority(center, mixer[4], true));
        report_error("mute desk mic", set_muted(center, mixer[2], true));

        center.connect(mixer, master_gain);
        center.connect(master_gain, hall_amp);
        center.connect(master_gain, recorder);

        center.start();

        report_error("play prompt.wav", play(center, player, "prompt.wav"));
        std::this_thread::sleep_for(std::chrono::seconds(5));

        report_error("play alarm_mid.wav", play(center, player, "alarm_mid.wav", 2, true, 1.0f));
        report_error("set master gain", set_gain(center, master_gain, 0.1f));
        std::this_thread::sleep_for(std::chrono::seconds(3));

        report_error("stop playback", stop_play(center, player));
        report_error("unmute desk mic", set_muted(center, mixer[2], false));
        std::this_thread::sleep_for(std::chrono::seconds(5));
        report_error("mute desk mic", set_muted(center, mixer[2], true));

        std::this_thread::sleep_for(std::chrono::seconds(180));
        center.set_paused(recorder, true);
        center.commit();

        center.stop();
        set_device_callback(center, nullptr);
    }
    catch (const std::exception &e)
    {
        std::cerr << e.what() << '\n';
    }

    return 0;
}
