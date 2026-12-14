#include "aereborn_cpp.h"
#include "aereborn_ctl_cpp.h"
#include "../support/test_center.h"
#include "../support/test_common.h"
#include "plugins/dsp_nodes.h"
#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#if defined(__linux__)
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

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
    const auto matrix = create_matrix(center, BandWidth::Full, ChannelMap::identity(1), 1.0f);
    const auto mix = create_mixer(center, BandWidth::Full, 1, 2);
    const auto other_mix = create_mixer(other, BandWidth::Full, 1, 2);
    center.set_name(matrix, name);
    center.set_name(mix, "Mix");
    other.set_name(other_mix, "Mix");
    check(center.find_node("Mix") == mix && other.find_node("Mix") == other_mix, "Per-center name lookup");
    check(center.find_node(name) == matrix, "Lookup before commit preserves spaces and UTF-8");
    center.set_name(mix, "Mix"); // Setting the same name on the same node is a no-op.

    const auto push_node = create_ipush(center, {BandWidth::Full, 1, SampleFormat::S16LE});
    expect_error(RetCode::DUPLICATE, [&] { center.set_name(push_node, name); });
    expect_error(RetCode::EPORT, [&] { center.set_name(mix[1], "port1"); });
    expect_error(RetCode::ENODE, [&] { center.set_name(NodeId::make(999999), "missing"); });
    expect_error(RetCode::ENODE, [&] { center.find_node("mix"); });
    expect_error(RetCode::EPARAM, [&] { center.find_node(""); });
    for (const auto &invalid : {std::string("a\0b", 3), std::string("\xff"), std::string("a\nb")})
        expect_error(RetCode::EPARAM, [&] { center.set_name(push_node, invalid); });
    const std::string longest(4091, 'x');
    const auto long_id = create_player(center, BandWidth::Full, 1);
    center.set_name(long_id, longest);
    expect_error(RetCode::TOOLARGE, [&] { center.set_name(push_node, longest + "x"); });
    create_mixer(center);
    create_mixer(center);
    center.commit();

    // set_name does not dirty a clean draft and works on committed nodes.
    center.set_name(push_node, "push_in");
    check(center.find_node("push_in") == push_node, "Name set on committed node is immediately visible");
    check(center_snapshot(center).find("\"dirty\":false") != std::string::npos,
          "set_name does not dirty the draft");
    center.set_name(push_node, "");
    expect_error(RetCode::ENODE, [&] { center.find_node("push_in"); });

    check_status(client.set_omute(longest, 0, true));
    check_status(client.set_omute(longest + "x", 0, true), RetCode::TOOLARGE);
    check_status(client.set_gain(name, std::numeric_limits<float>::max()));
    check_status(client.set_gain(name, -std::numeric_limits<float>::max()));
    check_status(client.set_gain(name, 0.25f));
    check_status(client.set_gain(std::string("a\0b", 3), 0.25f), RetCode::EPARAM);
    check_status(client.set_gain("mix", 0.25f), RetCode::ENODE);

    // WAV endpoints start anonymous and can be named explicitly without conflicting with each other.
    const auto path = AEREBORN_TEST_DATA "/dukou_excerpt.wav";
    const auto wav1 = create_iwav(center, path);
    const auto wav2 = create_iwav(center, path);
    check_status(client.set_omute("dukou_excerpt.wav", 0, true), RetCode::ENODE);
    center.set_name(wav1, "bgm_a");
    center.set_name(wav2, "bgm_b");
    expect_error(RetCode::DUPLICATE, [&] { center.set_name(wav2, "bgm_a"); });
    check(center.find_node("bgm_b") == wav2, "Failed rename preserves the previous name");
    center.set_name(wav2, "bus:A");
    check_status(client.set_omute("bgm_b", 0, true), RetCode::ENODE);
    check_status(client.set_omute("bus:A", 0, true));

    check(center_snapshot(center).find(u8"\"name\":\" 主音量 \\\"A\\\" \"") != std::string::npos,
          "Snapshot escapes node names");
    center.remove(matrix);
    check_status(client.set_gain(name, 0.5f), RetCode::ENODE);
    const auto replacement = create_matrix(center, BandWidth::Full, ChannelMap::identity(1), 1.0f);
    center.set_name(replacement, name);
    check_status(client.set_gain(name, 0.5f));
    check(center.find_node(name) == replacement, "Removal releases the name immediately");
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
    const auto player = create_player(center, BandWidth::Full, 2);
    const auto player_sink = create_opull(center, {BandWidth::Full, 2, SampleFormat::S16LE});
    const auto tx = create_onet(center, 9, BandWidth::Full, 1);
    const auto rx = create_inet(center, 7, BandWidth::Full, 1);
    center.set_name(mixer, "mixer");
    center.set_name(matrix, "matrix");
    center.set_name(player, "player");
    center.set_name(tx, "tx");
    center.set_name(rx, "rx");
    center.connect(rx[0], mixer[0]);
    center.connect(mixer, matrix);
    center.connect(matrix, tx);
    center.connect(player[1], player_sink);
    center.commit();

    const std::string wav_path = AEREBORN_TEST_DATA "/dukou_excerpt.wav";

    ControlClient client;
    check(!client.connected(), "Fresh ControlClient starts disconnected");
    check(client.set_gain("matrix", 1.0f) == RetCode::ESTATE, "Disconnected control calls return ESTATE");
    check(client.connect(0) == RetCode::EPARAM, "Port 0 is rejected by connect");

    check(client.connect(fixed_port) == RetCode::OK, "ControlClient connects to the fixed loopback port");
    check(client.connected(), "Connected ControlClient reports connected");

    // Client-side validation (never corrupts the connection).
    check(client.set_gain("", 1.0f) == RetCode::EPARAM, "Empty name returns EPARAM");
    check(client.set_gain("matrix", std::numeric_limits<float>::quiet_NaN()) == RetCode::EPARAM, "NaN gain returns EPARAM");
    check(client.set_gain("matrix", std::numeric_limits<float>::infinity()) == RetCode::EPARAM, "Inf gain returns EPARAM");
    check(client.set_imute("", 0, true) == RetCode::EPARAM, "Invalid imute node returns EPARAM");
    check(client.set_imute("mixer", NodeId::invalid_port, true) == RetCode::EPORT, "Overflowed port returns EPORT");
    check(client.set_omute("", 0, true) == RetCode::EPARAM, "Invalid omute node returns EPARAM");
    check(client.set_net_muted("rx", {"127.0.0.1 1 on", "", 3}, true) == RetCode::EPARAM,
          "Whitespace injection in session_ip is rejected");
    check(client.set_net_muted("rx", {"", "bad-ip", 3}, true) == RetCode::EPARAM, "Invalid gateway_ip is rejected");
    check(client.add_net_destination("tx", {"127.0.0.1 5000 1", 5000, 1}) == RetCode::EPARAM,
          "Whitespace injection in destination IP is rejected");
    check(client.add_net_destination("tx", {"224.0.0.1", 5000, 1}) == RetCode::EPARAM, "Multicast IP is rejected");
    check(client.add_net_destination("tx", {"127.0.0.1", 0, 1}) == RetCode::EPARAM, "Destination port 0 is rejected");
    check(client.remove_net_destination("tx", {"0.0.0.0", 5000, 1}) == RetCode::EPARAM, "Unspecified IP is rejected");
    check(client.play("player", "") == RetCode::EPARAM, "Empty play path is rejected");
    check(client.play("player", std::string("a\0b", 3)) == RetCode::EPARAM, "NUL in play path is rejected");
    check(client.play("player", wav_path, 0, false, -0.1f) == RetCode::EPARAM, "Negative play gain is rejected");
    check(client.play("player", wav_path, 0, false, std::numeric_limits<float>::quiet_NaN()) == RetCode::EPARAM,
          "NaN play gain is rejected");
    check(client.stop_play("player", std::string("a\0b", 3)) == RetCode::EPARAM, "NUL in stop_play path is rejected");

    // Server-side exact RetCode round-trips.
    check(client.set_gain("mixer", 0.5f) == RetCode::ETYPE, "set_gain on Mixer returns ETYPE");
    check(client.set_gain("missing", 0.5f) == RetCode::ENODE, "set_gain on missing node returns ENODE");
    check(client.set_imute("mixer", 2, true) == RetCode::EPORT, "Out-of-range input port returns EPORT");
    check(client.set_omute("matrix", 1, true) == RetCode::EPORT, "Out-of-range output port returns EPORT");
    check(client.set_net_muted("mixer", {"", "10.0.0.1", 3}, true) == RetCode::ETYPE, "set_net_muted on Mixer returns ETYPE");
    check(client.add_net_destination("mixer", {"127.0.0.1", 5000, 1}) == RetCode::ETYPE,
          "add_net_destination on Mixer returns ETYPE");
    check(client.remove_net_destination("tx", {"127.0.0.1", 5000, 1}) == RetCode::ECONN,
          "Removing a missing destination returns ECONN");
    check(client.clear_net_destinations("mixer") == RetCode::ETYPE, "clear_net_destinations on Mixer returns ETYPE");
    check(client.play("mixer", wav_path) == RetCode::ETYPE, "play on Mixer returns ETYPE");
    check(client.play("missing", wav_path) == RetCode::ENODE, "play on missing node returns ENODE");
    check(client.play("player", wav_path) == RetCode::ESTATE, "play before start returns ESTATE");
    check(client.stop_play("mixer") == RetCode::ETYPE, "stop_play on Mixer returns ETYPE");

    // Successful gain, mute, net mute, and destination controls.
    check(client.set_gain("matrix", 0.25f) == RetCode::OK, "set_gain succeeds");
    check(center_snapshot(center).find("\"gain\":0.25") != std::string::npos, "Gain updated in snapshot");
    check(client.set_imute("mixer", 1, true) == RetCode::OK, "set_imute succeeds");
    check(client.set_omute("rx", 1, true) == RetCode::OK, "set_omute succeeds");
    check(client.set_imute("mixer", 1, false) == RetCode::OK, "set_imute off succeeds");
    check(client.set_omute("rx", 1, false) == RetCode::OK, "set_omute off succeeds");

    check(client.set_net_muted("rx", {"", "10.0.0.1", 3}, true) == RetCode::OK, "Add wildcard NetRx mute rule");
    check(center_snapshot(center).find("\"gateway_ip\":\"10.0.0.1\",\"send_token\":3") != std::string::npos,
          "Snapshot exposes NetRx mute rule");
    check(client.set_net_muted("rx", {"", "10.0.0.1", 3}, false) == RetCode::OK, "Remove NetRx mute rule");
    check(center_snapshot(center).find("\"gateway_ip\":\"10.0.0.1\"") == std::string::npos,
          "NetRx mute rule removed");

    const NetDestination dest1{"127.0.0.1", 19001, 7};
    const NetDestination dest2{"127.0.0.1", 19002, 8};
    check(client.add_net_destination("tx", dest1) == RetCode::OK, "add_net_destination adds first target");
    check(client.add_net_destination("tx", dest1) == RetCode::DUPLICATE, "Duplicate destination returns DUPLICATE");
    check(client.add_net_destination("tx", dest2) == RetCode::OK, "add_net_destination adds second target");
    {
        const auto snap = center_snapshot(center);
        check(snap.find("\"port\":19001,\"recv_token\":7") != std::string::npos &&
                  snap.find("\"port\":19002,\"recv_token\":8") != std::string::npos,
              "Snapshot exposes both destinations");
    }
    check(client.remove_net_destination("tx", dest1) == RetCode::OK, "remove_net_destination removes first target");
    {
        const auto snap = center_snapshot(center);
        check(snap.find("\"port\":19001") == std::string::npos &&
                  snap.find("\"port\":19002,\"recv_token\":8") != std::string::npos,
              "Only removed destination disappears");
    }
    check(client.clear_net_destinations("tx") == RetCode::OK, "clear_net_destinations clears remaining targets");
    check(center_snapshot(center).find("\"destinations\":[]") != std::string::npos,
          "Snapshot reports empty destinations after clear");
    check(center_snapshot(center).find("\"dirty\":false") != std::string::npos,
          "Remote controls do not dirty the draft");

    // Server-local WAV playback and stop via ControlClient.
    center.start();
    check(client.play("player", wav_path + ".missing") == RetCode::IOFAILED && client.connected(),
          "Missing WAV returns IOFAILED without dropping connection");
    check(client.play("player", wav_path, -1, true, 0.5f) == RetCode::OK, "play starts server-local WAV");
    wait_for([&] {
        return center_snapshot(center).find("\"file\":\"dukou_excerpt.wav\",\"high\":true,\"gain\":0.5") !=
               std::string::npos;
    }, "Snapshot reflects remote WAV playback");
    check(client.play("player", wav_path) == RetCode::BUSY, "Playing an active path returns BUSY");
    std::array<std::int16_t, 480 * 2> played{};
    wait_for([&] {
        const auto frames = pull(center, player_sink, played.data(), 480);
        for (std::size_t i = 0; i < frames * 2; ++i)
            if (played[i] != 0)
                return true;
        return false;
    }, "Remote play produces audible PCM on the player output");
    check(client.stop_play("player", wav_path) == RetCode::OK, "stop_play stops specific path");
    check(client.play("player", wav_path, -1) == RetCode::OK, "play restarts after stopping");
    check(client.stop_play("player") == RetCode::OK, "stop_play with empty path stops all voices");
    wait_for([&] {
        return center_snapshot(center).find("\"file\":\"dukou_excerpt.wav\"") == std::string::npos;
    }, "stop_play clears all active voices");
    check(center_snapshot(center).find("\"dirty\":false") != std::string::npos,
          "Remote play/stop_play do not dirty the draft");

    // Move semantics and disconnect.
    ControlClient moved(std::move(client));
    check(!client.connected() && client.set_gain("matrix", 1.0f) == RetCode::ESTATE, "Moved-from client is inactive");
    check(moved.connected() && moved.set_gain("matrix", 1.0f) == RetCode::OK, "Moved-to client stays connected");

    // Concurrent calls on one ControlClient serialize cleanly.
    std::atomic<bool> ok{true};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t)
    {
        threads.emplace_back([&, t] {
            for (int i = 0; i < 20; ++i)
            {
                const auto rc = (t % 2 == 0) ? moved.set_gain("matrix", 0.5f + 0.01f * static_cast<float>(i))
                                             : moved.set_imute("mixer", 0, (i % 2) == 0);
                if (!rc)
                    ok = false;
            }
        });
    }
    for (auto &thread : threads)
        thread.join();
    check(ok.load(), "Concurrent ControlClient calls succeed cleanly");
    check(moved.set_imute("mixer", 0, false) == RetCode::OK, "Reset mute after concurrency test");
    moved.disconnect();
    check(!moved.connected(), "disconnect clears connected state");
    check(moved.set_gain("matrix", 1.0f) == RetCode::ESTATE, "Calls after disconnect return ESTATE");
}

void control_client_live_audio_and_reconnect()
{
    // 1. Connect before the service starts: initial connect returns IOFAILED, background reconnect attaches once up.
    const auto sender_diag_port = pick_unused_loopback_port();
    ControlClient sender_ctl;
    check(sender_ctl.connect(sender_diag_port) == RetCode::IOFAILED && !sender_ctl.connected(),
          "Initial connect before server startup returns IOFAILED");
    check(sender_ctl.set_gain("gain", 1.0f) == RetCode::IOFAILED,
          "Calls while reconnecting fail fast with IOFAILED");

    auto sender = std::make_unique<AudioCenter>(sender_diag_port, BlockPeriod::INR_05MS);
    check(sender->diag_port() == sender_diag_port, "Sender binds the fixed loopback port");
    wait_for([&] { return sender_ctl.connected(); },
             "Background auto-reconnect connects automatically once server starts");

    AudioCenter receiver(0, BlockPeriod::INR_05MS);
    configure_network(*sender, 0, "127.0.0.2");
    const auto rx_udp_port = configure_network(receiver, 0, "127.0.0.1");

    const PortSpec pcm{BandWidth::Full, 1, SampleFormat::S16LE};
    const auto input = create_ipush(*sender, pcm);
    const auto gain = create_matrix(*sender, BandWidth::Full, ChannelMap::identity(1), 1.0f);
    const auto tx = create_onet(*sender, 5, BandWidth::Full, 1);
    sender->set_name(gain, "gain");
    sender->set_name(tx, "tx");
    sender->connect(input, gain);
    sender->connect(gain, tx);

    const auto rx = create_inet(receiver, 7, BandWidth::Full, 1);
    const auto output = create_opull(receiver, pcm);
    receiver.set_name(rx, "rx");
    receiver.connect(rx[0], output);

    receiver.start();
    sender->start();

    ControlClient receiver_ctl;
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
    check(sender_ctl.add_net_destination("tx", dest) == RetCode::OK, "Add live UDP destination via SDK");
    wait_for([&] { return pump_and_peak() > 4000; }, "Audio arrives after add_net_destination");

    // Reduce gain via SDK and observe lower amplitude.
    check(sender_ctl.set_gain("gain", 0.25f) == RetCode::OK, "Lower gain via SDK");
    wait_for([&] {
        const auto p = pump_and_peak();
        return p > 1000 && p < 3000;
    }, "Lowered gain takes effect on live audio");

    // Mute remote source via SDK -> silence.
    check(receiver_ctl.set_net_muted("rx", {"127.0.0.2", "", 5}, true) == RetCode::OK, "Mute NetRx source via SDK");
    wait_for_silence("NetRx mute silences live audio");
    check(receiver_ctl.set_net_muted("rx", {"127.0.0.2", "", 5}, false) == RetCode::OK, "Unmute NetRx source via SDK");
    wait_for([&] { return pump_and_peak() > 1000; }, "NetRx unmute restores live audio");

    // Clear destinations via SDK -> receiver drains to silence.
    check(sender_ctl.clear_net_destinations("tx") == RetCode::OK, "Clear destinations via SDK");
    wait_for_silence("Clearing destinations stops outgoing stream");

    // 2. Idle disconnect detection + background auto-reconnect after service restart.
    sender.reset();
    wait_for([&] { return !sender_ctl.connected(); },
             "Idle client detects server shutdown automatically");
    check(sender_ctl.set_gain("gain", 1.0f) == RetCode::IOFAILED,
          "Call while server is down returns IOFAILED");
#if defined(__linux__)
    AudioCenter restarted(sender_diag_port);
    check(restarted.diag_port() == sender_diag_port, "Linux rebinds immediately after active shutdown");
    const auto new_mix = create_mixer(restarted, BandWidth::Full, 1, 2);
    restarted.set_name(new_mix, "restarted");
    wait_for([&] { return sender_ctl.connected(); },
             "Background auto-reconnect restores connection without calling connect() again");
    check_status(sender_ctl.set_gain("gain", 1.0f), RetCode::ENODE);
    check_status(sender_ctl.set_imute("restarted", 1, true));
#endif
    sender_ctl.disconnect();
    check(!sender_ctl.connected(), "disconnect stops background auto-reconnect");
    check(sender_ctl.connect(receiver.diag_port()) == RetCode::OK && sender_ctl.connected(),
          "Client can explicitly connect to another port after disconnect");
}

void control_request_timeout()
{
    using asio::ip::tcp;
    asio::io_context io;
    tcp::acceptor listener(io, {asio::ip::address_v4::loopback(), 0});
    ControlClient client;
    check_status(client.connect(listener.local_endpoint().port()));
    auto peer = listener.accept();
    // Read while the request is outstanding. A TCP reset can discard unread bytes on Windows.
    auto result = std::async(std::launch::async, [&] { return client.set_gain("a:b", 0.5f); });
    std::array<char, 64> bytes{};
    asio::error_code error;
    const auto size = asio::read(peer, asio::buffer(bytes), error);
    const char expected[] = "AE\x01\x03\0\0\0\x0d" "\0\x03" "a:bgain 0.5";
    check_status(result.get(), RetCode::TIMEOUT);
    check((error == asio::error::eof || error == asio::error::connection_reset) &&
              std::string(bytes.data(), size) == std::string(expected, sizeof(expected) - 1),
          "One named request, no preliminary lookup or retry");
    client.disconnect();
    check_status(client.set_gain("a:b", 1.0f), RetCode::ESTATE);
}

#if defined(__linux__)
void control_process_restart()
{
    // Fork before either host creates nodes so both start with the same ID counter.
    int sync[2];
    check(socketpair(AF_UNIX, SOCK_STREAM, 0, sync) == 0, "Create host synchronization channel");
    const auto child = fork();
    check(child >= 0, "Start first host");
    const auto gain = [](const Matrix &node) { return node.gain(); };
    if (!child)
    {
        close(sync[0]);
        AudioCenter first(0);
        const auto master = create_matrix(first, BandWidth::Full, ChannelMap::identity(1));
        first.set_name(master, "master");
        const auto port = first.diag_port();
        char byte;
        if (write(sync[1], &port, sizeof(port)) != sizeof(port) || read(sync[1], &byte, 1) != 0)
            _exit(1);
        _exit(with_test_node<Matrix>(first, master, gain) == 0.5f ? 0 : 1);
    }

    close(sync[1]);
    std::uint16_t port;
    check(read(sync[0], &port, sizeof(port)) == sizeof(port), "First host published its port");
    ControlClient client;
    check_status(client.connect(port));
    check_status(client.set_gain("master", 0.5f));
    close(sync[0]); // The child can exit once the response has arrived.
    int status = 0;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status), "First host completed");
    wait_for([&] { return !client.connected(); }, "Detect process exit");

    AudioCenter second(port);
    const auto other = create_matrix(second, BandWidth::Full, ChannelMap::identity(1));
    second.set_name(other, "other");
    wait_for([&] { return client.connected(); }, "Reconnect to second host");
    check_status(client.set_gain("master", 0.25f), RetCode::ENODE);
    const auto master = create_matrix(second, BandWidth::Full, ChannelMap::identity(1));
    second.set_name(master, "master");
    check_status(client.set_gain("master", 0.25f));
    check(with_test_node<Matrix>(second, other, gain) == 1.0f && with_test_node<Matrix>(second, master, gain) == 0.25f,
          "After restart only the matching name changes, even when another node reuses the old ID");
}
#endif

} // namespace

int main(int argc, char **argv)
{
    return run_tests(argc, argv, {
        {"control_node_names", control_node_names},
        {"control_request_timeout", control_request_timeout},
#if defined(__linux__)
        {"control_process_restart", control_process_restart},
#endif
        {"control_client_validation_and_controls", control_client_validation_and_controls},
        {"control_client_live_audio_and_reconnect", control_client_live_audio_and_reconnect},
    });
}
