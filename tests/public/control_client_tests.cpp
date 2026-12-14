#include "aereborn_cpp.h"
#include "aereborn_ctl_cpp.h"
#include "../support/test_center.h"
#include "../support/test_common.h"
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{

using namespace aereborn;
using namespace aereborn::test;
using namespace std::chrono_literals;

std::uint16_t pick_unused_loopback_port()
{
    // Bind and immediately release an ephemeral port with no client connections (so no TIME_WAIT).
    AudioCenter probe(0);
    const auto port = probe.diag_port();
    check(port != 0, "Probe AudioCenter must obtain an ephemeral loopback port");
    return port;
}

void control_node_names()
{
    AudioCenter center(0), other(0);
    ControlClient client;
    check_status(client.connect(center.diag_port()));
    const std::string name = u8" 主音量 \"A\" ";
    const auto matrix = create_matrix(center, BandWidth::Full, ChannelMap::identity(1), 1.0f, name);
    const auto mix = create_mixer(center, BandWidth::Full, 1, 2, "Mix");
    const auto other_mix = create_mixer(other, BandWidth::Full, 1, 2, "Mix");
    check(center.find_node("Mix") == mix && other.find_node("Mix") == other_mix, "Per-center name lookup");
    check(center.find_node(name) == matrix, "Lookup before commit preserves spaces and UTF-8");
    expect_error(RetCode::DUPLICATE, [&] { create_ipush(center, {BandWidth::Full, 1, SampleFormat::S16LE}, name); });
    expect_error(RetCode::ENODE, [&] { center.find_node("mix"); });
    expect_error(RetCode::EPARAM, [&] { center.find_node(""); });
    for (const auto &invalid : {std::string("a\0b", 3), std::string("\xff"), std::string("a\nb")})
        expect_error(RetCode::EPARAM, [&] { create_mixer(center, BandWidth::Full, 1, 2, invalid); });
    const std::string longest(4091, 'x');
    const auto long_id = create_player(center, BandWidth::Full, 1, longest);
    expect_error(RetCode::TOOLARGE, [&] { create_player(center, BandWidth::Full, 1, longest + "x"); });
    create_mixer(center);
    create_mixer(center);
    center.commit();

    NodeId found;
    check_status(client.find_node(longest, found));
    check(found == long_id, "Longest name fits the protocol");
    check_status(client.find_node(name, found));
    check(found == matrix, "Remote lookup returns the same handle");
    check_status(client.set_gain(found, std::numeric_limits<float>::max()));
    check_status(client.set_gain(found, -std::numeric_limits<float>::max()));
    check_status(client.set_gain(found, 0.25f));
    check_status(client.find_node("", found), RetCode::EPARAM);
    check_status(client.find_node("mix", found), RetCode::ENODE);
    check(found == matrix, "Failed lookups preserve the output");

    const auto path = AEREBORN_TEST_DATA "/dukou_excerpt.wav";
    const auto file = "dukou_excerpt.wav";
    const auto wav = create_iwav(center, path);
    check_status(client.find_node(file, found));
    check(found == wav, "WAV input uses the filename");
    expect_error(RetCode::DUPLICATE, [&] { create_mixer(center, BandWidth::Full, 1, 2, file); });
    const auto second = create_iwav(center, path);
    check_status(client.find_node(file, found), RetCode::DUPLICATE);
    check(found == wav, "Ambiguous lookup preserves the output");
    center.remove(wav);
    check(center.find_node(file) == second, "Removal resolves the ambiguity immediately");
    center.remove(second);
    create_mixer(center, BandWidth::Full, 1, 2, file);
    expect_error(RetCode::DUPLICATE, [&] { create_iwav(center, path); });

    check(center_snapshot(center).find(u8"\"name\":\" 主音量 \\\"A\\\" \"") != std::string::npos,
          "Snapshot escapes node names");
    center.remove(matrix);
    check_status(client.find_node(name, found), RetCode::ENODE);
    const auto replacement = create_matrix(center, BandWidth::Full, ChannelMap::identity(1), 1.0f, name);
    check_status(client.find_node(name, found));
    check(found != matrix && found == replacement, "Removal releases the name immediately");
    check_status(client.set_gain(matrix, 1.0f), RetCode::ENODE);

    configure_network(center, 0, "127.0.0.1");
    const auto tx = create_onet(center, 9, BandWidth::Full, 1, NetCodec::Pcm, "Tx");
    expect_error(RetCode::BUSY, [&] { create_onet(center, 9, BandWidth::Full, 1, NetCodec::Pcm, "Rx"); });
    const auto rx = create_inet(center, 7, BandWidth::Full, 1, "Rx");
    check(center.find_node("Tx") == tx && center.find_node("Rx") == rx, "Failed binding releases its name");
}

void control_client_validation_and_controls()
{
    const auto fixed_port = pick_unused_loopback_port();
    AudioCenter center(fixed_port, BlockPeriod::INR_10MS);
    check(center.diag_port() == fixed_port, "AudioCenter must bind the requested fixed loopback port");

    {
        AudioCenter conflict(fixed_port, BlockPeriod::INR_10MS);
        check(conflict.diag_port() == 0,
              "A conflicting fixed port must leave the second center's diagnostics unavailable");
    }

    configure_network(center, 0, "127.0.0.1");
    const auto mixer = create_mixer(center, BandWidth::Full, 1, 2);
    const auto matrix = create_matrix(center, BandWidth::Full, ChannelMap::identity(1), 0.5f);
    const auto tx = create_onet(center, 9, BandWidth::Full, 1);
    const auto rx = create_inet(center, 7, BandWidth::Full, 1);
    center.connect(rx[0], mixer[0]);
    center.connect(mixer, matrix);
    center.connect(matrix, tx);
    center.commit();

    ControlClient client;
    check(!client.connected() && client.port() == 0, "Fresh ControlClient starts disconnected");
    check(client.set_gain(matrix, 1.0f) == RetCode::ESTATE, "Disconnected control calls return ESTATE");
    check(!client.last_error().empty(), "Failed call records last_error");
    check(client.connect(0) == RetCode::EPARAM, "Port 0 is rejected by connect");
    check(client.connect(fixed_port, 0ms) == RetCode::EPARAM, "Non-positive timeout is rejected by connect");

    check(client.connect(fixed_port) == RetCode::OK, "ControlClient connects to the fixed loopback port");
    check(client.connected() && client.port() == fixed_port && client.last_error().empty(),
          "Connected ControlClient reports port and clears last_error");

    // Client-side validation (never corrupts the connection).
    check(client.set_gain(NodeId{}, 1.0f) == RetCode::EPARAM, "Invalid NodeId returns EPARAM");
    check(client.set_gain(matrix[1], 1.0f) == RetCode::EPORT, "Nonzero port on Matrix returns EPORT");
    check(client.set_gain(matrix, std::numeric_limits<float>::quiet_NaN()) == RetCode::EPARAM, "NaN gain returns EPARAM");
    check(client.set_gain(matrix, std::numeric_limits<float>::infinity()) == RetCode::EPARAM, "Inf gain returns EPARAM");
    check(client.set_imute(NodeId{}, true) == RetCode::EPARAM, "Invalid imute node returns EPARAM");
    check(client.set_imute(mixer[NodeId::invalid_port], true) == RetCode::EPORT, "Overflowed port returns EPORT");
    check(client.set_omute(NodeId{}, true) == RetCode::EPARAM, "Invalid omute node returns EPARAM");
    check(client.set_net_muted(rx, {"127.0.0.1 1 on", "", 3}, true) == RetCode::EPARAM,
          "Whitespace injection in session_ip is rejected");
    check(client.set_net_muted(rx, {"", "bad-ip", 3}, true) == RetCode::EPARAM, "Invalid gateway_ip is rejected");
    check(client.add_net_destination(tx, {"127.0.0.1 5000 1", 5000, 1}) == RetCode::EPARAM,
          "Whitespace injection in destination IP is rejected");
    check(client.add_net_destination(tx, {"224.0.0.1", 5000, 1}) == RetCode::EPARAM, "Multicast IP is rejected");
    check(client.add_net_destination(tx, {"127.0.0.1", 0, 1}) == RetCode::EPARAM, "Destination port 0 is rejected");
    check(client.remove_net_destination(tx, {"0.0.0.0", 5000, 1}) == RetCode::EPARAM, "Unspecified IP is rejected");
    check(client.clear_net_destinations(tx[1]) == RetCode::EPORT, "Nonzero port on clear_net_destinations returns EPORT");

    // Server-side exact RetCode round-trips.
    const auto missing = NodeId::make(999999);
    check(client.set_gain(mixer, 0.5f) == RetCode::ETYPE, "set_gain on Mixer returns ETYPE");
    check(client.set_gain(missing, 0.5f) == RetCode::ENODE, "set_gain on missing node returns ENODE");
    check(client.set_imute(mixer[2], true) == RetCode::EPORT, "Out-of-range input port returns EPORT");
    check(client.set_omute(matrix[1], true) == RetCode::EPORT, "Out-of-range output port returns EPORT");
    check(client.set_net_muted(mixer, {"", "10.0.0.1", 3}, true) == RetCode::ETYPE, "set_net_muted on Mixer returns ETYPE");
    check(client.add_net_destination(mixer, {"127.0.0.1", 5000, 1}) == RetCode::ETYPE,
          "add_net_destination on Mixer returns ETYPE");
    check(client.remove_net_destination(tx, {"127.0.0.1", 5000, 1}) == RetCode::ECONN,
          "Removing a missing destination returns ECONN");
    check(client.clear_net_destinations(mixer) == RetCode::ETYPE, "clear_net_destinations on Mixer returns ETYPE");

    // Successful gain, mute, net mute, and destination controls.
    check(client.set_gain(matrix, 0.25f) == RetCode::OK, "set_gain succeeds");
    check(center_snapshot(center).find("\"gain\":0.25") != std::string::npos, "Gain updated in snapshot");
    check(client.set_imute(mixer[1], true) == RetCode::OK, "set_imute succeeds");
    check(client.set_omute(rx[1], true) == RetCode::OK, "set_omute succeeds");
    check(client.set_imute(mixer[1], false) == RetCode::OK, "set_imute off succeeds");
    check(client.set_omute(rx[1], false) == RetCode::OK, "set_omute off succeeds");

    check(client.set_net_muted(rx, {"", "10.0.0.1", 3}, true) == RetCode::OK, "Add wildcard NetRx mute rule");
    check(center_snapshot(center).find("\"gateway_ip\":\"10.0.0.1\",\"send_token\":3") != std::string::npos,
          "Snapshot exposes NetRx mute rule");
    check(client.set_net_muted(rx, {"", "10.0.0.1", 3}, false) == RetCode::OK, "Remove NetRx mute rule");
    check(center_snapshot(center).find("\"gateway_ip\":\"10.0.0.1\"") == std::string::npos,
          "NetRx mute rule removed");

    const NetDestination dest1{"127.0.0.1", 19001, 7};
    const NetDestination dest2{"127.0.0.1", 19002, 8};
    check(client.add_net_destination(tx, dest1) == RetCode::OK, "add_net_destination adds first target");
    check(client.add_net_destination(tx, dest1) == RetCode::DUPLICATE, "Duplicate destination returns DUPLICATE");
    check(client.add_net_destination(tx, dest2) == RetCode::OK, "add_net_destination adds second target");
    {
        const auto snap = center_snapshot(center);
        check(snap.find("\"port\":19001,\"recv_token\":7") != std::string::npos &&
                  snap.find("\"port\":19002,\"recv_token\":8") != std::string::npos,
              "Snapshot exposes both destinations");
    }
    check(client.remove_net_destination(tx, dest1) == RetCode::OK, "remove_net_destination removes first target");
    {
        const auto snap = center_snapshot(center);
        check(snap.find("\"port\":19001") == std::string::npos &&
                  snap.find("\"port\":19002,\"recv_token\":8") != std::string::npos,
              "Only removed destination disappears");
    }
    check(client.clear_net_destinations(tx) == RetCode::OK, "clear_net_destinations clears remaining targets");
    check(center_snapshot(center).find("\"destinations\":[]") != std::string::npos,
          "Snapshot reports empty destinations after clear");
    check(center_snapshot(center).find("\"dirty\":false") != std::string::npos,
          "Remote controls do not dirty the draft");

    // Move semantics and disconnect.
    ControlClient moved(std::move(client));
    check(!client.connected() && client.set_gain(matrix, 1.0f) == RetCode::ESTATE, "Moved-from client is inactive");
    check(moved.connected() && moved.set_gain(matrix, 1.0f) == RetCode::OK, "Moved-to client stays connected");

    // Concurrent calls on one ControlClient serialize cleanly.
    std::atomic<bool> ok{true};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t)
    {
        threads.emplace_back([&, t] {
            for (int i = 0; i < 20; ++i)
            {
                const auto rc = (t % 2 == 0) ? moved.set_gain(matrix, 0.5f + 0.01f * static_cast<float>(i))
                                             : moved.set_imute(mixer[0], (i % 2) == 0);
                if (!rc)
                    ok = false;
            }
        });
    }
    for (auto &thread : threads)
        thread.join();
    check(ok.load(), "Concurrent ControlClient calls succeed cleanly");
    check(moved.set_imute(mixer[0], false) == RetCode::OK, "Reset mute after concurrency test");
    moved.disconnect();
    check(!moved.connected() && moved.port() == 0, "disconnect clears connected state");
}

void control_client_live_audio_and_reconnect()
{
    const auto sender_diag_port = pick_unused_loopback_port();
    auto sender = std::make_unique<AudioCenter>(sender_diag_port, BlockPeriod::INR_05MS);
    AudioCenter receiver(0, BlockPeriod::INR_05MS);
    configure_network(*sender, 0, "127.0.0.2");
    const auto rx_udp_port = configure_network(receiver, 0, "127.0.0.1");

    const PortSpec pcm{BandWidth::Full, 1, SampleFormat::S16LE};
    const auto input = create_ipush(*sender, pcm);
    const auto gain = create_matrix(*sender, BandWidth::Full, ChannelMap::identity(1), 1.0f);
    const auto tx = create_onet(*sender, 5, BandWidth::Full, 1);
    sender->connect(input, gain);
    sender->connect(gain, tx);

    const auto rx = create_inet(receiver, 7, BandWidth::Full, 1);
    const auto output = create_opull(receiver, pcm);
    receiver.connect(rx[0], output);

    receiver.start();
    sender->start();

    ControlClient sender_ctl;
    ControlClient receiver_ctl;
    check(sender_ctl.connect(sender_diag_port) == RetCode::OK, "Connect to sender fixed control port");
    check(receiver_ctl.connect(receiver.diag_port()) == RetCode::OK, "Connect to receiver control port");

    constexpr std::size_t frames = 240;
    std::array<std::int16_t, 2 * frames> tone{};
    tone.fill(8000);
    std::array<std::int16_t, frames> pulled{};

    const auto pump_and_peak = [&] {
        push(*sender, input, tone.data(), tone.size());
        const auto got = pull(receiver, output, pulled.data(), frames);
        std::int16_t peak = 0;
        for (std::size_t i = 0; i < got; ++i)
        {
            const auto v = pulled[i] < 0 ? static_cast<std::int16_t>(-pulled[i]) : pulled[i];
            if (v > peak)
                peak = v;
        }
        std::this_thread::sleep_for(5ms);
        return got == frames ? static_cast<int>(peak) : -1;
    };
    const auto wait_for_silence = [&](const char *message) {
        unsigned silent_blocks = 0;
        wait_for([&] {
            const int peak = pump_and_peak();
            if (peak > 0)
                silent_blocks = 0;
            else if (peak == 0)
                ++silent_blocks;
            return silent_blocks >= 8;
        }, message);
    };

    // Add destination dynamically via SDK and wait for real audio to arrive.
    const NetDestination dest{"127.0.0.1", rx_udp_port, 7};
    check(sender_ctl.add_net_destination(tx, dest) == RetCode::OK, "Add live UDP destination via SDK");
    wait_for([&] { return pump_and_peak() > 4000; }, "Audio arrives after add_net_destination");

    // Reduce gain via SDK and observe lower amplitude.
    check(sender_ctl.set_gain(gain, 0.25f) == RetCode::OK, "Lower gain via SDK");
    wait_for([&] {
        const auto p = pump_and_peak();
        return p > 1000 && p < 3000;
    }, "Lowered gain takes effect on live audio");

    // Mute remote source via SDK -> silence.
    check(receiver_ctl.set_net_muted(rx, {"127.0.0.2", "", 5}, true) == RetCode::OK, "Mute NetRx source via SDK");
    wait_for_silence("NetRx mute silences live audio");
    check(receiver_ctl.set_net_muted(rx, {"127.0.0.2", "", 5}, false) == RetCode::OK, "Unmute NetRx source via SDK");
    wait_for([&] { return pump_and_peak() > 1000; }, "NetRx unmute restores live audio");

    // Clear destinations via SDK -> receiver drains to silence.
    check(sender_ctl.clear_net_destinations(tx) == RetCode::OK, "Clear destinations via SDK");
    wait_for_silence("Clearing destinations stops outgoing stream");

    // Server shutdown disconnects the client; client can reconnect to a new server.
    sender.reset();
    const auto after_drop = sender_ctl.set_gain(gain, 1.0f);
    check(after_drop == RetCode::IOFAILED && !sender_ctl.connected(),
          "Call after server shutdown reports IOFAILED and clears connection");
#if defined(__linux__)
    AudioCenter restarted(sender_diag_port);
    check(restarted.diag_port() == sender_diag_port, "Linux rebinds immediately after active shutdown");
    const auto new_mix = create_mixer(restarted, BandWidth::Full, 1, 2, "restarted");
    check_status(sender_ctl.connect(sender_diag_port));
    NodeId id;
    check_status(sender_ctl.find_node("restarted", id));
    check(id == new_mix, "Reconnected to the restarted service");
#endif
    check(sender_ctl.connect(receiver.diag_port()) == RetCode::OK && sender_ctl.connected(),
          "Client can reconnect after disconnect");
}

} // namespace

int main(int argc, char **argv)
{
    return run_tests(argc, argv, {
        {"control_node_names", control_node_names},
        {"control_client_validation_and_controls", control_client_validation_and_controls},
        {"control_client_live_audio_and_reconnect", control_client_live_audio_and_reconnect},
    });
}
