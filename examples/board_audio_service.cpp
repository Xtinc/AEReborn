#include "aereborn_cpp.h"
#include <iostream>
#include <pthread.h>
#include <signal.h>

using namespace aereborn;

namespace
{
constexpr std::uint16_t control_port = 17900;
constexpr std::uint16_t audio_port = 19000;
constexpr std::uint8_t send_token = 66, receive_token = 88;

void build_routes(AudioCenter &audio)
{
    constexpr auto rate = BandWidth::Full;
    DevConfig ape;
    ape.name = "hw:APE,0";
    ape.bandwidth = rate;
    ape.channels = 2;
    ape.flags = DevFlags::RECOVERSOFT;
    const auto ape_in = create_idev(audio, ape);
    const auto ape_out = create_odev(audio, ape);

    DevConfig fsc;
    fsc.name = "hw:FSCBT1104QI,0";
    fsc.bandwidth = rate;
    fsc.channels = 2;
    fsc.flags = DevFlags::RECOVERSOFT;
    const auto fsc_out = create_odev(audio, fsc);
    fsc.primary_map = ChannelMap::from_mono(2); // Only capture is mono.
    const auto fsc_in = create_idev(audio, fsc);

    const auto capture = create_mixer(audio, rate, 2, 2);
    const auto gain = create_matrix(audio, rate, ChannelMap::identity(2), 0.5f);
    const auto tx = create_onet(audio, send_token, rate, 2, NetCodec::Pcm);
    audio.connect(ape_in, capture[0]);
    audio.connect(fsc_in, capture[1]);
    audio.connect(capture, gain);
    audio.connect(gain, tx);

    const auto rx = create_inet(audio, receive_token, rate, 2);
    const auto player = create_player(audio, rate, 2);
    const auto playback = create_mixer(audio, rate, 2, 2);
    audio.connect(rx[0], playback[0]);
    audio.connect(player[0], playback[1]);
    audio.connect(playback, ape_out);
    audio.connect(playback, fsc_out);

    audio.set_name(ape_in, "APE.in");
    audio.set_name(ape_out, "APE.out");
    audio.set_name(fsc_in, "FSCBT1104QI.in");
    audio.set_name(fsc_out, "FSCBT1104QI.out");
    audio.set_name(player, "player");
    audio.set_name(capture, "capture");
    audio.set_name(gain, "tx_gain");
    audio.set_name(playback, "playback");
    audio.set_name(rx, "rx");
    audio.set_name(tx, "tx"); // Destinations are supplied only by the control SDK.
}
} // namespace

int main(int argc, char **argv)
{
    if (argc != 2)
    {
        std::cerr << "Usage: " << argv[0] << " <board_ipv4>\n";
        return 1;
    }

    // Block before starting workers so the main thread handles shutdown synchronously.
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    if (pthread_sigmask(SIG_BLOCK, &signals, nullptr) != 0)
        return 1;

    try
    {
        AudioCenter audio(control_port, BlockPeriod::INR_10MS);
        if (!audio.diag_port())
            throw Error(RetCode::IOFAILED, "Control port unavailable");
        configure_network(audio, audio_port, argv[1]);
        build_routes(audio);
        audio.start();
        std::cout << "Board audio running, UDP " << audio_port << ", receive token " << unsigned(receive_token)
                  << ", control 127.0.0.1:" << control_port << std::endl;
        int signal;
        if (sigwait(&signals, &signal) != 0)
            throw Error(RetCode::FAILED, "sigwait failed");
        audio.stop();
    }
    catch (const std::exception &error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
