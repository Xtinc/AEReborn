#include "audio_plugins.h"
#include "tests/support/test_center.h"
#include "app/net_service.h"
#include "net/jitter_buffer.h"
#include "core/sinc_resampler.h"
#include "plugins/net_node.h"
#include "tests/support/test_harness.h"
#include <asio/io_context.hpp>
#include <asio/ip/udp.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <string>
#include <vector>

namespace
{
using namespace aereborn;
using namespace aereborn::test;
using namespace std::chrono_literals;
using asio::ip::udp;

std::uint16_t unused_udp_port()
{
    asio::io_context io;
    const udp::socket socket(io, udp::endpoint(udp::v4(), 0));
    return socket.local_endpoint().port();
}

udp::endpoint configure_loopback(AudioCenter &center)
{
    const auto port = configure_network(center, 0, "127.0.0.1");
    return {asio::ip::address_v4::loopback(), port};
}

void close_to(double actual, double expected)
{
    check(std::abs(actual - expected) < 1e-8, "Unexpected formula result");
}

void network_protocol()
{
    // AudioDriver DataPacket on little-endian hosts, with one stereo PCM frame.
    const std::array<std::uint8_t, 28> legacy{{0xB7, 1, 2, 2, 0x80, 0xBB, 0, 0,
        0x2A, 0, 0, 0, 0x0A, 0x01, 0xA8, 0xC0, 0xE8, 0x03, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0x7F}};
    const PacketHeader expected{1, 2, 2, BandWidth::Full, 42, 0xC0A8010A, 1000, false};
    std::array<std::uint8_t, net_header_size> header{};
    encode_net_header(header.data(), expected);
    check(std::equal(header.begin(), header.end(), legacy.begin()), "Legacy header bytes match");
    AudioPacket packet;
    check(parse_net_packet({legacy.data(), legacy.size()}, packet) == ParseResult::Pcm, "Decode legacy packet");
    check(packet.header.send_token == 1 && packet.header.recv_token == 2 && !packet.header.high &&
          packet.header.channels == 2 && packet.header.rate == BandWidth::Full && packet.header.sequence == 42 &&
          packet.header.session_ip == 0xC0A8010A && packet.header.timestamp == 1000 && packet.frames == 1 &&
          packet.pcm[3] == 0x7F, "Read each field and the legacy PCM payload");
    auto changed = legacy;
    changed[0] = 0xB3;
    check(parse_net_packet({changed.data(), changed.size()}, packet) == ParseResult::Pcm && !packet.header.high,
          "Legacy low");
    changed[0] = 0xBB;
    check(parse_net_packet({changed.data(), changed.size()}, packet) == ParseResult::Pcm && packet.header.high,
          "Legacy high");
    changed[0] = 0xBF;
    check(parse_net_packet({changed.data(), changed.size()}, packet) == ParseResult::Pcm && !packet.header.high,
          "Reserved normal");
    changed[0] = 0xB9;
    check(parse_net_packet({changed.data(), changed.size()}, packet) == ParseResult::UnsupportedCodec, "Drop Opus");
    check(parse_net_packet({legacy.data(), legacy.size() - 1}, packet) == ParseResult::Invalid,
          "Reject incomplete PCM frame");
    changed = legacy;
    changed[3] = 8;
    check(parse_net_packet({changed.data(), changed.size()}, packet) == ParseResult::Invalid, "Reject over two channels");

    const auto select = [](BandWidth rate, BlockPeriod graph = BlockPeriod::INR_40MS) {
        return net_packet_period({rate, 2, SampleFormat::F32P}, graph);
    };
    check(select(BandWidth::Full) == BlockPeriod::INR_05MS, "48 kHz stereo uses 5 ms");
    check(select(BandWidth::Wide) == BlockPeriod::INR_20MS, "16 kHz stereo uses 20 ms");
    check(select(BandWidth::UltraFull) == BlockPeriod::INR_02MS, "96 kHz stereo uses 2 ms");
    check(select(BandWidth::Full, BlockPeriod::INR_02MS) == BlockPeriod::INR_02MS, "Respect a shorter tick");
    const auto fraction = net_packet_period({BandWidth::CDQuality, 2, SampleFormat::F32P}, BlockPeriod::INR_40MS);
    check(block_frames(BandWidth::CDQuality, fraction, 0) == 221 &&
          block_frames(BandWidth::CDQuality, fraction, 1) == 220, "Preserve fractional frames");

    const PortSpec spec{BandWidth::Full, 2, SampleFormat::F32P};
    NetTx sender(spec);
    NetRx receiver(spec);
    constexpr auto invalid_period = static_cast<BlockPeriod>(3);
    expect_error(RetCode::EPARAM, [&] { sender.prepare(invalid_period); });
    expect_error(RetCode::EPARAM, [&] { receiver.prepare(invalid_period); });
}

void network_jitter()
{
    JitterStats timing;
    constexpr double margin = AEREBORN_OS_WINDOWS ? 2.0 : 1.5;
    constexpr double floor = 3.5 + margin;
    close_to(timing.floor_ms(5, 2), floor);
    close_to(timing.floor_ms(40, 10), 25.0 + margin);
    close_to(timing.target_ms(5, 2), floor);
    const auto start = NetClock::now();
    timing.observe(start, 100);
    timing.observe(start + 13ms, 105);
    close_to(timing.jitter_ms(), 0.5);
    close_to(timing.peak_ms(), 8.0);
    close_to(timing.target_ms(5, 2), floor + 8.0);
    timing.observe(start + 8013ms, 8105);
    close_to(timing.jitter_ms(), 0.46875);
    close_to(timing.peak_ms(), 8.0 * std::exp(-1.0));
    close_to(timing.target_ms(5, 2), floor + 8.0 * std::exp(-1.0));
    timing.observe(start + 8513ms, 8110);
    close_to(timing.target_ms(5, 2), 120.0);
    timing.break_timing();
    timing.observe(start + 16513ms, 9000);
    close_to(timing.peak_ms(), 495.0 * std::exp(-1.0));

    JitterBuffer buffer(BandWidth::Full, 1);
    const auto last = std::numeric_limits<std::uint32_t>::max();
    buffer.reset(last);
    const std::uint8_t pcm[2]{0, 32};
    const auto push = [&](std::uint32_t seq) {
        const AudioPacket packet{{3, 4, 1, BandWidth::Full, seq, 0, 0, false}, 1, {pcm, 2}};
        const auto admission = buffer.classify(seq);
        if (admission == JitterBuffer::Admission::Accept)
            buffer.push(packet);
        return admission;
    };
    check(push(0) == JitterBuffer::Admission::Accept, "Accept next-epoch packet in window");
    check(push(0) == JitterBuffer::Admission::Duplicate, "Identify a duplicate");
    check(push(last - 1) == JitterBuffer::Admission::Late, "Discard older than next sequence");
    check(push(last + static_cast<std::uint32_t>(JitterBuffer::slots)) == JitterBuffer::Admission::OutsideWindow,
          "Bound reorder distance");
    AudioPacket front;
    check(buffer.front(front) == JitterBuffer::Next::Missing && buffer.contiguous_frames() == 0,
          "Buffered frames beyond a gap are not contiguous");
    check(push(last) == JitterBuffer::Admission::Accept && buffer.contiguous_frames() == 2, "Accept and reorder");
    check(buffer.front(front) == JitterBuffer::Next::Packet && front.header.sequence == last, "Read before wrap");
    buffer.advance();
    check(buffer.front(front) == JitterBuffer::Next::Packet && front.header.sequence == 0, "Read after wrap");
    buffer.advance();
    check(buffer.front(front) == JitterBuffer::Next::Empty, "Separate empty from sequence gap");
    buffer.reset(11);
    check(push(12) == JitterBuffer::Admission::Accept, "Wait for packet 11");
    buffer.advance();
    check(push(11) == JitterBuffer::Admission::Late, "Drop after the cursor advances at the deadline");
}

void network_clock_drift()
{
    constexpr auto rate = BandWidth::Full;
    constexpr std::size_t batch = 240;
    constexpr std::size_t target = 480;
    for (const auto drift : {-500.0, 500.0})
    {
        AsrcController control;
        double fill = target;
        for (unsigned i = 0; i < 6000; ++i)
        {
            const auto before = static_cast<std::size_t>(std::lround(fill));
            fill += batch * (1.0 + drift / ppm_per_unit - control.scale());
            check(fill >= batch, "Stay above one batch at steady clock drift");
            const auto after = static_cast<std::size_t>(std::lround(fill));
            control.update(before, after, target, rate, batch, rate);
        }
        check(std::abs(control.drift_ppm() - drift) <= 75, "Converge at +/- 500 ppm");
        control.reset_filter();
        check(std::abs(control.drift_ppm() - drift) <= 75, "Hard trim preserves estimated crystal drift");
    }
}

bool saw_signal(AudioCenter &center, NodeId sink, unsigned channels, bool both = false)
{
    std::array<std::uint8_t, 4096> bytes{};
    const auto frames = pull(center, sink, bytes.data(), bytes.size() / (2 * channels));
    for (std::size_t frame = 0; frame < frames; ++frame)
    {
        const auto *sample = bytes.data() + frame * channels * 2;
        if (sample[1] > 8 && sample[1] < 100 &&
            (!both || std::abs(static_cast<int>(sample[1]) - static_cast<int>(sample[3])) <= 1))
            return true;
    }
    return false;
}

void network_loopback()
{
    const PortSpec mono{BandWidth::Full, 1, SampleFormat::S16LE};
    const PortSpec stereo{BandWidth::Wide, 2, SampleFormat::S16LE};
    AudioCenter send(BlockPeriod::INR_05MS);
    AudioCenter receive(BlockPeriod::INR_05MS);
    expect_error(RetCode::EPARAM, [&] { create_onet(send, 9, BandWidth::Unknown, 1); });
    expect_error(RetCode::EPARAM, [&] { create_inet(receive, 9, BandWidth::Wide, 3); });
    expect_error(RetCode::ESTATE, [&] { create_onet(send, 9); });
    expect_error(RetCode::ESTATE, [&] { create_inet(receive, 9); });

    const auto port = unused_udp_port();
    const auto check_invalid_configuration = [&] {
        const std::string invalid_addresses[]{"", "invalid", "::1", "0.0.0.0", "239.1.2.3", "255.255.255.255",
                                              std::string("127.0.0.1") + '\0'};
        for (const auto &ip : invalid_addresses)
            expect_error(RetCode::EPARAM, [&] { configure_network(receive, 0, ip); });
    };
    check_invalid_configuration();
    expect_error(RetCode::ESTATE, [&] { create_inet(receive, 9); });
    check(configure_network(receive, port, "127.0.0.1") == port, "Return the requested port after binding");
    check(configure_network(receive, 0, "127.0.0.1") == port, "Zero reuses the fixed port");
    check_invalid_configuration();
    expect_error(RetCode::BUSY, [&] { configure_network(receive, 0, "127.0.0.2"); });
    const auto send_port = configure_network(send, 0, "127.0.0.1");
    check(send_port != 0 && send_port != port, "The system assigns a free UDP port");
    check(configure_network(send, 0, "127.0.0.1") == send_port, "Zero reuses the assigned port");
    check(configure_network(send, send_port, "127.0.0.1") == send_port, "The assigned port matches explicitly");
    expect_error(RetCode::BUSY, [&] { configure_network(receive, send_port, "127.0.0.1"); });
    {
        AudioCenter collision;
        expect_error(RetCode::IOFAILED, [&] { configure_network(collision, port, "127.0.0.1"); });
        expect_error(RetCode::ESTATE, [&] { create_inet(collision, 9); });
        const auto retry_port = configure_network(collision, 0, "127.0.0.1");
        check(retry_port != 0 && retry_port != port && retry_port != send_port,
              "Retry with an ephemeral port after a bind failure");
    }

    const auto input = create_ipush(send, mono);
    const auto tx = create_onet(send, 9, BandWidth::Full, 1);
    const auto second_tx = create_onet(send, 10, BandWidth::Full, 1);
    const auto first_rx = create_inet(receive, 9, BandWidth::Wide, 2);
    const auto second_rx = create_inet(receive, 10, BandWidth::Wide, 2);
    expect_error(RetCode::BUSY, [&] { create_onet(send, 9); });
    expect_error(RetCode::BUSY, [&] { create_inet(receive, 9); });
    expect_error(RetCode::EPARAM, [&] { create_onet(send, 8, BandWidth::Full, 3); });
    const auto matrix = create_matrix(send, BandWidth::Full, ChannelMap::identity(1));
    check_status(set_high_priority(send, tx[1], true), RetCode::EPORT);
    check_status(set_high_priority(send, matrix[1], true), RetCode::EPORT);
    check_status(set_high_priority(send, matrix, true), RetCode::ETYPE);
    check_status(add_net_destination(send, tx, {"239.1.2.3", port, 9}), RetCode::EPARAM);
    check_status(add_net_destination(send, tx, {"127.0.0.1", 0, 9}), RetCode::EPARAM);
    const NetDestination first{"127.0.0.1", port, 9};
    const NetDestination second{"127.0.0.1", port, 10};
    check_status(add_net_destination(send, tx, first));
    check_status(add_net_destination(send, tx, first), RetCode::DUPLICATE);
    check_status(add_net_destination(send, tx, second));
    check_status(add_net_destination(send, second_tx, first));

    const auto sink0 = create_opull(receive, stereo);
    const auto sink1 = create_opull(receive, stereo);
    const auto sink2 = create_opull(receive, stereo);
    const auto sink3 = create_opull(receive, stereo);
    send.connect(input, tx);
    send.connect(input, second_tx);
    receive.connect(first_rx[0], sink0);
    receive.connect(first_rx[1], sink1);
    receive.connect(second_rx[0], sink2);
    receive.connect(second_rx[1], sink3);
    check_status(set_muted(receive, first_rx, {"not-an-ip", "", 9}, true), RetCode::EPARAM);
    check_status(set_muted(receive, first_rx, {"", "::1", 9}, true), RetCode::EPARAM);
    check_status(set_muted(receive, first_rx, {"", "", 9}, true));
    check_status(set_muted(receive, first_rx, {"127.0.0.1", "127.0.0.2", 10}, true));
    check_status(set_high_priority(send, tx, true));
    receive.start();
    send.start();
    const auto send_json = center_snapshot(send);
    check(send_json.find("\"packets_sent\":0") != std::string::npos, "Silent at startup");
    check(send_json.find("\"listen_port\":" + std::to_string(send_port) + ',') != std::string::npos,
          "Diagnostics report the assigned port");

    std::array<std::uint8_t, 480> pcm{};
    for (std::size_t i = 1; i < pcm.size(); i += 2)
        pcm[i] = 32;
    const auto feed = [&] { push(send, input, pcm.data(), 240); };
    bool normal = false;
    bool fanout = false;
    bool muted_signal = false;
    wait_for([&] {
        feed();
        normal |= saw_signal(receive, sink0, 2, true);
        fanout |= saw_signal(receive, sink3, 2, true);
        muted_signal |= saw_signal(receive, sink1, 2);
        return normal && fanout;
    }, "Two tokens, fan-out, high and normal ports, and 48 kHz mono to 16 kHz stereo");
    check(!muted_signal, "A source can be muted before it first appears");
    const auto json = center_snapshot(receive);
    check(json.find("\"net_rx\"") != std::string::npos && json.find("\"muted\":true") != std::string::npos,
          "Diagnostic source state is visible");
    check(json.find("\"mute_rules\":[{\"session_ip\":\"\",\"gateway_ip\":\"\",\"send_token\":9},"
                    "{\"session_ip\":\"127.0.0.1\",\"gateway_ip\":\"127.0.0.2\",\"send_token\":10}]") != std::string::npos &&
          json.find("\"loss_pct\"") == std::string::npos, "Report wildcard and exact mute rules without derived loss");
    check(json.find("\"sources\":[{\"session_ip\":\"127.0.0.1\",\"gateway_ip\":\"127.0.0.1\"") != std::string::npos,
          "Report source addresses in dotted decimal");

    check_status(set_muted(receive, first_rx, {"", "", 9}, false));
    wait_for([&] {
        feed();
        return saw_signal(receive, sink1, 2, true);
    }, "Clear pre-mute while streaming");
    check_status(set_high_priority(send, tx, false));
    wait_for([&] {
        feed();
        return saw_signal(receive, sink2, 2, true);
    }, "Apply priority change without committing");
    const NetDestination incomplete[]{{"", port, 9}, {"", port, 0}, {"", 0, 9}};
    for (const auto &destination : incomplete)
        check_status(remove_net_destination(send, tx, destination), RetCode::EPARAM);
    check_status(add_net_destination(send, tx, first), RetCode::DUPLICATE);
    check_status(remove_net_destination(send, tx, second));
    check_status(remove_net_destination(send, tx, second), RetCode::ECONN);
    check_status(remove_net_destination(send, tx));
    check_status(remove_net_destination(send, tx, first), RetCode::ECONN);
    send.remove(tx); // Old running plan still holds the node until its next publication.
    check(static_cast<bool>(create_onet(send, 9, BandWidth::Full, 1)), "Reuse the send token after live remove");
    receive.remove(second_rx);
    check(static_cast<bool>(create_inet(receive, 10, BandWidth::Wide, 2)), "Reuse the receive token after live remove");
    send.stop();
    receive.stop();
    receive.start();
    check(center_snapshot(receive).find("\"sources\":[]") != std::string::npos, "Restart clears old sessions");
}

void network_shared_rx_scratch()
{
    asio::io_context io;
    udp::socket socket(io, udp::endpoint(udp::v4(), 0));
    AudioCenter center;
    const auto destination = configure_loopback(center);
    const auto rate = BandWidth::Full;
    const PortSpec spec{rate, 2, SampleFormat::S16LE};
    const auto receiver = create_inet(center, 17, rate, 2);
    const auto normal = create_opull(center, spec);
    const auto high = create_opull(center, spec);
    center.connect(receiver[0], normal);
    center.connect(receiver[1], high);
    center.start();

    const auto packet_frames = max_block_frames(rate, BlockPeriod::INR_40MS);
    std::vector<std::uint8_t> mono_packet(net_header_size + packet_frames * 2);
    std::vector<std::uint8_t> stereo_packet(net_header_size + packet_frames * 4);
    for (std::size_t frame = 0; frame < packet_frames; ++frame)
    {
        write_le(mono_packet.data() + net_header_size + frame * 2, std::uint16_t{512});
        write_le(stereo_packet.data() + net_header_size + frame * 4, std::uint16_t{1024});
        write_le(stereo_packet.data() + net_header_size + frame * 4 + 2, std::uint16_t{2048});
    }
    const auto saw_pair = [&](NodeId sink, int left, int right) {
        std::array<std::uint8_t, 4096> samples{};
        const auto frames = pull(center, sink, samples.data(), samples.size() / 4);
        for (std::size_t frame = 0; frame < frames; ++frame)
            if (std::abs(read_le<std::uint16_t>(samples.data() + frame * 4) - left) < 64 &&
                std::abs(read_le<std::uint16_t>(samples.data() + frame * 4 + 2) - right) < 64)
                return true;
        return false;
    };
    std::uint32_t sequence = 0;
    auto last = NetTimePoint{};
    wait_for([&] {
        const auto now = NetClock::now();
        if (now - last >= 40ms)
        {
            last = now;
            for (std::uint8_t token = 0; token < NetRx::slot_count; ++token)
            {
                const bool priority = token % 2 != 0;
                const auto channels = static_cast<std::uint8_t>(priority ? 2 : 1);
                auto &packet = priority ? stereo_packet : mono_packet;
                encode_net_header(packet.data(), {token, 17, channels, rate, sequence, 0, sequence * 40u, priority});
                check(socket.send_to(asio::buffer(packet), destination) == packet.size(), "Send concurrent PCM sources");
            }
            ++sequence;
        }
        const auto normal_ok = saw_pair(normal, 2048, 2048);
        const auto high_ok = saw_pair(high, 4096, 8192);
        return normal_ok && high_ok;
    }, "Eight interleaved mono and stereo sources retain their samples and priority routes");
}

void network_tx_periods()
{
    check(net_poll_interval(BlockPeriod::INR_02MS) == 1ms && net_poll_interval(BlockPeriod::INR_05MS) == 2ms &&
              net_poll_interval(BlockPeriod::INR_10MS) == 5ms && net_poll_interval(BlockPeriod::INR_20MS) == 5ms &&
              net_poll_interval(BlockPeriod::INR_40MS) == 5ms,
          "The shared send and receive clock clamps the half-period to 1–5 ms");
    const PortSpec spec{BandWidth::Full, 2, SampleFormat::S16LE};
    for (const auto period : {BlockPeriod::INR_02MS, BlockPeriod::INR_05MS, BlockPeriod::INR_10MS})
    {
        asio::io_context io;
        udp::socket socket(io, udp::endpoint(udp::v4(), 0));
        socket.non_blocking(true);
        AudioCenter center(period);
        configure_loopback(center);
        const auto source = create_ipush(center, spec);
        const auto tx = create_onet(center, 14, spec.bandwidth, spec.channels);
        center.connect(source, tx);
        check_status(add_net_destination(center, tx, {"127.0.0.1", socket.local_endpoint().port(), 21}));
        center.start();

        const auto block = max_block_frames(spec.bandwidth, period);
        const auto packet_frames = period == BlockPeriod::INR_02MS ? 96u : 240u;
        std::vector<std::uint8_t> audio(block * 4, 0x20);
        check(push(center, source, audio.data(), block) == block, "Accept one graph block for transmission");
        for (std::uint32_t sequence = 0; sequence < block / packet_frames; ++sequence)
        {
            udp::endpoint peer;
            std::array<std::uint8_t, net_max_tx_bytes> bytes{};
            std::size_t size = 0;
            wait_for([&] {
                asio::error_code error;
                size = socket.receive_from(asio::buffer(bytes), peer, 0, error);
                check(!error || error == asio::error::would_block || error == asio::error::try_again,
                      "Receive the graph block as UDP");
                return size != 0;
            }, "Send each packet without accumulating additional graph blocks");
            AudioPacket packet;
            check(parse_net_packet({bytes.data(), size}, packet) == ParseResult::Pcm &&
                      packet.header.sequence == sequence && packet.frames == packet_frames &&
                      std::equal(packet.pcm.begin(), packet.pcm.end(), audio.begin()),
                  "2 ms and 5 ms graph blocks send whole, and 10 ms splits into two 5 ms packets");
        }
    }
}

void network_tx_tail()
{
    asio::io_context io;
    udp::socket socket(io, udp::endpoint(udp::v4(), 0));
    socket.non_blocking(true);
    AudioCenter center(BlockPeriod::INR_05MS);
    const auto sender = configure_loopback(center);
    const PortSpec spec{BandWidth::UltraFull, 2, SampleFormat::S16LE};
    const auto source = create_ipush(center, spec);
    const auto tx = create_onet(center, 14, spec.bandwidth, spec.channels);
    center.connect(source, tx);
    check_status(add_net_destination(center, tx, {"127.0.0.1", socket.local_endpoint().port(), 21}));
    center.start();
    const std::size_t block = 480;
    std::array<std::uint8_t, block * 4> audio{};
    for (std::size_t i = 1; i < audio.size(); i += 2)
        audio[i] = 32;
    check(push(center, source, audio.data(), block) == block, "Accept one 5 ms graph block");

    udp::endpoint peer;
    std::array<std::uint8_t, net_max_tx_bytes> bytes{};
    for (std::uint32_t sequence = 0; sequence < 3; ++sequence)
    {
        std::size_t size = 0;
        wait_for([&] {
            asio::error_code error;
            size = socket.receive_from(asio::buffer(bytes), peer, 0, error);
            check(!error || error == asio::error::would_block || error == asio::error::try_again,
                  "Receive sender datagram");
            return size != 0;
        }, "Wake from idle and flush the last partial packet");
        AudioPacket packet;
        check(parse_net_packet({bytes.data(), size}, packet) == ParseResult::Pcm && packet.frames == 192 &&
              packet.header.sequence == sequence && packet.header.recv_token == 21, "96 kHz stereo packet geometry");
        check(peer == sender && packet.header.session_ip == sender.address().to_v4().to_uint(),
              "Send from the configured port and include the configured session address");
        const auto data_frames = sequence == 2 ? 96u : 192u;
        for (std::size_t frame = 0; frame < packet.frames; ++frame)
            check(packet.pcm[frame * 4 + 1] == (frame < data_frames ? 32 : 0),
                  "Send tail samples followed by silence");
    }
    std::this_thread::sleep_for(15ms);
    const auto snapshot = center_snapshot(center);
    check(snapshot.find("\"packets_sent\":3") != std::string::npos, "Stop sending after one tail");
    check(snapshot.find("\"net_tx\":{\"send_token\":14,\"high_priority\":false,\"listen_port\":" +
                         std::to_string(sender.port()) + ",\"session_ip\":\"127.0.0.1\"") != std::string::npos,
          "A sender-only snapshot identifies its UDP socket and session address");
    const auto tx_fields = snapshot.find("\"net_tx\"");
    const auto queue_start = snapshot.rfind("\"queue\"", tx_fields);
    check(queue_start != std::string::npos, "Expose the sender queue");
    const auto queue = snapshot.substr(queue_start, tx_fields - queue_start);
    check(snapshot.find("\"packet_frames\"") == std::string::npos && queue.find("\"bound\"") == std::string::npos &&
          queue.find("\"online\"") == std::string::npos,
          "The sender queue omits the derived binding and online fields");
}

void network_rx_deadline()
{
    asio::io_context io;
    udp::socket socket(io, udp::endpoint(udp::v4(), 0));
    AudioCenter center(BlockPeriod::INR_05MS);
    const auto destination = configure_loopback(center);
    const auto rx = create_inet(center, 7, BandWidth::Full, 1);
    const auto sink = create_opull(center, {BandWidth::Full, 1, SampleFormat::S16LE});
    center.connect(rx, sink);
    center.start();

    std::array<std::uint8_t, net_header_size + 1920> bytes{};
    for (std::size_t i = net_header_size + 1; i < bytes.size(); i += 2)
        bytes[i] = 32;
    const auto send = [&](std::uint32_t seq, std::uint64_t timestamp) {
        encode_net_header(bytes.data(), {5, 7, 1, BandWidth::Full, seq, 0, timestamp, false});
        check(socket.send_to(asio::buffer(bytes), destination) == bytes.size(), "Send 20 ms PCM");
    };
    send(400, 1000);
    send(402, 1040);
    send(401, 1020);
    send(404, 1080);
    wait_for([&] {
        const auto snapshot = center_snapshot(center);
        return snapshot.find("\"ooo_packets\":1") != std::string::npos &&
               snapshot.find("\"lost_packets\":1") != std::string::npos;
    }, "Reorder one packet and conceal one confirmed gap");
    send(403, 1060);
    send(0, 1100);
    send(1, 1120);
    wait_for([&] { return center_snapshot(center).find("\"late_packets\":3") != std::string::npos; },
             "Reject packets older than the committed cursor, including a low-sequence pair");
}

void network_rx_window_recovery()
{
    asio::io_context io;
    udp::socket socket(io, udp::endpoint(udp::v4(), 0));
    AudioCenter center(BlockPeriod::INR_02MS);
    const auto destination = configure_loopback(center);
    const auto rx = create_inet(center, 7, BandWidth::Full, 1);
    const auto sink = create_opull(center, {BandWidth::Full, 1, SampleFormat::S16LE});
    center.connect(rx, sink);
    center.start();

    std::array<std::uint8_t, net_header_size + 192> bytes{};
    const auto send = [&](std::uint32_t seq, std::uint64_t timestamp, BandWidth rate = BandWidth::Full) {
        encode_net_header(bytes.data(), {5, 7, 1, rate, seq, 0, timestamp, false});
        check(socket.send_to(asio::buffer(bytes), destination) == bytes.size(), "Send recovery test PCM");
    };
    const auto resumed = static_cast<std::uint32_t>(JitterBuffer::slots) + 3;
    send(0, 1000);
    send(resumed, 1134);
    send(resumed, 1134, BandWidth::SemiSuperWide);
    wait_for([&] {
        const auto snapshot = center_snapshot(center);
        return snapshot.find("\"rx_packets\":1") != std::string::npos &&
               snapshot.find("\"dropped_packets\":2") != std::string::npos &&
               snapshot.find("\"rate\":48000") != std::string::npos;
    }, "Reject in-flight forward jumps even when they carry a different format");

    send(1, 1002);
    wait_for([&] {
        const auto snapshot = center_snapshot(center);
        return snapshot.find("\"rx_packets\":2") != std::string::npos &&
               snapshot.find("\"jitter_buffer_ms\":0,") != std::string::npos;
    }, "Drain the jitter window before testing a forward jump");
    for (std::size_t i = net_header_size + 1; i < bytes.size(); i += 2)
        bytes[i] = 32;
    const auto resumed_at = NetClock::now();
    send(resumed, 1004);
    wait_for([&] {
        const auto snapshot = center_snapshot(center);
        return snapshot.find("\"rx_packets\":3") != std::string::npos &&
               snapshot.find("\"dropped_packets\":2") != std::string::npos &&
               snapshot.find("\"rate\":48000") != std::string::npos;
    }, "Accept a forward jump as soon as the jitter window is empty");
    auto sequence = resumed;
    auto last_sent = resumed_at;
    wait_for([&] {
        if (saw_signal(center, sink, 1))
            return true;
        const auto now = NetClock::now();
        if (now - last_sent >= 2ms)
        {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - resumed_at).count();
            send(++sequence, 1004 + static_cast<std::uint64_t>(elapsed));
            last_sent = now;
        }
        return false;
    }, "Resume PCM after losing an entire reorder window");
}

void network_mute_window()
{
    asio::io_context io;
    udp::socket socket(io, udp::endpoint(udp::v4(), 0));
    AudioCenter center(BlockPeriod::INR_10MS);
    const auto destination = configure_loopback(center);
    const auto rx = create_inet(center, 7, BandWidth::Full, 2);
    const auto sink = create_opull(center, {BandWidth::Full, 2, SampleFormat::S16LE});
    const NetSourceId source{"0.0.0.0", "127.0.0.1", 5};
    center.connect(rx[1], sink);
    center.start();

    std::array<std::uint8_t, net_header_size + 960> bytes{};
    const auto send = [&](std::uint32_t seq) {
        const auto timestamp =
            std::chrono::duration_cast<std::chrono::milliseconds>(NetClock::now().time_since_epoch()).count();
        encode_net_header(bytes.data(), {5, 7, 2, BandWidth::Full, seq, 0, static_cast<std::uint64_t>(timestamp), true});
        check(socket.send_to(asio::buffer(bytes), destination) == bytes.size(), "Send test PCM");
    };
    send(0);
    send(1);
    wait_for([&] { return center_snapshot(center).find("\"phase\":\"playing\"") != std::string::npos; },
             "Start a live high-priority source");
    check_status(set_muted(center, rx, source, true));
    check(center_snapshot(center).find("\"mute_rules\":[{\"session_ip\":\"0.0.0.0\",\"gateway_ip\":\"127.0.0.1\",\"send_token\":5}]") !=
              std::string::npos,
          "A literal zero address is reported as an exact selector");

    for (std::size_t i = net_header_size + 1; i < bytes.size(); i += 2)
        bytes[i] = 32;
    send(2);
    wait_for([&] { return center_snapshot(center).find("\"rx_packets\":3") != std::string::npos; },
             "Receive one packet while muted");
    check_status(set_muted(center, rx, source, true));
    check(center_snapshot(center).find("\"buffered_ms\":5,\"jitter_buffer_ms\":5,\"playout_buffer_ms\":0") != std::string::npos,
          "Repeating the mute rule preserves the buffered packet");
    check_status(set_muted(center, rx, source, false));
    check(center_snapshot(center).find("\"phase\":\"priming\"") != std::string::npos,
          "One 5 ms packet is insufficient to unmute a 10 ms graph");
    check_status(set_muted(center, rx, source, true));

    for (std::uint32_t seq = 3; seq < 14; ++seq)
        send(seq);
    std::string snapshot;
    wait_for([&] {
        snapshot = center_snapshot(center);
        return snapshot.find("\"rx_packets\":14") != std::string::npos;
    }, "Receive the full burst while muted");
    check(snapshot.find("\"dropped_packets\":0") != std::string::npos &&
          snapshot.find("\"lost_packets\":0") != std::string::npos, "Window trimming is not packet loss");
    check(!saw_signal(center, sink, 2), "The muted high-priority source stays silent");

    check_status(set_muted(center, rx, source, false));
    check(center_snapshot(center).find("\"phase\":\"playing\"") != std::string::npos,
          "Unmute resumes the buffered source inside the control command");
    constexpr std::size_t block_frames = 480;
    std::array<std::uint8_t, block_frames * 4> block{};
    wait_for([&] {
        if (pull(center, sink, block.data(), block_frames) != block_frames)
            return false;
        return std::any_of(block.begin(), block.end(), [](std::uint8_t byte) { return byte != 0; });
    }, "Play buffered PCM without another UDP packet");
    for (std::size_t frame = block_frames / 2; frame < block_frames; ++frame)
        check(block[frame * 4 + 1] > 8 && block[frame * 4 + 3] > 8,
              "The first audible block has PCM beyond the first 5 ms");
}

void network_legacy_receive()
{
    asio::io_context io;
    udp::socket socket(io, udp::endpoint(udp::v4(), 0));
    AudioCenter center(BlockPeriod::INR_10MS);
    const auto destination = configure_loopback(center);
    const auto rx = create_inet(center, 17, BandWidth::Full, 1);
    const auto sink = create_opull(center, {BandWidth::Full, 1, SampleFormat::S16LE});
    center.connect(rx, sink);
    center.start();

    // Use directly populated wire bytes to exercise compatibility independently of the encoder.
    std::vector<std::uint8_t> bytes(7704, 0);
    bytes[0] = 0xB3;
    bytes[1] = 3;
    bytes[2] = 17;
    bytes[3] = 2;
    bytes[4] = 0x80;
    bytes[5] = 0xBB;
    for (std::size_t i = net_header_size + 1; i < bytes.size(); i += 2)
        bytes[i] = 32;
    const auto send = [&](std::uint32_t sequence, std::uint64_t timestamp) {
        write_le(bytes.data() + 8, sequence);
        write_le(bytes.data() + 16, timestamp);
        check(socket.send_to(asio::buffer(bytes), destination) == bytes.size(), "Send legacy UDP packet");
    };

    send(100, 1000);
    wait_for([&] { return saw_signal(center, sink, 1); }, "Legacy 40 ms stereo packet mixes down to mono");
    bytes[0] = 0xB1;
    send(101, 1040);
    wait_for([&] { return center_snapshot(center).find("\"dropped_unsupported_codec\":1") != std::string::npos; },
             "Unsupported packets are counted");

    // Same SourceKey changes to 16 kHz mono. The receiver must replace its DSP and queue geometry.
    bytes.resize(net_header_size + 1280);
    bytes[0] = 0xB7;
    bytes[3] = 1;
    bytes[4] = 0x80;
    bytes[5] = 0x3E;
    send(101, 1040);
    wait_for([&] {
        return center_snapshot(center).find("\"rate\":16000,\"channels\":1") != std::string::npos;
    }, "Detect format change on the same remote sender");
    wait_for([&] { return saw_signal(center, sink, 1); }, "Legacy 16 kHz mono format plays at 48 kHz");

    wait_for([&] { return center_snapshot(center).find("\"phase\":\"standby\"") != std::string::npos; },
             "Pause after the legacy sender stops");
    check(center_snapshot(center).find("\"lost_packets\":0") != std::string::npos,
          "Intentional silence does not consume sequence numbers");
    send(0, 2000);
    wait_for([&] {
        return center_snapshot(center).find("\"phase\":\"playing\"") != std::string::npos &&
               saw_signal(center, sink, 1);
    }, "Legacy sender restarts with sequence zero");
}
} // namespace

int main(int argc, char **argv)
{
    return run_tests(argc, argv, {{"network_protocol", network_protocol},
                                  {"network_jitter", network_jitter},
                                  {"network_clock_drift", network_clock_drift},
                                  {"network_loopback", network_loopback},
                                  {"network_shared_rx_scratch", network_shared_rx_scratch},
                                  {"network_tx_periods", network_tx_periods},
                                  {"network_tx_tail", network_tx_tail},
                                  {"network_rx_deadline", network_rx_deadline},
                                  {"network_rx_window_recovery", network_rx_window_recovery},
                                  {"network_mute_window", network_mute_window},
                                  {"network_legacy_receive", network_legacy_receive}});
}
