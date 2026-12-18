#include "app/diag_service.h"
#include "app/graph_service.h"
#include "tests/support/test_center.h"
#include "diag/control_client.h"
#include "backend/pcm_backend.h"
#include "backend/wav_backend.h"
#include "core/command_queue.h"
#include "plugins/dsp_nodes.h"
#include "plugins/stream_nodes.h"
#include "tests/support/io_fixture.h"
#include "tests/support/test_backend.h"
#include <atomic>
#include <cstdlib>
#include <memory>
#include <new>

#if defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL != 0
int main()
{
    std::cout << "SKIP: MSVC debug iterator proxies allocate inside noexcept\n";
    return 77;
}
#else
namespace heap
{
thread_local int fail_after = -1;
std::atomic<bool> fail_all_threads{false};
thread_local bool measuring = false;
thread_local std::size_t operations = 0;
std::atomic<std::size_t> worker_operations{0};
} // namespace heap

void *operator new(std::size_t size)
{
    if (heap::measuring)
        ++heap::operations;
    if (heap::fail_after == 0 || heap::fail_all_threads.load(std::memory_order_relaxed))
        throw std::bad_alloc();
    if (heap::fail_after > 0)
        --heap::fail_after;
    if (auto *result = std::malloc(size ? size : 1))
        return result;
    throw std::bad_alloc();
}

void operator delete(void *memory) noexcept
{
    if (memory && heap::measuring)
        ++heap::operations;
    std::free(memory);
}

void *operator new[](std::size_t size)
{
    return ::operator new(size);
}
void operator delete[](void *memory) noexcept
{
    ::operator delete(memory);
}
void operator delete(void *memory, std::size_t) noexcept
{
    ::operator delete(memory);
}
void operator delete[](void *memory, std::size_t) noexcept
{
    ::operator delete(memory);
}

namespace
{
using namespace aereborn;
using namespace aereborn::test;
using namespace std::chrono_literals;
const PortSpec planar(rate, 1, SampleFormat::F32P), pcm(rate, 1, SampleFormat::F32LE);

template <class Operation> bool allocation_fails(int countdown, Operation operation)
{
    heap::fail_after = countdown;
    const auto restore = []() noexcept { heap::fail_after = -1; };
    ScopeExit<decltype(restore)> reset(restore);
    try
    {
        operation();
        return false;
    }
    catch (const std::bad_alloc &)
    {
        return true;
    }
}

void control_allocation_failure()
{
    TestCenter center("", 0);
    ControlClient client;
    check_status(client.connect("", center.diag_port()));
    const std::string missing = "absent";
    bool failed = false;
    for (int at = 0; at < 32; ++at)
    {
        RetCode result;
        if (allocation_fails(at, [&] { result = client.clear_net_destinations(missing); }))
            continue;
        if (result == RetCode::ENODE)
        {
            check(failed, "Exercised a failed control exchange");
            return;
        }
        check_status(result, RetCode::FAILED);
        failed = true;
        wait_for([&] { return client.connected(); }, "Reconnect after a failed allocation");
        check_status(client.clear_net_destinations(missing), RetCode::ENODE);
    }
    check(false, "Control exchange succeeds after allocation failures");
}

void commit_allocation_rollback()
{
    const PortSpec output(BandWidth::Wide, 1, SampleFormat::F32P);
    for (int at = 0; at < 128; ++at)
    {
        Graph graph;
        Engine engine(period);
        ClockedGraph clock(graph, engine);
        const auto source = graph.emplace_node<FloatSource>(rate, 1, [](std::uint64_t, std::size_t) { return 0.5f; });
        const auto original = graph.emplace_node<PacketSink>(planar);
        connect(graph, source, original);
        commit(graph, engine);
        clock.start();
        clock.advance();
        const auto converter = graph.emplace_node<Convert>(planar, output);
        const auto added = graph.emplace_node<PacketSink>(output);
        connect(graph, source, converter);
        connect(graph, converter, added);
        auto *before = graph.node<PacketSink>(original);
        auto *after = graph.node<PacketSink>(added);
        clock.resume();
        const auto failed = allocation_fails(at, [&] { commit(graph, engine); });
        clock.advance();
        if (failed)
        {
            check(before->sample(0) == 0.5f && !after->frames, "A failed allocation keeps the old plan rendering");
            clock.commit();
        }
        clock.advance();
        check(before->sample(0) == 0.5f && after->frames == 80,
              "The complete route becomes visible on successful commit");
        if (!failed)
        {
            check(at > 0, "The graph exercises allocation failure injection");
            return;
        }
    }
    check(false, "All graph preparation allocations were visited");
}

void channel_map_allocation_failure()
{
    check(!allocation_fails(0, [] {
              const DevConfig config{};
              check(config.primary_map.empty() && config.secondary_map.empty(), "Both default maps are unset");
          }), "Default device configuration requires no allocation");
    const std::vector<float> coefficients{1.0f, 0.0f};
    check(allocation_fails(0, [] { DeviceMap({1, 1, nullptr}); }), "Identity allocation propagates bad_alloc");
    check(allocation_fails(0, [&] { DeviceMap({2, 1, coefficients.data()}); }),
          "Copying caller weights propagates bad_alloc");
    DeviceMap map({1, 1, nullptr});
    const DeviceMap larger({2, 1, coefficients.data()});
    check(allocation_fails(0, [&] { map = larger; }), "Copy assignment propagates bad_alloc");
    check(map.inputs == 1 && map.outputs == 1 && map.weights.at(0) == 1.0f,
          "A failed copy leaves the original dimensions and coefficients intact");
    map = larger;
    check(map.inputs == 2 && map.outputs == 1 && map.weights == coefficients,
          "The same copy succeeds after allocation failure");
}

void command_queue_sync_without_heap()
{
    DiagJournal journal;
    check(!allocation_fails(0, [&] {
        for (int i = 0; i < 300; ++i)
            journal.record(JournalLevel::Error, "net", {}, RetCode::IOFAILED, "packet %d", i);
    }), "Recording and overwriting journal entries does not allocate");
    CommandQueue queue;
    int result = 0;
    bool invoked = false;
    queue.sync([] { heap::fail_after = 0; });
    const auto failed = allocation_fails(0, [&] {
        result = queue.sync([] { return 42; });
        queue.sync([&]() noexcept { invoked = true; });
    });
    queue.sync([] { heap::fail_after = -1; });
    check(!failed && result == 42 && invoked, "Sync with and without a result works with allocation disabled");

    std::atomic<bool> signalled{false};
    queue.sync([&] {
        queue.set_wake_handler([](void *context) noexcept { *static_cast<std::atomic<bool> *>(context) = true; },
                               &signalled);
    });
    check(!allocation_fails(0, [&] { queue.wake(); }), "Signalling a device wake does not allocate");
    wait_for([&] { return signalled.load(); }, "The control thread handles the allocation-free wake");
    queue.sync([&] { queue.set_wake_handler(nullptr, nullptr); });
}

void passive_registry_allocation_rollback()
{
    struct Sink final : NodeT<1, 0>
    {
        Sink() : NodeT({PortSpec(pcm.bandwidth, pcm.channels, SampleFormat::F32P)}, {}) {}
        const char *type_name() const noexcept override { return "Sink"; }
        void prepare(BlockPeriod) override { ++preparations; }
        void process(const ProcessContext &) noexcept override {}
        unsigned preparations = 0;
    };

    struct Binding final : TransferBinding
    {
        Binding(bool &bound, bool &unbound) : bound(bound), unbound(unbound) {}
        void bind(NodeId, Node &) override
        {
            bound = true;
            if (fail)
                throw Error(RetCode::FAILED);
        }
        bool fail = false;
        void start() override {}
        void stop() noexcept override {}
        void unbind() noexcept override { unbound = true; }
        bool &bound;
        bool &unbound;
    };

    CommandQueue queue;
    queue.sync([&] {
        bool bound, unbound;
        DiagJournal journal;
        GraphService graph(queue, period, journal);
        graph.commit();
        bound = unbound = false;
        auto failing = std::make_unique<Binding>(bound, unbound);
        failing->fail = true;
        expect_error(RetCode::FAILED, [&] { graph.add_endpoint(std::make_unique<Sink>(), std::move(failing)); });
        check(bound && unbound && !graph.dirty(), "A partial transfer bind is rolled back before publication");

        bool failed_registration = false;
        for (int at = 0; at < 128; ++at)
        {
            bound = unbound = false;
            auto binding = std::make_unique<Binding>(bound, unbound);
            const auto *expected = binding.get();
            auto endpoint = std::make_unique<Sink>();
            NodeId sink;
            if (allocation_fails(at, [&] {
                    sink = graph.add_endpoint(std::move(endpoint), std::move(binding));
                }))
            {
                check(!graph.dirty(), "Failed registrations must not dirty a clean draft");
                if (bound)
                {
                    check(unbound, "A transfer registration failure unbinds the passive endpoint");
                    failed_registration = true;
                }
                check(graph.dump_json().find("\"type\":\"Sink\"") == std::string::npos,
                      "The failed passive endpoint leaves the draft");
                continue;
            }
            const auto retained = graph.find_transfer_binding(sink);
            check(failed_registration && retained.get() == expected, "A passive registration can be retried");
            graph.commit();
            check(graph.node<Sink>(sink).preparations == 1, "Committing reuses the preparation done at binding");
            check(allocation_fails(0, [&] { graph.remove(sink); }), "Exercise retention allocation failure");
            check(!graph.dirty() && graph.find_node<Sink>(sink), "Failed removal keeps the draft intact");
            graph.remove(sink);
            check(!unbound && graph.find_transfer_binding(sink) == retained, "Removal waits for a stopped commit");
            graph.commit();
            check(unbound && !graph.find_transfer_binding(sink),
                  "Removal unbinds and detaches the endpoint while the caller still holds it");
            return;
        }
        check(false, "Passive registration eventually succeeds");
    });
}

void audio_center_stop_without_heap()
{
    static_assert(noexcept(std::declval<TestCenter &>().stop()), "Stop must be noexcept");

    TestCenter audio("", 0);
    // Exercise synchronous dispatch to the live NetIO worker as well as the command queue.
    audio.configure_network(0, "127.0.0.1");
    const auto sender = create_onet(audio, 1);
    audio.connect(create_player(audio), sender);
    const auto source = create_ipush(audio, pcm);
    const auto sink = create_ocallback(audio, pcm, [](const void *, std::size_t, ae_spec, void *) {});
    audio.connect(source, sink);
    audio.start();
    float frame = 0.5f;
    check(io::push(*audio.graph, source, &frame, 1) == 1, "Start a passive source and active sink before stopping");

    bool allocation_propagated = false;
    {
        const auto restore = []() noexcept { heap::fail_all_threads = false; };
        ScopeExit<decltype(restore)> reset(restore);
        heap::fail_all_threads = true;
        try
        {
            create_mixer(audio, rate, 1, 1);
        }
        catch (const std::bad_alloc &)
        {
            allocation_propagated = true;
        }
        audio.stop();
        audio.stop();
    }

    check(allocation_propagated, "AudioCenter propagates allocation failures from the control thread");
    check(io::push(*audio.graph, source, &frame, 1) == 0, "Stop takes effect when allocations are disabled");
    audio.start();
    check(io::push(*audio.graph, source, &frame, 1) == 1, "The same route can restart after stopping");
}

void audio_center_destroy_without_heap()
{
    auto audio = std::make_unique<TestCenter>("", 0);
    check(audio->diag_port() != 0, "Exercise shutdown with a running diagnostics worker");
    audio->configure_network(0, "127.0.0.1");
    const auto source = create_ipush(*audio);
    const auto sink = create_opull(*audio);
    const auto player = create_player(*audio);
    const auto sender = create_onet(*audio, 1);
    audio->connect(source, sink);
    audio->connect(player, sender);
    audio->start();

    const auto restore = []() noexcept { heap::fail_all_threads = false; };
    ScopeExit<decltype(restore)> reset(restore);
    heap::fail_all_threads = true;
    audio.reset();
}

void audio_center_diag_startup_rollback()
{
    const auto port = TestCenter("", 0).diag_port();
    for (int failure = 0; failure < 64; ++failure)
    {
        std::unique_ptr<TestCenter> audio;
        if (!allocation_fails(failure, [&] { audio = std::make_unique<TestCenter>("", port); }))
        {
            check(failure > 0 && audio->diag_port() == port, "Startup succeeds after allocation rollback");
            return;
        }
        check(!audio, "Failed startup must not publish a center");
    }
    check(false, "Could not rebind after startup allocation failures");
}

struct WavOutputBinding final : NodeBinding
{
    WavOutputBinding(const std::string &path, SampleFormat format)
        : driver(path, format) {}

    void bind(NodeId, Node &node) override
    {
        auto *endpoint = dynamic_cast<Playback *>(&node);
        if (!endpoint)
            throw Error(RetCode::ETYPE);
        driver.bind(*endpoint);
        if (fail_after_bind)
            throw Error(RetCode::FAILED);
    }
    const Backend *backend() const noexcept override { return &driver; }
    void start() override { driver.start(); }
    void stop() noexcept override { driver.stop(); }
    void unbind() noexcept override
    {
        driver.unbind();
        if (unbound)
            *unbound = !driver.bound();
    }

    WavPlayback driver;
    bool fail_after_bind = false;
    bool *unbound = nullptr;
};

NodeId add_wav_output(GraphService &graph, const std::string &path, PortSpec spec)
{
    auto endpoint = std::make_unique<Playback>(spec.bandwidth, spec.channels, 10ms);
    auto binding = std::make_unique<WavOutputBinding>(path, spec.format);
    return graph.add_endpoint(std::move(endpoint), std::move(binding));
}

void binding_transitions()
{
    struct Probe final : NodeBinding
    {
        Probe(std::string &events, char name) : events(events), name(name) {}
        void bind(NodeId, Node &) override {}
        void start() override
        {
            events += name;
            if (fail)
                throw Error(RetCode::FAILED);
            if (fail_clock)
                heap::fail_after = 0; // The last binding starts just before std::thread construction.
        }
        void on_started() noexcept override { events += static_cast<char>(name - 'a' + 'A'); }
        void stop() noexcept override { events += '-'; events += name; }
        void unbind() noexcept override { events += '!'; events += name; }
        std::string &events;
        char name;
        bool fail = false;
        bool fail_clock = false;
    };

    CommandQueue queue;
    queue.sync([&] {
        std::string events;
        events.reserve(64);
        DiagJournal journal;
        GraphService graph(queue, period, journal);
        const auto sink = graph.add_endpoint(std::make_unique<PacketSink>(planar), std::make_unique<Probe>(events, 'b'));
        const auto source = graph.add_endpoint(std::make_unique<Matrix>(rate, 1), std::make_unique<Probe>(events, 'a'));
        graph.connect(source, sink);
        graph.commit();
        check(events.empty(), "Publishing a stopped plan does not start endpoints");
        graph.binding<Probe>(sink).fail = true;
        expect_error(RetCode::FAILED, [&] { graph.start(); });
        check(events == "ab-b-a", "Start failure rolls back attempted endpoints in reverse order");
        graph.binding<Probe>(sink).fail = false;
        events.clear();
        graph.start();
        check(events == "abBA", "Start in plan order and notify in node ID order");
        events.clear();
        graph.commit();
        graph.set_paused(source, true);
        graph.commit();
        check(events == "-a", "Keep unchanged endpoints running");
        graph.set_paused(source, false);
        graph.commit();
        check(events == "-aaA", "Only rejoining endpoints start and receive a notification");
        events.clear();
        graph.set_paused(sink, true);
        graph.commit();
        check(events == "-b-a", "Stop departed endpoints in reverse plan order");
        graph.remove(source);
        check(events == "-b-a", "Even an off-plan binding remains alive until publication");
        graph.commit();
        check(events == "-b-a!a", "Unbind once without another stop on commit");

        graph.set_paused(sink, false);
        graph.commit();
        expect_error(RetCode::CYCLE, [&] {
            graph.edit_nodes([&] {
                graph.remove(sink);
                throw Error(RetCode::CYCLE);
            });
        });
        graph.set_paused(sink, true);
        graph.set_paused(sink, false);
        graph.commit();
        check(graph.binding<Probe>(sink).name == 'b', "A failed edit leaves no removal for the next commit");
        const auto c = graph.add_endpoint(std::make_unique<PacketSink>(planar), std::make_unique<Probe>(events, 'c'));
        const auto d = graph.add_endpoint(std::make_unique<PacketSink>(planar), std::make_unique<Probe>(events, 'd'));
        graph.remove(sink);
        expect_error(RetCode::ENODE, [&] { graph.binding<Probe>(sink); });
        expect_error(RetCode::ENODE, [&] { graph.remove(sink); });
        graph.binding<Probe>(d).fail = true;
        events.clear();
        check(allocation_fails(0, [&] { graph.commit(); }) && events.empty() && graph.in_plan(sink),
              "A compile allocation failure leaves the published binding running");
        expect_error(RetCode::FAILED, [&] { graph.commit(); });
        check(events == "cd-d-c" && graph.dirty() && graph.in_plan(sink) && !graph.in_plan(c) && !graph.in_plan(d),
              "Roll back only attempted starts in reverse order, without notifications or retirement");
        graph.binding<Probe>(d).fail = false;
        events.clear();
        graph.commit();
        check(events == "cd-b!bCD" && !graph.dirty() && !graph.in_plan(sink) && graph.in_plan(c) && graph.in_plan(d),
              "Retry starts additions before retirement and notifies only after success");
        const auto unused = graph.add_endpoint(std::make_unique<PacketSink>(planar), std::make_unique<Probe>(events, 'e'));
        graph.set_paused(unused, true);
        events.clear();
        graph.stop();
        graph.stop();
        check(events == "-d-c", "Only running bindings stop once, in reverse plan order");
        graph.remove(c);
        const auto generation = graph.plan_generation();
        graph.binding<Probe>(d).fail_clock = true;
        events.clear();
        check(allocation_fails(128, [&] { graph.start(); }), "Fail clock allocation after starting the last binding");
        check(events == "d-d" && graph.dirty() && graph.in_plan(c) && graph.plan_generation() == generation,
              "A failed clock launch stops attempted bindings without publishing or unbinding");
        graph.binding<Probe>(d).fail_clock = false;
        events.clear();
        graph.start();
        check(events == "d!cD" && !graph.dirty() && !graph.in_plan(c) && graph.plan_generation() == generation + 1,
              "A successful start publishes and retires the pending endpoint exactly once");
    });
}

void meter_edit_rollback()
{
    CommandQueue queue;
    queue.sync([&] {
        DiagJournal journal;
        GraphService graph(queue, period, journal);
        DiagMeters meters(graph);
        const auto source = graph.add_node(std::make_unique<Matrix>(rate, 1));
        graph.connect(source, graph.add_node(std::make_unique<PacketSink>(planar)));
        graph.commit();

        const auto retry = [&](auto edit) {
            const auto before = graph.dump_json();
            for (int at = 0; at < 128; ++at)
            {
                std::string reply;
                if (!allocation_fails(at, [&] { reply = edit(); }))
                {
                    check(at > 0 && !graph.dirty(), "The retried edit publishes a clean draft");
                    return reply;
                }
                check(graph.dump_json() == before, "A failed meter edit must restore the plan and draft");
            }
            throw std::runtime_error("Meter edit could not be retried");
        };

        const auto attached = retry([&] { return meters.attach(source); });
        check(attached.find("id=") == 0, "A probe is attached after allocation failures");
        check(retry([&] { return meters.detach_all(); }) == "removed=1", "Rollback keeps ownership of the original probe");
        check(meters.detach_all() == "removed=0", "The probe is removed once");
    });
}

void graph_service_binding_rollback()
{
    TempWave files("graph-binding-rollback");
    CommandQueue queue;
    queue.sync([&] {
        DiagJournal journal;
        GraphService graph(queue, period, journal);
        graph.commit();
        const auto path = files.path();
        const auto make_binding = [&] { return std::make_unique<WavOutputBinding>(path, pcm.format); };
        const auto make_endpoint = [] { return std::make_unique<Playback>(pcm.bandwidth, pcm.channels, 10ms); };
        expect_error(RetCode::EPARAM, [&] { graph.add_endpoint({}, make_binding()); });
        expect_error(RetCode::EPARAM, [&] { graph.add_endpoint(make_endpoint(), {}); });
        expect_error(RetCode::ETYPE, [&] {
            graph.add_endpoint(std::make_unique<Capture>(pcm.bandwidth, pcm.channels, 10ms), make_binding());
        });
        check(graph.dump_json().find("\"type\":\"Capture\"") == std::string::npos,
              "A node with an incompatible type is not published");

        bool unbound = false;
        auto binding = make_binding();
        binding->fail_after_bind = true;
        binding->unbound = &unbound;
        expect_error(RetCode::FAILED, [&] { graph.add_endpoint(make_endpoint(), std::move(binding)); });
        check(!graph.dirty(), "Failed bindings must not dirty a clean draft");
        check(unbound, "Rollback explicitly unbinds the backend before destroying it");
        check(graph.dump_json().find("\"type\":\"Playback\"") == std::string::npos,
              "The failed endpoint is removed from the graph");

        const auto pending = graph.add_node(std::make_unique<Matrix>(rate, 1));
        expect_error(RetCode::ETYPE, [&] {
            graph.add_endpoint(std::make_unique<Capture>(pcm.bandwidth, pcm.channels, 10ms), make_binding());
        });
        check(graph.dirty() && graph.find_node<Matrix>(pending), "Rollback preserves pending user edits");
    });
}

void graph_service_allocation_rollback()
{
    TempWave files("graph-rollback");
    const auto path = files.path();
    CommandQueue queue;
    queue.sync([&] {
        DiagJournal journal;
        GraphService graph(queue, period, journal);
        NodeId sink;
        const PortSpec target(BandWidth::Full, 2, SampleFormat::S16LE);
        for (int at = 0; at < 128; ++at)
        {
            if (!allocation_fails(at, [&] { sink = add_wav_output(graph, path, target); }))
                break;
            WavFile file;
            check(file.open_read(path) == RetCode::IOFAILED, "Allocation failure must precede file creation");
        }
        check(static_cast<bool>(sink), "The same WAV path remains available for retry");

        const auto source = graph.add_node(std::make_unique<Matrix>(BandWidth::Full, 2));
        graph.commit();
        for (int at = 0; at < 128; ++at)
        {
            const auto failed = allocation_fails(at, [&] { graph.connect(source, sink); });
            if (failed)
            {
                const auto snapshot = graph.dump_json();
                check(snapshot.find("\"dirty\":false") != std::string::npos &&
                          snapshot.find("\"connections\":[]") != std::string::npos,
                      "A failed connection leaves the draft and its bookkeeping unchanged");
                expect_error(RetCode::ECONN, [&] { graph.disconnect(sink); });
            }
            else
            {
                graph.commit();
                check(at > 0 && graph.dump_json().find("\"type\":\"Matrix\",\"in_plan\":true") != std::string::npos,
                      "The connection publishes after allocation failures");
                graph.disconnect(sink);
                graph.commit();
                const auto snapshot = graph.dump_json();
                check(snapshot.find("\"type\":\"Matrix\",\"in_plan\":false") != std::string::npos &&
                          snapshot.find("\"connections\":[]") != std::string::npos,
                      "Disconnect removes the edge and keeps the explicitly created node");
                return;
            }
        }
        check(false, "The link eventually connects after the allocation failures");
    });
}

void graph_service_live_commit_failure()
{
    CommandQueue queue;
    int failures = 0;
    for (int at = 0; at < 128; ++at)
    {
        TempWave files("live-commit");
        const auto first_path = files.path("-first.wav");
        const auto second_path = files.path("-second.wav");
        const auto third_path = files.path("-third.wav");
        const auto failed = queue.sync([&] {
            DiagJournal journal;
            GraphService graph(queue, period, journal);
            const auto first = add_wav_output(graph, first_path, pcm);
            const auto second = add_wav_output(graph, second_path, pcm);
            const auto third = add_wav_output(graph, third_path, pcm);
            graph.set_paused(second, true);
            graph.set_paused(third, true);
            graph.start();
            graph.set_paused(second, false);
            graph.set_paused(third, false);

            if (!allocation_fails(at, [&] { graph.commit(); }))
                return false;
            const auto after = graph.dump_json();
            const auto backend_running = [](const std::string &snapshot, NodeId id) {
                return snapshot.find("\"node\":" + std::to_string(id.node()) + ",\"state\":\"Running\"") !=
                       std::string::npos;
            };
            ++failures;
            check(after.find("\"dirty\":true") != std::string::npos &&
                      after.find("\"engine\":{\"state\":\"Running\"") != std::string::npos &&
                      after.find("\"plan\":1,") != std::string::npos &&
                      graph.in_plan(first) && !graph.in_plan(second) && !graph.in_plan(third) &&
                      backend_running(after, first) &&
                      !backend_running(after, second) && !backend_running(after, third),
                  "Every failure retains the old running plan and rolls back new backends");
            graph.commit();
            const auto recovered = graph.dump_json();
            check(backend_running(recovered, first) && backend_running(recovered, second) &&
                      backend_running(recovered, third),
                  "Retry brings up every backend");
            return true;
        });
        if (!failed)
        {
            check(failures > 0, "Exercise live commit allocation failures");
            return;
        }
    }
    check(false, "Live graph submission eventually succeeds");
}

template <class Driver, class Endpoint, class... Args>
void check_binding_rollback(Driver &driver, Endpoint &endpoint, NullBackend &replacement, const Args &...args)
{
    for (int at = 0; at < 128; ++at)
    {
        if (!allocation_fails(at, [&] { driver.bind(endpoint, args...); }))
        {
            check(at > 0 && driver.bound(), "A retry eventually prepares the complete backend workspace");
            driver.unbind();
            return;
        }
        check(!driver.bound() && driver.device_spec() == PortSpec{} && !driver.device_max_frames() &&
                  !driver.uses_channel_map(),
              "An allocation failure clears the provisional binding");
        replacement.bind(endpoint);
        replacement.unbind();
    }
    check(false, "All binding allocations were visited");
}

void backend_allocation_rollback()
{
    const PortSpec device(BandWidth::Wide, 1, SampleFormat::S16LE);
    Capture capture(rate, 1, 5ms);
    Playback playback(rate, 1, 5ms);
    capture.prepare(period);
    playback.prepare(period);
    BackendCalls calls;
    TestBackend active(device, 80, &calls);
    PushSource push(device);
    PullSink pull(device);
    NullBackend replacement(SampleFormat::F32LE);
    check_binding_rollback(active, capture, replacement);
    check(calls.opens == calls.closes, "The active driver closes every provisional device");
    const float weights[]{0.5f, 0.5f};
    BackendCalls mapped_calls;
    TestBackend mapped({device.bandwidth, 2, device.format}, 80, &mapped_calls);
    check_binding_rollback(mapped, capture, replacement, View<const float>{weights, 2});
    check(mapped_calls.opens == mapped_calls.closes, "Mapping allocation failures close each provisional device");
    check_binding_rollback(push, capture, replacement);
    check_binding_rollback(pull, playback, replacement);
}

class MeasureRender final : public NodeT<1, 0>
{
  public:
    explicit MeasureRender(bool start) : NodeT({planar}, {}), start_(start)
    {
    }

    void process(const ProcessContext &) noexcept override
    {
        if (start_)
        {
            heap::operations = 0;
            heap::measuring = true;
        }
        else
        {
            heap::measuring = false;
            operations += heap::operations;
            ++blocks;
        }
    }

    std::size_t operations = 0, blocks = 0;

  private:
    bool start_;
};

void render_and_passive_io_without_heap()
{
    const auto source_rate = BandWidth::CDQuality;
    const PortSpec source_spec(source_rate, 1, SampleFormat::F32LE);
    Graph graph;
    Engine engine(period);
    ClockedGraph clock(graph, engine);
    graph.emplace_node<MeasureRender>(true);
    const auto capture = graph.emplace_node<Capture>(source_rate, 1, 5ms);
    const auto convert = graph.emplace_node<Convert>(PortSpec(source_rate, 1, SampleFormat::F32P), planar);
    const auto matrix = graph.emplace_node<Matrix>(rate, 1, 0.5f);
    const auto nlms = graph.emplace_node<Nlms>(rate, 1, 32);
    const auto mixer = graph.emplace_node<Mixer>(rate, 1, 2);
    const auto background = graph.emplace_node<FloatSource>(rate, 1, [](std::uint64_t, std::size_t) { return 0.25f; });
    const auto playback = graph.emplace_node<Playback>(rate, 1, 5ms);
    connect(graph, capture, convert);
    connect(graph, convert, matrix);
    connect(graph, matrix, nlms, 0);
    connect(graph, background, nlms, 1);
    connect(graph, nlms, mixer);
    connect(graph, background, mixer, 1);
    graph.node<Mixer>(mixer)->set_high_priority(0, true);
    connect(graph, mixer, playback);
    const auto probe = graph.emplace_node<MeasureRender>(false);
    commit(graph, engine);
    const auto *render = graph.node<MeasureRender>(probe);
    PushSource input(source_spec);
    PullSink output(pcm);
    input.bind(*graph.node<Capture>(capture));
    output.bind(*graph.node<Playback>(playback));
    input.start();
    output.start();
    clock.start();
    Pcm source(source_spec, 221), sink(pcm, 240);
    std::size_t transfers = 0;
    for (std::size_t tick = 0; tick < 8; ++tick)
    {
        const std::size_t frames = tick % 2 ? 220 : 221;
        // Cover the initial idle block, streaming, tail flush, idle, and resumed input.
        const bool active = tick != 0 && (tick < 4 || tick >= 6);
        heap::operations = 0;
        heap::measuring = true;
        const auto pushed = active ? input.push(source.input(0, frames)) : 0;
        heap::measuring = false;
        transfers += heap::operations;
        clock.advance();
        heap::operations = 0;
        heap::measuring = true;
        const auto pulled = output.pull(sink.output(0, 240));
        heap::measuring = false;
        transfers += heap::operations;
        check(pushed == (active ? frames : 0) && pulled == 240,
              "Passive playback keeps transferring blocks across capture gaps");
    }
    check(render->blocks == 8 && render->operations == 0 && transfers == 0,
          "DSP, render buffers and passive backend I/O reuse prepared memory");
}

void player_render_without_heap()
{
    Player player(rate, 1);
    const auto voices = Player::default_voices;
    check(player.voice_count() == voices, "The player uses its default voice count");
    player.prepare(period);
    float samples[240], normal[240]{}, high[240]{};
    constexpr float level = 0.25f;
    std::fill_n(samples, 240, level);
    const IFBlock input(samples, 1, 240, 240);
    const OBBlock outputs[]{{reinterpret_cast<std::uint8_t *>(normal), planar, 240},
                            {reinterpret_cast<std::uint8_t *>(high), planar, 240}};
    const ProcessContext context{period, 0, {}, {outputs, 2}};
    for (std::size_t slot = 0; slot < player.voice_count(); ++slot)
    {
        player.slot(slot).open(slot % 2 != 0);
        check(player.slot(slot).write(input) == 240, "Fill a full block in every player slot");
    }
    heap::operations = 0;
    heap::measuring = true;
    player.process(context);
    heap::measuring = false;
    const auto normal_sum = static_cast<float>((voices + 1) / 2) * level;
    const auto high_sum = static_cast<float>(voices / 2) * level;
    check(normal[239] == normal_sum && high[239] == high_sum, "All default voices contribute to the render block");
    heap::measuring = true;
    player.process(context);
    heap::measuring = false;
    check(normal[239] == 0 && high[239] == 0 && heap::operations == 0, "Full and empty player renders avoid the heap");
}

void active_workers_without_heap()
{
    const auto measure_worker = [](bool start) {
        if (start)
            heap::operations = 0;
        else
            heap::worker_operations.fetch_add(heap::operations, std::memory_order_relaxed);
        heap::measuring = start;
    };
    heap::worker_operations = 0;
    for (const auto channels : {std::size_t{1}, std::size_t{2}})
    {
        Capture capture(rate, 1, 5ms);
        Playback playback(rate, 1, 5ms);
        capture.prepare(period);
        playback.prepare(period);
        const PortSpec device(rate, channels, pcm.format);
        TestBackend source(device, 240), sink(device, 240);
        source.measure_io = sink.measure_io = measure_worker;
        source.gated = sink.gated = true;
        const float capture_map[]{0.5f, 0.5f}, playback_map[]{1.0f, 1.0f};
        const auto mapped = channels == 2;
        source.bind(capture, mapped ? View<const float>{capture_map, 2} : View<const float>{});
        sink.bind(playback, mapped ? View<const float>{playback_map, 2} : View<const float>{});
        float samples[240]{};
        const OBBlock block(reinterpret_cast<std::uint8_t *>(samples), planar, 240);
        const IBBlock output = block;
        for (int pass = 0; pass < 2; ++pass)
        {
            source.start();
            sink.start();
            check(source.wait_for_io() && sink.wait_for_io(), "Both workers reach their first batch");
            for (std::uint64_t tick = 0; tick < 16; ++tick)
            {
                check(source.run_batch(), "The capture worker supplies a batch");
                capture.process({period, tick, {}, {&block, 1}});
                playback.process({period, tick, {&output, 1}, {}});
                check(sink.run_batch(), "The playback worker consumes a batch");
            }
            source.stop();
            sink.stop();
            check(source.last_error() == RetCode::OK && sink.last_error() == RetCode::OK,
                  "Both workers stop after steady transfers");
        }
    }
    check(heap::worker_operations.load() == 0, "The restarted workers use the prepared endpoint buffers");
}

void network_io_without_heap()
{
    const PortSpec mono_s16(BandWidth::Wide, 1, SampleFormat::S16LE);
    TestCenter audio("", 0, BlockPeriod::INR_10MS);
    const auto port = audio.configure_network(0, "127.0.0.1");
    const auto source = create_ipush(audio, mono_s16);
    const auto tx = create_onet(audio, 1, BandWidth::Wide, 1, NetCodec::Pcm);
    const auto rx = create_inet(audio, 2, BandWidth::Wide, 1);
    const auto sink = create_opull(audio, mono_s16);
    audio.connect(source, tx);
    audio.connect(rx, sink);
    check_status(add_net_destination(audio, tx, {"127.0.0.1", port, 2}));
    audio.start();

    std::vector<std::int16_t> input(160, 4096);
    std::vector<std::int16_t> output(160, 0);
    const auto has_signal = [](const std::vector<std::int16_t> &samples, std::size_t count) {
        for (std::size_t i = 0; i < count; ++i)
            if (samples[i] > 1000)
                return true;
        return false;
    };

    // Establish the receiver session and reach steady-state streaming first.
    wait_for([&] {
        (void)io::push(*audio.graph, source, input.data(), input.size());
        const auto got = io::pull(*audio.graph, sink, output.data(), output.size());
        return has_signal(output, got);
    }, "Establish loopback network stream before disabling heap allocations");

    // Disable all heap allocations across all threads while steady-state UDP TX/RX continues.
    std::size_t steady_frames = 0;
    {
        const auto restore = []() noexcept { heap::fail_all_threads = false; };
        ScopeExit<decltype(restore)> reset(restore);
        heap::fail_all_threads = true;
        for (int i = 0; i < 15; ++i)
        {
            (void)io::push(*audio.graph, source, input.data(), input.size());
            std::this_thread::sleep_for(10ms);
            const auto got = io::pull(*audio.graph, sink, output.data(), output.size());
            if (has_signal(output, got))
                steady_frames += got;
        }
    }
    check(steady_frames > 0, "Steady-state UDP send, receive, and timer re-arming avoid heap allocations");
    audio.stop();
}
} // namespace

int main(int argc, char **argv)
{
    return aereborn::test::run_tests(
        argc, argv,
        {{"commit_allocation_rollback", commit_allocation_rollback},
         {"control_allocation_failure", control_allocation_failure},
         {"backend_allocation_rollback", backend_allocation_rollback},
         {"channel_map_allocation_failure", channel_map_allocation_failure},
         {"passive_registry_allocation_rollback", passive_registry_allocation_rollback},
         {"binding_transitions", binding_transitions},
         {"meter_edit_rollback", meter_edit_rollback},
         {"graph_service_binding_rollback", graph_service_binding_rollback},
         {"graph_service_allocation_rollback", graph_service_allocation_rollback},
         {"graph_service_live_commit_failure", graph_service_live_commit_failure},
         {"command_queue_sync_without_heap", command_queue_sync_without_heap},
         {"audio_center_stop_without_heap", audio_center_stop_without_heap},
         {"audio_center_destroy_without_heap", audio_center_destroy_without_heap},
         {"audio_center_diag_startup_rollback", audio_center_diag_startup_rollback},
         {"render_and_passive_io_without_heap", render_and_passive_io_without_heap},
         {"player_render_without_heap", player_render_without_heap},
         {"active_workers_without_heap", active_workers_without_heap},
         {"network_io_without_heap", network_io_without_heap}});
}
#endif
