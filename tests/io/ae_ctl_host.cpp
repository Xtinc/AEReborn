#include "../support/test_center.h"
#include "../support/test_common.h"
#include <array>
#include <atomic>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>

namespace
{
int network_host(std::uint16_t send_port, std::uint16_t receive_port)
{
    using namespace aereborn;
    using namespace std::chrono_literals;
    TestCenter sender("", 0, BlockPeriod::INR_05MS);
    TestCenter receiver("", 0, BlockPeriod::INR_05MS);
    sender.configure_network(send_port, "127.0.0.2");
    receiver.configure_network(receive_port, "127.0.0.1");
    const PortSpec pcm{BandWidth::Full, 2, SampleFormat::S16LE};
    const auto input = create_ipush(sender, pcm);
    const auto tx = create_onet(sender, 9, BandWidth::Full, 2);
    const auto rx = create_inet(receiver, 7, BandWidth::Full, 2);
    const auto output = create_opull(receiver, pcm);
    sender.connect(input, tx);
    receiver.connect(rx, output);
    test::check_status(add_net_destination(sender, tx, {"127.0.0.1", receive_port, 7}));
    receiver.start();
    sender.start();

    constexpr std::size_t frames = 240;
    std::array<std::uint8_t, frames * 4> audio{};
    std::array<std::uint8_t, frames * 4> sink{};
    for (std::size_t i = 1; i < audio.size(); i += 2)
        audio[i] = 32;
    const auto feed = [&] {
        io::push(*sender.graph, input, audio.data(), frames);
        io::pull(*receiver.graph, output, sink.data(), frames);
        std::this_thread::sleep_for(5ms);
    };
    test::wait_for([&] {
        feed();
        return center_snapshot(receiver).find("\"phase\":\"playing\"") != std::string::npos;
    }, "Start network playout before opening ae-ctl");

    std::atomic<bool> running{true};
    std::thread streaming([&] {
        while (running)
            feed();
    });
    std::cout << "PORT=" << sender.diag_port() << " PORT=" << receiver.diag_port() << ' ';
    std::cout << "TX_NODE=" << tx.node() << " RX_NODE=" << rx.node() << " READY" << std::endl;
    std::string command;
    std::getline(std::cin, command);
    running = false;
    streaming.join();
    return 0;
}
} // namespace

int main(int argc, char **argv)
{
    if (argc == 4 && std::string(argv[1]) == "--network")
        return network_host(static_cast<std::uint16_t>(std::stoul(argv[2])),
                            static_cast<std::uint16_t>(std::stoul(argv[3])));
    if (argc != 2)
        return 1;
    using namespace aereborn;
    TestCenter center("", 0);
    if (std::string(argv[1]) == "--dsp")
    {
        const auto attach = [&](const char *name, unsigned multiplier, ae_dsp_callback process) {
            const auto dsp = center.commands.sync([&] {
                return io::create_dsp(*center.graph, name, default_pcm, 2, multiplier, process, nullptr);
            });
            center.connect(dsp, create_opull(center));
        };
        attach("mic clean", 3, [](const void *, void *, std::size_t, void *) { throw 1; });
        attach("monitor", 1, [](const void *, void *, std::size_t, void *) {});
        center.start();
        test::wait_for([&] { return center_snapshot(center).find("DSP OFFLINE") != std::string::npos; },
                       "DSP exception reported");
        std::cout << "PORT=" << center.diag_port() << " READY" << std::endl;
        std::string command;
        std::getline(std::cin, command);
        return 0;
    }
    const bool routing = std::string(argv[1]) == "--routing";
    const auto source = create_ipush(center, {BandWidth::Full, 1, SampleFormat::S16LE});
    const auto mixer = create_mixer(center, BandWidth::Full, 1, routing ? 3 : 1);
    const auto matrix = create_matrix(center, BandWidth::Full, ae_map{1, 1, nullptr}, 0.5f);
    center.set_name(mixer, "main mix");
    center.set_name(matrix, "master");
    const auto sink = create_opull(center, {BandWidth::Full, 1, SampleFormat::S16LE});
    center.connect(source, mixer);
    center.connect(mixer, matrix);
    center.connect(matrix, sink);
    if (routing)
    {
        const auto other = create_ipush(center, {BandWidth::Full, 1, SampleFormat::S16LE});
        center.set_name(source, "mic");
        center.set_name(other, "player");
        center.connect(other, mixer[1]);
        center.start();
        std::cout << "PORT=" << center.diag_port() << " READY" << std::endl;
        std::string command;
        while (std::getline(std::cin, command) && command == "dirty")
        {
            center.disconnect(matrix);
            std::cout << "DIRTY" << std::endl;
        }
        return 0;
    }
    center.commit();

    std::ofstream snapshot(argv[1], std::ios::binary);
    snapshot << center_snapshot(center);
    snapshot.close();
    if (!snapshot)
        return 1;
    std::cout << "PORT=" << center.diag_port() << " READY" << std::endl;

    std::string command;
    while (std::getline(std::cin, command) && command == "change")
    {
        test::check_status(set_gain(center, matrix, 0.25f));
        center.journal.record(JournalLevel::Error, "device", matrix, RetCode::DEVLOST, "fixture offline");
        std::cout << "CHANGED" << std::endl;
    }
}
