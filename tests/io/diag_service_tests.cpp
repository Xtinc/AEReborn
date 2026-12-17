#include "diag/diag_protocol.h"
#include "plugins/dsp_nodes.h"
#include "tests/support/audio_fixture.h"
#include "tests/support/io_fixture.h"
#include "tests/support/test_center.h"
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <array>
#include <atomic>
#include <future>
#include <limits>
#include <memory>
#include <string>

namespace
{
using namespace aereborn;
using namespace aereborn::test;
using namespace std::chrono_literals;
using asio::ip::tcp;

struct Response
{
    DiagOpcode opcode;
    std::string body;
};

class Client
{
  public:
    explicit Client(std::uint16_t port, int receive_buffer = 0) : socket_(io_)
    {
        check(port != 0, "Diagnostics must start on a nonzero port");
        socket_.open(tcp::v4());
        if (receive_buffer)
            socket_.set_option(asio::socket_base::receive_buffer_size(receive_buffer));
        socket_.connect(tcp::endpoint(asio::ip::address_v4::loopback(), port));
        socket_.non_blocking(true);
    }

    void send(const void *data, std::size_t size)
    {
        std::size_t sent = 0;
        wait_for([&] {
            asio::error_code error;
            sent += socket_.write_some(asio::buffer(static_cast<const char *>(data) + sent, size - sent), error);
            if (error != asio::error::would_block && error != asio::error::try_again)
                check(!error, "Client write failed");
            return sent == size;
        }, "Client write timed out", 5s);
    }

    void receive(void *data, std::size_t size)
    {
        std::size_t received = 0;
        wait_for([&] {
            asio::error_code error;
            received += socket_.read_some(asio::buffer(static_cast<char *>(data) + received, size - received), error);
            if (error != asio::error::would_block && error != asio::error::try_again)
                check(!error, "Client read failed");
            return received == size;
        }, "Client read timed out", 5s);
    }

    void request(DiagOpcode opcode = DiagOpcode::REQ_DUMP, const std::string &payload = {})
    {
        std::array<std::uint8_t, diag_header_size> header{};
        encode_diag_header(header.data(), opcode, static_cast<std::uint32_t>(payload.size()));
        send(header.data(), header.size());
        if (!payload.empty())
            send(payload.data(), payload.size());
    }

    DiagHeader response_header()
    {
        std::array<std::uint8_t, diag_header_size> bytes{};
        receive(bytes.data(), bytes.size());
        DiagHeader header;
        check(decode_diag_header(bytes.data(), header), "Response header must have valid magic and version");
        check(header.payload_len <= diag_max_response_bytes, "Response must fit the protocol limit");
        return header;
    }

    Response response()
    {
        const auto header = response_header();
        Response result{header.opcode, std::string(header.payload_len, '\0')};
        if (!result.body.empty())
            receive(&result.body[0], result.body.size());
        return result;
    }

    void expect_closed(std::chrono::milliseconds timeout = 3s)
    {
        wait_for([&] {
            char byte;
            asio::error_code error;
            const auto size = socket_.read_some(asio::buffer(&byte, 1), error);
            check(size == 0, "Rejected connection must not receive a response");
            if (error == asio::error::would_block || error == asio::error::try_again)
                return false;
            check(error == asio::error::eof || error == asio::error::connection_reset ||
                      error == asio::error::connection_aborted,
                  "Server must close the rejected connection");
            return true;
        }, "Server did not close the connection", timeout);
    }

    std::size_t drain_until_closed()
    {
        std::array<char, 65536> bytes{};
        std::size_t received = 0;
        wait_for([&] {
            asio::error_code error;
            received += socket_.read_some(asio::buffer(bytes), error);
            if (error == asio::error::would_block || error == asio::error::try_again || !error)
                return false;
            check(error == asio::error::eof || error == asio::error::connection_reset,
                  "Timed-out write must close the connection");
            return true;
        }, "Blocked writer did not time out", 5s);
        return received;
    }

  private:
    asio::io_context io_;
    tcp::socket socket_;
};

struct TestServer
{
    std::unique_ptr<TestCenter> center = std::make_unique<TestCenter>("", 0);
    const std::uint16_t port = center->diag_port();
};

void check_snapshot(Client &client, TestCenter &center)
{
    client.request();
    const auto result = client.response();
    check(result.opcode == DiagOpcode::RESP_OK && result.body == center_snapshot(center),
          "Network snapshot must equal the stable public snapshot");
}

void diag_journal()
{
    TestServer server;
    Client client(server.port);
    auto &journal = server.center->journal;
    const auto exec = [&](const std::string &command) {
        client.request(DiagOpcode::REQ_EXEC, command);
        const auto response = client.response();
        check(response.opcode == DiagOpcode::RESP_OK, "Journal request accepted");
        return response.body;
    };
    journal.record(JournalLevel::Error, "wav", NodeId::make(9), RetCode::IOFAILED, "failed %d", 7);
    check(center_snapshot(*server.center).find("\"journal_errors\":1") != std::string::npos &&
          exec("log").find("\"node\":9,\"code\":\"IOFAILED\"") != std::string::npos, "Report retained errors");
    std::array<std::thread, 4> workers;
    for (auto &worker : workers)
        worker = std::thread([&] {
            for (int i = 0; i < 100; ++i)
                journal.record(JournalLevel::Info, "graph", {}, {}, "event %d", i);
        });
    for (auto &worker : workers)
        worker.join();

    const auto full = exec("log");
    check(full.find("\"next_seq\":402,\"dropped\":145,\"entries\":[{\"seq\":146,") != std::string::npos &&
          journal.summary().errors == 0, "Concurrent writes evict the oldest 145 entries and the old error");
    std::size_t pos = 0;
    for (int seq = 146; seq <= 401; ++seq)
    {
        pos = full.find("\"seq\":" + std::to_string(seq) + ",", pos);
        check(pos != std::string::npos, "Retained sequences must be contiguous and ordered");
    }
    check(exec("log 1") == full && exec("log 145") == full, "Old cursors resume at the oldest retained entry");
    check(exec("log 401").find("\"entries\":[]") != std::string::npos, "No entries after the newest sequence");
    check(exec("log 400").find("\"entries\":[{\"seq\":401,") != std::string::npos &&
          exec("log 18446744073709551615").find("\"entries\":[]") != std::string::npos, "Exclusive cursor");
    for (const auto *invalid : {"log -1", "log 18446744073709551616", "log 1 2", "log-clear 1"})
    {
        client.request(DiagOpcode::REQ_EXEC, invalid);
        check(client.response().opcode == DiagOpcode::RESP_ERR, "Reject invalid journal arguments");
    }
    check(exec("log-clear") == "ok" && exec("log").find("\"next_seq\":402,\"dropped\":0,\"entries\":[]") !=
          std::string::npos, "Clearing resets counters but preserves the cursor");
    journal.record(JournalLevel::Warn, "device", {}, RetCode::BUSY, "busy");
    check(exec("log 401").find("\"seq\":402,") != std::string::npos, "Follow survives a clear");
}

void diag_protocol()
{
    std::array<std::uint8_t, diag_header_size> encoded{};
    encode_diag_header(encoded.data(), DiagOpcode::REQ_EXEC, 0x12345678u);
    const std::array<std::uint8_t, 8> expected{{'A', 'E', 1, 2, 0x12, 0x34, 0x56, 0x78}};
    check(encoded == expected, "Header must use exactly eight bytes and network byte order");
    DiagHeader header;
    check(decode_diag_header(expected.data(), header) && header.opcode == DiagOpcode::REQ_EXEC &&
              header.payload_len == 0x12345678u, "Decode an independent wire-format fixture");
    for (auto length : {0u, diag_max_request_bytes, diag_max_response_bytes,
                        std::numeric_limits<std::uint32_t>::max()})
    {
        encode_diag_header(encoded.data(), DiagOpcode::RESP_OK, length);
        check(decode_diag_header(encoded.data(), header) && header.payload_len == length,
              "Lengths must round-trip without sign extension");
    }
    encoded[0] = 'X';
    check(!decode_diag_header(encoded.data(), header), "Reject the wrong magic");
    encoded[0] = 'A';
    encoded[1] = 'X';
    check(!decode_diag_header(encoded.data(), header), "Reject the second magic byte");
    encoded[1] = 'E';
    encoded[2] = 2;
    check(!decode_diag_header(encoded.data(), header), "Reject unsupported versions");
}

void diag_snapshots()
{
    TestServer server;
    auto &center = *server.center;
    check(server.port != 0,
          "AudioCenter::diag_port() reports the bound diagnostics port");
    expect_error(RetCode::IOFAILED, [&] { TestCenter conflict("", server.port); });
    const auto mixer = create_mixer(center, BandWidth::CDQuality, 2, 2);
    const auto matrix = create_matrix(center, BandWidth::CDQuality, ae_map{2, 2, nullptr});
    center.connect(mixer, matrix);
    center.set_paused(matrix, true);
    center.commit();
    Client client(server.port);
    check_snapshot(client, center);
    for (unsigned i = 0; i < 12; ++i)
    {
        check_status(set_gain(center, matrix, static_cast<float>(i) / 4));
        center.set_paused(matrix, i % 2 == 0);
        center.commit();
        check_snapshot(client, center);
    }
    // Two complete requests in one TCP write must remain two frames on the same session.
    const std::array<std::uint8_t, 16> requests{{'A', 'E', 1, 1, 0, 0, 0, 0,
                                               'A', 'E', 1, 1, 0, 0, 0, 0}};
    client.send(requests.data(), requests.size());
    const auto expected = center_snapshot(center);
    for (int i = 0; i < 2; ++i)
    {
        const auto result = client.response();
        check(result.opcode == DiagOpcode::RESP_OK && result.body == expected,
              "Coalesced frames must receive separate snapshots");
    }
}

void diag_request_errors()
{
    TestServer server;
    Client client(server.port);
    const auto expect = [&](DiagOpcode opcode, const std::string &payload, const char *message) {
        client.request(opcode, payload);
        const auto result = client.response();
        check(result.opcode == DiagOpcode::RESP_ERR && result.body == message,
              "Invalid requests must return their specified error");
        check_snapshot(client, *server.center);
    };
    expect(DiagOpcode::REQ_DUMP, "x", "EPARAM REQ_DUMP expects empty payload");
    expect(DiagOpcode::REQ_EXEC_NAMED, "x", "EPARAM missing name length");
    expect(DiagOpcode::REQ_EXEC_NAMED, std::string("\0\x05" "abc", 5), "EPARAM missing name or command");
    expect(DiagOpcode::REQ_EXEC_NAMED, std::string("\0\0" "gain 1", 8), "EPARAM invalid node name");
    expect(DiagOpcode::REQ_EXEC_NAMED, std::string("\0\x01\xff" "gain 1", 9), "EPARAM invalid node name");
    expect(DiagOpcode::REQ_EXEC, "stop", "EPARAM unknown control command");
    expect(DiagOpcode::REQ_EXEC, std::string(diag_max_request_bytes, 'x'),
           "EPARAM unknown control command");
    expect(DiagOpcode::REQ_EXEC, "meter 1", "EPARAM invalid control command arguments");
    expect(DiagOpcode::REQ_EXEC, "meter 1 0 extra", "EPARAM invalid control command arguments");
    expect(DiagOpcode::REQ_EXEC, "meter 281474976710656 0", "EPARAM invalid node ID");
    expect(DiagOpcode::REQ_EXEC, "meter 1 -1", "EPARAM invalid output port");
    expect(DiagOpcode::REQ_EXEC, "unmeter all 0", "EPARAM invalid control command arguments");
    expect(DiagOpcode::REQ_EXEC, "gain 1", "EPARAM invalid control command arguments");
    expect(DiagOpcode::REQ_EXEC, "gain 1 0.5 extra", "EPARAM invalid control command arguments");
    expect(DiagOpcode::REQ_EXEC, "gain 281474976710656 0.5", "EPARAM invalid node ID");
    for (const auto *bad : {"nan", "inf", "1e40", "0x1p0", "1e+", "1.2.3", "--1", "."})
        expect(DiagOpcode::REQ_EXEC, std::string("gain 1 ") + bad, "EPARAM invalid gain value");
    expect(DiagOpcode::REQ_EXEC, "imute 1 0", "EPARAM invalid control command arguments");
    expect(DiagOpcode::REQ_EXEC, "imute 1 0 on extra", "EPARAM invalid control command arguments");
    expect(DiagOpcode::REQ_EXEC, "imute 281474976710656 0 on", "EPARAM invalid node ID");
    expect(DiagOpcode::REQ_EXEC, "imute 1 -1 on", "EPARAM invalid input port");
    expect(DiagOpcode::REQ_EXEC, "imute 1 0 maybe", "EPARAM invalid mute state");
    expect(DiagOpcode::REQ_EXEC, "omute 1 -1 on", "EPARAM invalid output port");
    expect(DiagOpcode::REQ_EXEC, "omute 1 0 yes", "EPARAM invalid mute state");
    expect(DiagOpcode::REQ_EXEC, "net-mute 1 * 10.0.0.1 3", "EPARAM invalid control command arguments");
    expect(DiagOpcode::REQ_EXEC, "net-mute 1 * 10.0.0.1 3 on extra", "EPARAM invalid control command arguments");
    expect(DiagOpcode::REQ_EXEC, "net-mute 281474976710656 * 10.0.0.1 3 on", "EPARAM invalid node ID");
    expect(DiagOpcode::REQ_EXEC, "net-mute 1 * 10.0.0.1 256 on", "EPARAM invalid send token");
    expect(DiagOpcode::REQ_EXEC, "net-mute 1 * 10.0.0.1 3 bad", "EPARAM invalid mute state");
    expect(DiagOpcode::REQ_EXEC, "net-add 1 127.0.0.1 5000", "EPARAM invalid control command arguments");
    expect(DiagOpcode::REQ_EXEC, "net-add 1 127.0.0.1 5000 7 extra", "EPARAM invalid control command arguments");
    expect(DiagOpcode::REQ_EXEC, "net-add 281474976710656 127.0.0.1 5000 7", "EPARAM invalid node ID");
    expect(DiagOpcode::REQ_EXEC, "net-add 1 127.0.0.1 0 7", "EPARAM invalid destination port");
    expect(DiagOpcode::REQ_EXEC, "net-add 1 127.0.0.1 65536 7", "EPARAM invalid destination port");
    expect(DiagOpcode::REQ_EXEC, "net-add 1 127.0.0.1 5000 256", "EPARAM invalid receive token");
    expect(DiagOpcode::REQ_EXEC, "net-remove 1 127.0.0.1 0 7", "EPARAM invalid destination port");
    expect(DiagOpcode::REQ_EXEC, "net-remove 1 127.0.0.1 5000 256", "EPARAM invalid receive token");
    expect(DiagOpcode::REQ_EXEC, "net-clear", "EPARAM invalid control command arguments");
    expect(DiagOpcode::REQ_EXEC, "net-clear 1 extra", "EPARAM invalid control command arguments");
    expect(DiagOpcode::REQ_EXEC, "net-clear 281474976710656", "EPARAM invalid node ID");
    expect(static_cast<DiagOpcode>(0x7F), "unknown", "EPARAM unknown opcode");
    expect(DiagOpcode::RESP_OK, {}, "EPARAM unknown opcode");
}

void diag_meters()
{
    TestServer server;
    auto &center = *server.center;
    const PortSpec f32{BandWidth::Full, 1, SampleFormat::F32P};
    const PortSpec s16{BandWidth::Full, 1, SampleFormat::S16LE};
    class PcmSink final : public NodeT<1, 0>
    {
      public:
        explicit PcmSink(PortSpec spec) : NodeT({spec}, {}) {}
        void process(const ProcessContext &) noexcept override {}
    };
    const auto input = add_test_node<FloatSource>(center, BandWidth::Full, 1, constant_samples(2.0f));
    const auto mono = ae_map{1, 1, nullptr};
    const auto source = create_matrix(center, BandWidth::Full, mono);
    const auto pull_sink = create_opull(center, s16);
    const auto business = add_test_node<Meter>(center, BandWidth::Full, 1);
    const auto player = create_player(center, BandWidth::Full, 1);
    const auto idle = create_matrix(center, BandWidth::Full, mono);
    const auto paused = create_matrix(center, BandWidth::Full, mono);
    const auto converter = center.commands.sync([&] {
        auto &graph = *center.graph;
        const auto id = graph.add_node(std::make_unique<Convert>(f32, s16));
        graph.connect(id, graph.add_node(std::make_unique<PcmSink>(s16)));
        return id;
    });
    center.connect(input, source);
    center.connect(source, pull_sink);
    center.connect(source, converter);
    center.connect(player, business);
    center.set_paused(paused, true);
    center.start();

    const auto node_text = [](NodeId id) { return std::to_string(id.node()); };
    const auto read_meter = [&](NodeId id) {
        return with_test_node<Meter>(center, id, [](const Meter &probe) { return probe.stats(); });
    };
    const auto check_plan = [&](int generation, bool dirty) {
        const auto snapshot = center_snapshot(center);
        check(snapshot.find("\"plan\":" + std::to_string(generation) + ',') != std::string::npos &&
                  snapshot.find(dirty ? "\"dirty\":true" : "\"dirty\":false") != std::string::npos,
              "The requested operation must leave the expected plan and draft state");
    };
    const auto execute = [](Client &client, const std::string &command, const char *error = nullptr) {
        client.request(DiagOpcode::REQ_EXEC, command);
        const auto result = client.response();
        check(result.opcode == (error ? DiagOpcode::RESP_ERR : DiagOpcode::RESP_OK) &&
                  (!error || result.body.find(std::string(error) + ' ') == 0),
              (command + ": unexpected reply " + result.body).c_str());
        return result.body;
    };
    const auto attach = [&](Client &client, NodeId source) {
        const auto reply = execute(client, "meter " + node_text(source) + ' ' + std::to_string(source.port()));
        check(reply.find("id=") == 0, "Attach should return a node ID");
        return NodeId::make(std::stoull(reply.substr(3)));
    };
    const auto attach_command = "meter " + node_text(source) + " 0";

    NodeId meter;
    {
        Client first(server.port);
        execute(first, "meter " + node_text(idle) + " 0", "ESTATE");
        execute(first, "meter " + node_text(paused) + " 0", "ESTATE");
        execute(first, "meter " + node_text(converter) + " 0", "INVFMT");
        execute(first, "meter " + node_text(source) + " 1", "EPORT");
        execute(first, "meter 281474976710655 0", "ENODE");
        execute(first, "unmeter " + node_text(business), "EPARAM");
        execute(first, "unmeter " + node_text(source), "EPARAM");
        execute(first, "meter-reset " + node_text(source), "ETYPE");
        execute(first, "meter-reset 281474976710655", "ENODE");
        check_plan(1, false);
        meter = attach(first, source);
        check_plan(2, false);
    }

    Client client(server.port);
    wait_for([&] {
        const auto stats = read_meter(meter);
        return stats.active && stats.peak > 1 && stats.rms > 0 && stats.clip_samples > 0;
    }, "A diagnostic Meter keeps observing after the attaching client disconnects");
    client.request();
    const auto snapshot = client.response();
    check(snapshot.opcode == DiagOpcode::RESP_OK &&
              snapshot.body.find("\"id\":" + node_text(meter) + ",\"type\":\"Meter\",\"in_plan\":true") != std::string::npos,
          "Snapshots expose the attached Meter in the plan");

    check_status(set_gain(center, source, 0));
    wait_for([&] { return !read_meter(meter).active; }, "Mute the Matrix before inspecting reset values");
    center.set_paused(pull_sink, true);
    execute(client, attach_command, "ESTATE");
    execute(client, "unmeter " + node_text(meter), "ESTATE");
    execute(client, "unmeter all", "ESTATE");
    check(execute(client, "meter-reset " + node_text(meter)) == "ok", "Reset is allowed with an uncommitted draft");
    const auto reset = read_meter(meter);
    check(reset.peak_hold == 0 && reset.clip_samples == 0 && reset.nonfinite_samples == 0,
          "Reset clears hold and anomaly counts");
    check_plan(2, true);
    center.set_paused(pull_sink, false);
    center.commit();
    check(execute(client, "unmeter " + node_text(meter)) == "removed=1", "A diagnostic Meter can be removed");
    expect_error(RetCode::ENODE, [&] { read_meter(meter); });
    check_plan(4, false);
    check(center.commands.sync([&] {
        auto &graph = *center.graph;
        return graph.in_plan(source) && graph.in_plan(pull_sink) && graph.in_plan(business);
    }), "Removing a diagnostic Meter leaves the original graph running");

    const auto vanished = attach(client, player[1]);
    const auto other_vanished = attach(client, player[1]);
    center.remove(vanished);
    center.remove(other_vanished);
    center.commit();
    check(execute(client, "unmeter " + node_text(vanished)) == "removed=0",
          "An already removed diagnostic Meter can be forgotten");
    check(execute(client, "unmeter " + node_text(other_vanished)) == "removed=0",
          "Each stale probe can be acknowledged by its own removal request");
    check_plan(7, false);

    const auto first_at_capacity = attach(client, player[1]);
    for (int i = 1; i < 16; ++i)
        attach(client, player[1]);
    execute(client, attach_command, "TOOLARGE");
    check_plan(23, false);
    center.remove(first_at_capacity);
    center.commit();
    attach(client, player[1]);
    check_plan(25, false);
    check(execute(client, "unmeter all") == "removed=16", "Remove all probes in one commit");
    check(execute(client, "unmeter all") == "removed=0", "Removing an empty set does not commit again");
    check_plan(26, false);
    read_meter(business);
}

void diag_controls()
{
    TestServer server;
    auto &center = *server.center;
    center.configure_network(0, "127.0.0.1");
    const auto mixer = create_mixer(center, BandWidth::Full, 1, 2);
    const auto matrix = create_matrix(center, BandWidth::Full, ae_map{1, 1, nullptr}, 0.5f);
    const auto player = create_player(center, BandWidth::Full, 1);
    const auto tx = create_onet(center, 9, BandWidth::Full, 1);
    const auto rx = create_inet(center, 7, BandWidth::Full, 1);
    const auto sink = create_opull(center, {BandWidth::Full, 1, SampleFormat::S16LE});
    center.connect(rx, mixer[0]);
    center.connect(player, mixer[1]);
    center.connect(mixer, matrix);
    center.connect(matrix, sink);
    center.connect(matrix, tx);
    center.commit();

    TempWave files("diag-controls");
    const auto wav_path = files.path(" alert tone.wav");
    const auto wav_name = wav_path.substr(wav_path.find_last_of("/\\") + 1);
    write_wave(wav_path, Pcm({BandWidth::Full, 1, SampleFormat::F32LE}, 480));

    const auto node_text = [](NodeId id) { return std::to_string(id.node()); };
    const auto execute = [](Client &client, const std::string &command, const char *error = nullptr) {
        client.request(DiagOpcode::REQ_EXEC, command);
        const auto result = client.response();
        check(result.opcode == (error ? DiagOpcode::RESP_ERR : DiagOpcode::RESP_OK) &&
                  (!error || result.body.find(std::string(error) + ' ') == 0),
              (command + ": unexpected reply " + result.body).c_str());
        return result.body;
    };
    const auto read_gain = [&] {
        return with_test_node<Matrix>(center, matrix, [](const Matrix &node) { return node.gain(); });
    };
    const auto mutes_match = [&](NodeId id, PortMask inputs, PortMask outputs) {
        return center.commands.sync([&] {
            const auto &entry = center.graph->draft_entry(id);
            return entry.input_mutes.snapshot() == inputs && entry.output_mutes.snapshot() == outputs;
        });
    };
    const auto check_plan = [&](int generation, bool dirty) {
        const auto snapshot = center_snapshot(center);
        check(snapshot.find("\"plan\":" + std::to_string(generation) + ',') != std::string::npos &&
                  snapshot.find(dirty ? "\"dirty\":true" : "\"dirty\":false") != std::string::npos,
              "Gain and mute controls must not commit or modify draft state");
    };

    Client client(server.port);
    // Error validation for target node types, ports, and addresses.
    execute(client, "gain " + node_text(mixer) + " 0.5", "ETYPE");
    execute(client, "gain 281474976710655 0.5", "ENODE");
    execute(client, "imute 281474976710655 0 on", "ENODE");
    execute(client, "omute 281474976710655 0 on", "ENODE");
    execute(client, "imute " + node_text(rx) + " 0 on", "EPORT");
    execute(client, "omute " + node_text(sink) + " 0 on", "EPORT");
    execute(client, "imute " + node_text(mixer) + " 2 on", "EPORT");
    execute(client, "imute " + node_text(mixer) + " 65534 on", "EPORT");
    execute(client, "imute " + node_text(mixer) + " 65535 on", "EPORT");
    execute(client, "omute " + node_text(matrix) + " 1 on", "EPORT");
    execute(client, "net-mute " + node_text(mixer) + " * 10.0.0.1 3 on", "ETYPE");
    execute(client, "net-mute 281474976710655 * 10.0.0.1 3 on", "ENODE");
    execute(client, "net-mute " + node_text(rx) + " bad 10.0.0.1 3 on", "EPARAM");
    execute(client, "net-mute " + node_text(rx) + " * bad 3 off", "EPARAM");
    execute(client, "net-add " + node_text(mixer) + " 127.0.0.1 19001 7", "ETYPE");
    execute(client, "net-add 281474976710655 127.0.0.1 19001 7", "ENODE");
    execute(client, "net-add " + node_text(tx) + " 224.0.0.1 19001 7", "EPARAM");
    execute(client, "net-remove " + node_text(tx) + " 127.0.0.1 19001 7", "ECONN");
    execute(client, "net-clear " + node_text(mixer), "ETYPE");
    execute(client, "net-clear 281474976710655", "ENODE");
    execute(client, "play " + node_text(player) + " 0 off 1 " + wav_path, "ESTATE");
    execute(client, "play " + node_text(mixer) + " 0 off 1 " + wav_path, "ETYPE");
    execute(client, "play 281474976710655 0 off 1 " + wav_path, "ENODE");
    execute(client, "play " + node_text(player) + " 999999999999999999999 off 1 " + wav_path, "EPARAM");
    execute(client, "play " + node_text(player) + " -1x off 1 " + wav_path, "EPARAM");
    execute(client, "stop-play " + node_text(player) + " " + wav_path + '\0', "EPARAM");
    execute(client, "play " + node_text(player) + " bad off 1 " + wav_path, "EPARAM");
    execute(client, "play " + node_text(player) + " 0 maybe 1 " + wav_path, "EPARAM");
    execute(client, "play " + node_text(player) + " 0 off -0.5 " + wav_path, "EPARAM");
    execute(client, "play " + node_text(player) + " 0 off 1", "EPARAM");
    execute(client, "play " + node_text(player) + " 0 off 1 ", "EPARAM");
    execute(client, "stop-play " + node_text(mixer), "ETYPE");
    execute(client, "stop-play 281474976710655", "ENODE");
    execute(client, "stop-play " + node_text(player) + " ", "EPARAM");

    center.set_name(matrix, "a b");
    check(execute(client, "find a b") == "id=" + node_text(matrix), "Find a node whose exact name contains a space");
    client.request(DiagOpcode::REQ_EXEC_NAMED, std::string("\0\3", 2) + "a bgain 0.75");
    const auto named_gain = client.response();
    check(named_gain.opcode == DiagOpcode::RESP_OK && named_gain.body == "ok" && read_gain() == 0.75f,
          "Set the gain of a node whose exact name contains a space");

    // Matrix gain changes including zero and negative values.
    check(execute(client, "gain " + node_text(matrix) + " 0.25") == "ok", "Set Matrix gain");
    check(read_gain() == 0.25f && center_snapshot(center).find("\"gain\":0.25") != std::string::npos,
          "Gain change updates Matrix immediately");
    check(execute(client, "gain " + node_text(matrix) + " 0") == "ok", "Zero gain mutes Matrix");
    check(read_gain() == 0.0f && center_snapshot(center).find("gain=0.00 [MUTE]") != std::string::npos,
          "Zero gain is reported with [MUTE]");
    check(execute(client, "gain " + node_text(matrix) + " -1.5") == "ok", "Negative finite gain is allowed");
    check(read_gain() == -1.5f, "Negative gain updates Matrix");

    // Input and output port mute across arbitrary node types.
    check(execute(client, "imute " + node_text(mixer) + " 1 on") == "ok", "Mute Mixer input 1");
    check(mutes_match(mixer, 2, 0), "Only requested Mixer input is muted");
    check(execute(client, "imute " + node_text(sink) + " 0 on") == "ok", "Mute Playback input 0");
    check(mutes_match(sink, 1, 0), "Any node with inputs can be imuted");
    check(execute(client, "omute " + node_text(rx) + " 1 on") == "ok", "Mute NetRx output 1");
    check(mutes_match(rx, 0, 2), "Only requested output port is muted");
    check(execute(client, "omute " + node_text(matrix) + " 0 on") == "ok", "Mute Matrix output 0");
    check(mutes_match(matrix, 0, 1), "Matrix output can be muted independently of gain");
    check(execute(client, "imute " + node_text(mixer) + " 1 off") == "ok", "Unmute Mixer input 1");
    check(execute(client, "omute " + node_text(rx) + " 1 off") == "ok", "Unmute NetRx output 1");
    check(mutes_match(mixer, 0, 0) && mutes_match(rx, 0, 0) &&
              mutes_match(sink, 1, 0) && mutes_match(matrix, 0, 1),
          "Clearing one port mute preserves other muted ports");
    check_plan(1, false);

    // Controls work while draft has uncommitted changes without committing.
    center.set_paused(sink, true);
    check(execute(client, "gain " + node_text(matrix) + " 1") == "ok", "Gain works with an uncommitted draft");
    check(execute(client, "imute " + node_text(sink) + " 0 off") == "ok", "imute works with an uncommitted draft");
    check(execute(client, "omute " + node_text(matrix) + " 0 off") == "ok", "omute works with an uncommitted draft");
    check(execute(client, "net-mute " + node_text(rx) + " * 10.0.0.1 3 on") == "ok", "Add wildcard NetRx mute rule");
    check(execute(client, "net-mute " + node_text(rx) + " 192.168.1.5 * 42 on") == "ok", "Add session NetRx mute rule");
    const auto with_rules = center_snapshot(center);
    check(with_rules.find("{\"session_ip\":\"\",\"gateway_ip\":\"10.0.0.1\",\"send_token\":3}") != std::string::npos &&
              with_rules.find("{\"session_ip\":\"192.168.1.5\",\"gateway_ip\":\"\",\"send_token\":42}") != std::string::npos,
          "Snapshot exposes NetRx mute rules added via REQ_EXEC");
    check(execute(client, "net-mute " + node_text(rx) + " * 10.0.0.1 3 off") == "ok", "Remove wildcard NetRx mute rule");
    const auto after_unmute = center_snapshot(center);
    check(after_unmute.find("\"gateway_ip\":\"10.0.0.1\"") == std::string::npos &&
              after_unmute.find("\"session_ip\":\"192.168.1.5\"") != std::string::npos,
          "Removing one NetRx mute rule preserves other rules");
    check(execute(client, "net-add " + node_text(tx) + " 127.0.0.1 19001 7") == "ok", "Add first NetTx destination");
    execute(client, "net-add " + node_text(tx) + " 127.0.0.1 19001 7", "DUPLICATE");
    check(execute(client, "net-add " + node_text(tx) + " 127.0.0.1 19002 8") == "ok", "Add second NetTx destination");
    const auto with_dests = center_snapshot(center);
    check(with_dests.find("{\"ip\":\"127.0.0.1\",\"port\":19001,\"recv_token\":7}") != std::string::npos &&
              with_dests.find("{\"ip\":\"127.0.0.1\",\"port\":19002,\"recv_token\":8}") != std::string::npos,
          "Snapshot exposes NetTx destinations added via REQ_EXEC");
    check(execute(client, "net-remove " + node_text(tx) + " 127.0.0.1 19001 7") == "ok", "Remove first NetTx destination");
    const auto after_remove = center_snapshot(center);
    check(after_remove.find("\"port\":19001") == std::string::npos &&
              after_remove.find("\"port\":19002") != std::string::npos,
          "Removing one NetTx destination preserves other destinations");
    check(execute(client, "net-clear " + node_text(tx)) == "ok", "Clear NetTx destinations");
    check(center_snapshot(center).find("\"destinations\":[]") != std::string::npos,
          "Clearing NetTx destinations empties the list");
    check_plan(1, true);

    // Player play / stop-play work live while draft is dirty, including paths with spaces.
    center.start();
    center.set_paused(sink, false);
    check(execute(client, "play " + node_text(player) + " -1 on 0.5 " + wav_path) == "ok",
          "Play WAV with spaces via REQ_EXEC");
    wait_for([&] {
        const auto snap = center_snapshot(center);
        return snap.find("\"file\":\"" + wav_name + "\",\"high\":true,\"gain\":0.5") != std::string::npos;
    }, "Snapshot exposes voice started via REQ_EXEC");
    execute(client, "play " + node_text(player) + " 0 off 1 " + wav_path, "BUSY");
    execute(client, "play " + node_text(player) + " 0 off 1 " + wav_path + ".missing", "IOFAILED");
    check(execute(client, "stop-play " + node_text(player) + " " + wav_path) == "ok",
          "Stop specific WAV voice via REQ_EXEC");
    wait_for([&] {
        return center_snapshot(center).find("\"file\":\"" + wav_name + "\"") == std::string::npos;
    }, "Stopped voice disappears from snapshot");
    check(execute(client, "play " + node_text(player) + " -1 off 1 " + wav_path) == "ok",
          "Replay WAV before stop-all");
    check(execute(client, "stop-play " + node_text(player)) == "ok", "Stop all WAV voices via REQ_EXEC");
    wait_for([&] {
        return center_snapshot(center).find("\"file\":\"" + wav_name + "\"") == std::string::npos;
    }, "Stop-all clears every player voice");
    check_plan(2, true);
}

void diag_invalid_frames()
{
    TestServer server;
    const auto port = server.port;
    {
        Client client(port);
        client.send("G", 1);
        client.expect_closed();
    }
    {
        Client client(port);
        constexpr char request[] = "GET / HTTP/1.1\r\n\r\n";
        client.send(request, sizeof(request) - 1);
        client.expect_closed();
    }
    for (int i = 0; i < 4; ++i)
    {
        Client client(port);
        std::array<std::uint8_t, diag_header_size> header{{'A', 'E', 1, 1, 0, 0, 0, 0}};
        if (i == 0)
            header[1] = 'X';
        else if (i == 1)
            header[2] = 2;
        else
            encode_diag_header(header.data(), DiagOpcode::REQ_DUMP,
                               i == 2 ? diag_max_request_bytes + 1 : 0xFFFFFFFFu);
        client.send(header.data(), header.size());
        client.expect_closed();
    }
    Client healthy(port);
    check_snapshot(healthy, *server.center);
}

class InspectNode final : public NodeT<0, 1>
{
  public:
    enum class Mode { Normal, Error, Exception, Large };

    InspectNode() : NodeT({}, {PortSpec(BandWidth::CDQuality, 1, SampleFormat::F32P)}) {}
    void process(const ProcessContext &) noexcept override {}
    void inspect(DiagWriter &out) const override
    {
        ++inspections;
        if (mode == Mode::Error)
            throw Error(RetCode::EPARAM, large.empty() ? RetCode(RetCode::EPARAM).what() : large.c_str());
        if (mode == Mode::Exception)
            throw std::runtime_error("inspection failed");
        if (mode == Mode::Large)
            out.field_string("large", large.c_str());
    }

    mutable unsigned inspections = 0;
    Mode mode = Mode::Normal;
    std::string large;
};

void diag_frame_timeouts()
{
    TestServer server;
    const auto node = add_test_node<InspectNode>(*server.center);
    const auto inspections = [&] {
        return with_test_node<InspectNode>(*server.center, node, [](const InspectNode &n) { return n.inspections; });
    };
    Client idle(server.port);

    // Keep both partial requests and an idle connection open over the same timeout window.
    Client partial_header(server.port);
    partial_header.send("A", 1);
    Client partial_payload(server.port);
    const std::array<std::uint8_t, 8> exec{{'A', 'E', 1, 2, 0, 0, 0, 4}};
    partial_payload.send(exec.data(), exec.size());
    partial_payload.send("ab", 2);
    partial_header.expect_closed(8s);
    partial_payload.expect_closed();
    check(inspections() == 0, "Idle connections and partial requests must not inspect the graph");
    idle.request();
    check(idle.response().opcode == DiagOpcode::RESP_OK && inspections() == 1,
          "The first command after a long idle wait gathers exactly one snapshot");

    // Fragment a valid frame to exercise exact-length reads.
    const std::array<std::uint8_t, 8> dump{{'A', 'E', 1, 1, 0, 0, 0, 0}};
    for (const auto byte : dump)
    {
        idle.send(&byte, 1);
        std::this_thread::sleep_for(2ms);
    }
    check(idle.response().opcode == DiagOpcode::RESP_OK, "Fragmented frames must be accepted");
}

void diag_session_limit()
{
    TestServer server;
    auto &center = *server.center;
    const auto port = server.port;
    std::array<std::unique_ptr<Client>, 8> clients;
    for (auto &client : clients)
    {
        client = std::make_unique<Client>(port);
        check_snapshot(*client, center); // Response confirms admission before opening the next socket.
    }
    {
        Client excess(port);
        excess.expect_closed();
    }
    for (auto &client : clients)
        check_snapshot(*client, center);
    // A malformed frame acknowledges closure and frees a slot before the next accept.
    clients[0]->send("X", 1);
    clients[0]->expect_closed();
    clients[0] = std::make_unique<Client>(port);
    check_snapshot(*clients[0], center);
}

void diag_dump_failures()
{
    TestServer server;
    auto &center = *server.center;
    const auto node = add_test_node<InspectNode>(center);
    center.commit();
    Client client(server.port);
    const auto set_mode = [&](InspectNode::Mode mode) {
        center.commands.sync([&] { center.graph->node<InspectNode>(node).mode = mode; });
    };
    set_mode(InspectNode::Mode::Error);
    client.request();
    auto result = client.response();
    check(result.opcode == DiagOpcode::RESP_ERR && result.body ==
              std::string("EPARAM ") + Error(RetCode::EPARAM).what(), "Preserve engine error names and details");
    set_mode(InspectNode::Mode::Exception);
    client.request();
    result = client.response();
    check(result.opcode == DiagOpcode::RESP_ERR && result.body == "FAILED dump failed",
          "Unexpected inspection exceptions must become protocol errors");
    center.commands.sync([&] {
        auto &inspect = center.graph->node<InspectNode>(node);
        inspect.large.assign(diag_max_response_bytes, 'x');
        inspect.mode = InspectNode::Mode::Error;
    });
    client.request();
    result = client.response();
    check(result.opcode == DiagOpcode::RESP_ERR && result.body == "TOOLARGE response exceeds protocol limit",
          "Custom exception messages must obey the response limit too");
    center.commands.sync([&] {
        auto &inspect = center.graph->node<InspectNode>(node);
        inspect.mode = InspectNode::Mode::Large;
    });
    client.request();
    result = client.response();
    check(result.opcode == DiagOpcode::RESP_ERR && result.body == "TOOLARGE snapshot exceeds protocol limit",
          "Reject snapshots exceeding the response limit");
    set_mode(InspectNode::Mode::Normal);
    check_snapshot(client, center);
}

void diag_write_timeout()
{
    TestServer server;
    auto &center = *server.center;
    center.commands.sync([&] {
        auto node = std::make_unique<InspectNode>();
        node->mode = InspectNode::Mode::Large;
        node->large.assign(4 * 1024 * 1024, 'x');
        center.graph->add_node(std::move(node));
    });
    center.commit();
    Client stalled(server.port, 1024);
    stalled.request();
    const auto header = stalled.response_header();
    check(header.opcode == DiagOpcode::RESP_OK && header.payload_len > 4 * 1024 * 1024,
          "The server must begin writing the large snapshot");
    std::this_thread::sleep_for(5200ms);
    const auto received = stalled.drain_until_closed();
    check(received < header.payload_len,
          "A client that stops reading must time out before the large response finishes");
    Client healthy(server.port);
    healthy.request(DiagOpcode::REQ_EXEC);
    check(healthy.response().opcode == DiagOpcode::RESP_ERR, "Write timeouts must leave the listener healthy");
}

class BlockingNode final : public NodeT<0, 1>
{
  public:
    BlockingNode(std::promise<void> &entered, std::shared_future<void> release)
        : NodeT({}, {PortSpec(BandWidth::CDQuality, 1, SampleFormat::F32P)}),
          entered_(entered), release_(std::move(release)) {}
    void process(const ProcessContext &) noexcept override {}
    void inspect(DiagWriter &) const override
    {
        entered_.set_value();
        release_.wait();
    }

  private:
    std::promise<void> &entered_;
    std::shared_future<void> release_;
};

void diag_inflight_shutdown()
{
    std::promise<void> entered, release;
    auto started = entered.get_future();
    auto released = release.get_future().share();
    TestServer server;
    auto &center = *server.center;
    center.commands.sync([&] {
        center.graph->add_node(std::make_unique<BlockingNode>(entered, released));
    });
    center.commit();
    Client client(server.port);
    client.request();
    const auto status = started.wait_for(3s);
    if (status != std::future_status::ready)
    {
        release.set_value();
        check(false, "The dump must reach the command worker");
    }
    auto destroyed = std::async(std::launch::async, [owned = std::move(server.center)]() mutable { owned.reset(); });
    const auto waiting = destroyed.wait_for(30ms);
    release.set_value();
    check(waiting == std::future_status::timeout, "Shutdown must retain the graph until its in-flight dump finishes");
    check(destroyed.wait_for(3s) == std::future_status::ready, "Shutdown must join without a command-queue deadlock");
    destroyed.get();
}

void diag_shutdown_stress()
{
    for (int i = 0; i < 12; ++i)
    {
        TestServer server;
        std::atomic<unsigned> responses{0};
        auto traffic = std::async(std::launch::async, [&] {
            try
            {
                Client client(server.port);
                for (;;)
                {
                    client.request();
                    if (client.response().opcode != DiagOpcode::RESP_OK)
                        return;
                    ++responses;
                }
            }
            catch (const std::exception &)
            {
                // Destruction closes the socket while traffic is active.
            }
        });
        wait_for([&] { return responses.load() >= 3; }, "Traffic must start before destruction");
        const auto start = std::chrono::steady_clock::now();
        server.center.reset();
        check(std::chrono::steady_clock::now() - start < 3s, "Destruction must finish promptly during traffic");
        check(traffic.wait_for(3s) == std::future_status::ready, "Shutdown must close active clients");
        traffic.get();
    }
    TestServer server;
    Client idle(server.port);
    server.center.reset();
    idle.expect_closed();
}

} // namespace

int main(int argc, char **argv)
{
    return run_tests(argc, argv, {{"diag_protocol", diag_protocol},
                                 {"diag_journal", diag_journal},
                                {"diag_snapshots", diag_snapshots},
                                {"diag_request_errors", diag_request_errors},
                                {"diag_meters", diag_meters},
                                {"diag_controls", diag_controls},
                                {"diag_invalid_frames", diag_invalid_frames},
                                {"diag_frame_timeouts", diag_frame_timeouts},
                                {"diag_session_limit", diag_session_limit},
                                {"diag_dump_failures", diag_dump_failures},
                                {"diag_write_timeout", diag_write_timeout},
                                {"diag_inflight_shutdown", diag_inflight_shutdown},
                                {"diag_shutdown_stress", diag_shutdown_stress}});
}
