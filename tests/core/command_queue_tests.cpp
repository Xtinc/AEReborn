#include "core/command_queue.h"
#include "core/audio_engine.h"
#include "plugins/dsp_nodes.h"
#include "tests/support/audio_fixture.h"
#include <atomic>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace
{
using namespace aereborn;
using namespace aereborn::test;
using namespace std::chrono_literals;
constexpr auto timeout = 3s;

void scope_exit_move()
{
    int calls = 0;
    const auto cleanup = [&]() noexcept { ++calls; };
    {
        auto source = make_scope_exit(cleanup);
        auto target = std::move(source);
        check(calls == 0, "Moving a guard does not run its cleanup");
    }
    check(calls == 1, "Only the destination runs the cleanup");
    {
        auto guard = make_scope_exit(cleanup);
        guard.dismiss();
        auto target = std::move(guard);
        (void)target;
    }
    check(calls == 1, "Moving a dismissed guard preserves dismissal");
}

class Gate
{
  public:
    void enter()
    {
        entered_.set_value();
        release_signal_.wait_for(timeout);
    }

    void wait() { check(entered_signal_.wait_for(timeout) == std::future_status::ready, "The worker enters the gate"); }
    void open() { release_.set_value(); }

  private:
    std::promise<void> entered_;
    std::promise<void> release_;
    std::future<void> entered_signal_ = entered_.get_future();
    std::future<void> release_signal_ = release_.get_future();
};

void command_queue_sync_and_post()
{
    struct Counter
    {
        Counter() = default;
        Counter(const Counter &) = delete;
        int &operator()()
        {
            ++value;
            return value;
        }
        int value = 0;
    } counter;

    std::vector<int> order;
    CommandQueue queue;
    check(!queue.on_thread(), "The submitting thread is not the worker");
    check(!queue.post({}), "An empty task is rejected");
    check(queue.sync([] { return NodeId::make(7); }) == NodeId::make(7), "sync returns a node ID");
    check(queue.sync([] { return std::string("ready"); }) == "ready", "sync returns a string");
    const auto item = queue.sync([value = std::make_unique<int>(42)]() mutable { return std::move(value); });
    check(item && *item == 42, "sync accepts a move-only callable and returns its result");

    struct Value
    {
        explicit Value(int number) : number(number) {}
        int number;
    };
    check(queue.sync([] { return Value(5); }).number == 5, "A result needs no default constructor");
    auto &result = queue.sync(counter);
    check(&result == &counter.value && result == 1, "External sync calls the original object by reference");
    queue.sync([&] {
        check(queue.on_thread(), "The worker identifies itself");
        order.push_back(1);
        check(queue.post([&] { order.push_back(4); }), "The worker can submit asynchronous tasks");
        auto &nested = queue.sync(counter);
        check(&nested == &counter.value && nested == 2, "Reentrant sync calls the same object");
        queue.sync([&] { order.push_back(2); });
        order.push_back(3);
    });
    check(queue.post([&] { order.push_back(5); }), "Submit a second asynchronous task");
    queue.sync([&] {
        check(order == std::vector<int>({1, 2, 3, 4, 5}), "Nested sync is inline and immediate tasks follow FIFO");
    });
    expect_error(RetCode::EPARAM, [&] { queue.sync([] { throw Error(RetCode::EPARAM); }); });
    struct CommandFailure : std::runtime_error
    {
        using std::runtime_error::runtime_error;
    };
    expect_exception<CommandFailure>([&] { queue.sync([] { throw CommandFailure("command failed"); }); });
}

void command_queue_wake_between_batches()
{
    struct WakeState
    {
        int commands = 0;
        int commands_at_wake = 0;
        int calls = 0;
    } state;
    CommandQueue::Task refill;
    CommandQueue queue;
    refill = [&] {
        if (++state.commands < 20)
            queue.post(refill);
    };
    queue.sync([&] {
        queue.set_wake_handler(
            [](void *context) noexcept {
                auto &wake = *static_cast<WakeState *>(context);
                wake.commands_at_wake = wake.commands;
                ++wake.calls;
            },
            &state);
        queue.wake_at(CommandQueue::Clock::now());
        refill();
    });
    queue.sync([&] {
        check(state.calls == 1 && state.commands_at_wake == 1,
              "A due wake runs once before the next batch while commands keep arriving");
    });
}

void command_queue_stop_and_concurrency()
{
    struct WakeState
    {
        Gate running;
        int calls = 0;
    } wake;
    std::atomic<int> calls{0};
    std::atomic<int> sync_calls{0};
    std::atomic<bool> all_on_worker{true};
    std::vector<int> shutdown;
    shutdown.reserve(2);
    CommandQueue queue;
    const auto command = [&] {
        if (!queue.on_thread())
            all_on_worker = false;
        ++calls;
    };
    std::vector<std::future<void>> producers;
    for (int i = 0; i < 4; ++i)
    {
        producers.push_back(std::async(std::launch::async, [&] {
            for (int n = 0; n < 100; ++n)
            {
                queue.sync(command);
                check(queue.post(command), "Concurrent post succeeds while the queue is open");
            }
        }));
    }
    for (auto &producer : producers)
        producer.get();
    queue.sync([] {});
    check(all_on_worker && calls == 800, "All producers' commands run on the queue worker");

    queue.sync([&] {
        queue.set_wake_handler(
            [](void *context) noexcept {
                auto &state = *static_cast<WakeState *>(context);
                if (++state.calls == 1)
                    state.running.enter();
            },
            &wake);
    });
    queue.wake();
    wake.running.wait();
    check(queue.post([&] { shutdown.push_back(1); }), "An immediate task is accepted before shutdown");
    queue.wake();

    auto syncing = std::async(std::launch::async, [&] {
        try
        {
            queue.sync([&] { ++sync_calls; });
            return true;
        }
        catch (const Error &error)
        {
            check(error.code() == RetCode::ESTATE, "The racing sync gets the shutdown error");
            return false;
        }
    });
    auto stopping = std::async(std::launch::async, [&] {
        queue.stop([&] { shutdown.push_back(queue.sync([&] { return queue.on_thread() ? 2 : -2; })); });
    });
    const auto deadline = CommandQueue::Clock::now() + timeout;
    bool closed = false;
    while (CommandQueue::Clock::now() < deadline)
    {
        if (!queue.post([] {}))
        {
            closed = true;
            break;
        }
        std::this_thread::sleep_for(1ms);
    }
    const bool waited = stopping.wait_for(0ms) == std::future_status::timeout;
    wake.running.open();
    stopping.get();
    check(closed && waited && wake.calls == 1, "Stop waits for the in-flight wake and discards the pending wake");
    check(sync_calls == (syncing.get() ? 1 : 0), "A sync racing stop runs exactly once if accepted");
    check(shutdown == std::vector<int>({1, 2}), "Stop drains accepted commands before running cleanup on the worker");

    const auto verify_closed = [&] {
        check(!queue.on_thread(), "A stopped worker has no thread identity");
        expect_error(RetCode::ESTATE, [&] { queue.sync([] {}); });
        check(!queue.post([] {}), "A stopped queue rejects new asynchronous commands");
    };
    verify_closed();
    std::async(std::launch::async, verify_closed).get();
    queue.stop([&] { shutdown.push_back(3); });
    check(shutdown.size() == 2, "Repeated stop ignores a new cleanup");
}

class Meter final : public NodeT<1, 0>
{
  public:
    Meter() : NodeT({PortSpec(BandWidth::Full, 1, SampleFormat::F32P)}, {}) {}
    void process(const ProcessContext &) noexcept override { ++blocks; }
    std::size_t blocks = 0;
};

void command_queue_engine_control()
{
    constexpr auto rate = BandWidth::Full;
    Graph graph;
    Engine engine(BlockPeriod::INR_05MS);
    NodeId matrix{}, meter{};
    ConnId output{};
    CommandQueue queue;
    queue.sync([&] {
        const auto source = graph.emplace_node<FloatSource>(rate, 1, constant_samples(0.25f));
        matrix = graph.emplace_node<Matrix>(rate, 1);
        meter = graph.emplace_node<Meter>();
        graph.connect(source, matrix);
        output = graph.connect(matrix, meter);
        commit(graph, engine);
        engine.start();
    });

    constexpr int edits = 8;
    std::vector<std::future<void>> producers;
    for (int i = 0; i < 4; ++i)
    {
        producers.push_back(std::async(std::launch::async, [&, i] {
            for (int n = 0; n < edits; ++n)
            {
                queue.sync([&] {
                    const auto generation = engine.plan_generation();
                    graph.node<Matrix>(matrix)->set_gain(0.25f * (i + 1));
                    graph.disconnect(output);
                    output = graph.connect(matrix, meter);
                    commit(graph, engine);
                    check(engine.plan_generation() == generation + 1, "A graph edit publishes one plan");
                });
            }
        }));
    }
    for (auto &producer : producers)
        producer.get();

    queue.stop([&] { engine.stop(); });
    check(engine.plan_generation() == 1 + producers.size() * edits, "Every edit was committed");
    check(engine.tick_position() > 0 && graph.node<Meter>(meter)->blocks > 0, "The clock processed the graph");
    check(engine.state() == Engine::State::Ready, "The queue cleanup stopped the clock");
}
} // namespace

int main(int argc, char **argv)
{
    return aereborn::test::run_tests(argc, argv, {{"scope_exit_move", scope_exit_move},
                                                {"command_queue_sync_and_post", command_queue_sync_and_post},
                                                {"command_queue_wake_between_batches", command_queue_wake_between_batches},
                                                {"command_queue_stop_and_concurrency", command_queue_stop_and_concurrency},
                                                {"command_queue_engine_control", command_queue_engine_control}});
}
