#include "test_harness.hpp"

using namespace graph;
using namespace test_support;
using namespace std::chrono_literals;

namespace {

struct TrackedOutput {
    static inline std::atomic<int> constructions{0};
    static inline std::atomic<int> destructions{0};

    int value = 0;

    TrackedOutput() { constructions.fetch_add(1, std::memory_order_relaxed); }
    ~TrackedOutput() { destructions.fetch_add(1, std::memory_order_relaxed); }

    static void reset() {
        constructions.store(0, std::memory_order_relaxed);
        destructions.store(0, std::memory_order_relaxed);
    }
};

struct alignas(64) AlignedTrackedOutput {
    static inline std::atomic<int> destructions{0};

    int value = 0;

    ~AlignedTrackedOutput() {
        destructions.fetch_add(1, std::memory_order_relaxed);
    }
};

struct ThrowingDefaultOutput {
    static inline std::atomic<int> construction_attempts{0};
    static inline std::atomic<int> destructions{0};

    ThrowingDefaultOutput() {
        construction_attempts.fetch_add(1, std::memory_order_relaxed);
        throw CustomError(13);
    }
    ~ThrowingDefaultOutput() {
        destructions.fetch_add(1, std::memory_order_relaxed);
    }
};

} // namespace

TEST(tracked_output_is_destroyed_once_after_successful_run) {
    TrackedOutput::reset();
    GraphBuilder builder;
    auto root = builder.source<int>([](int& out) { out = 5; });
    auto tracked = builder.compute<TrackedOutput>().depends_on(
        root, [](const int& in, TrackedOutput& out) { out.value = in * 2; });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);
    {
        Run run = graph.run_to_completion(pool);
        CHECK(run.wait().ok());
        CHECK(run.get(tracked).value == 10);
        CHECK(TrackedOutput::constructions.load() == 1);
        CHECK(TrackedOutput::destructions.load() == 0);
    }
    CHECK(TrackedOutput::destructions.load() == 1);
}

TEST(tracked_output_is_destroyed_when_callback_throws) {
    TrackedOutput::reset();
    GraphBuilder builder;
    auto failing_source = builder.source<TrackedOutput>([](TrackedOutput& out) {
        out.value = 1;
        throw CustomError(4);
    });
    auto root = builder.source<int>([](int& out) { out = 1; });
    auto failing_compute = builder.compute<TrackedOutput>().depends_on(
        root, [](const int&, TrackedOutput& out) {
            out.value = 2;
            throw CustomError(5);
        });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);
    {
        Run run = graph.run_to_completion(pool);
        RunReport report = run.wait();
        CHECK(!report.ok());
        CHECK(report.nodes[failing_source.node()].state == NodeState::Failed);
        CHECK(report.nodes[failing_compute.node()].state == NodeState::Failed);
        CHECK(TrackedOutput::constructions.load() == 2);
        CHECK(TrackedOutput::destructions.load() == 2);
    }
    CHECK(TrackedOutput::destructions.load() == 2);
}

TEST(aligned_output_uses_extended_alignment_and_is_destroyed) {
    AlignedTrackedOutput::destructions.store(0, std::memory_order_relaxed);
    GraphBuilder builder;
    auto root = builder.source<int>([](int& out) { out = 11; });
    auto node = builder.compute<AlignedTrackedOutput>().depends_on(
        root, [](const int& in, AlignedTrackedOutput& out) { out.value = in; });
    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);
    {
        Run run = graph.run_to_completion(pool);
        CHECK(run.wait().ok());
        const AlignedTrackedOutput& output = run.get(node);
        CHECK(output.value == 11);
        CHECK(reinterpret_cast<std::uintptr_t>(&output) %
                  alignof(AlignedTrackedOutput) ==
              0);
        CHECK(AlignedTrackedOutput::destructions.load() == 0);
    }
    CHECK(AlignedTrackedOutput::destructions.load() == 1);
}

TEST(many_nontrivial_outputs_destroy_each_constructed_slot_once) {
    TrackedOutput::reset();
    GraphBuilder builder;
    auto root = builder.source<int>([](int& out) { out = 1; });
    constexpr int kSuccesses = 20;
    std::vector<ComputeHandle<TrackedOutput>> nodes;
    nodes.reserve(kSuccesses);
    for (int i = 0; i < kSuccesses; ++i) {
        nodes.push_back(builder.compute<TrackedOutput>().depends_on(
            root, [i](const int&, TrackedOutput& out) { out.value = i; }));
    }
    auto failing_a = builder.compute<TrackedOutput>().depends_on(
        root, [](const int&, TrackedOutput& out) {
            out.value = -1;
            throw CustomError(21);
        });
    auto failing_b = builder.compute<TrackedOutput>().depends_on(
        root, [](const int&, TrackedOutput& out) {
            out.value = -2;
            throw CustomError(22);
        });
    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(4);
    {
        Run run = graph.run_to_completion(pool);
        RunReport report = run.wait();
        CHECK(!report.ok());
        CHECK(report.nodes[failing_a.node()].state == NodeState::Failed);
        CHECK(report.nodes[failing_b.node()].state == NodeState::Failed);
        CHECK(TrackedOutput::constructions.load() == kSuccesses + 2);
        // Only the two partial outputs from failed callbacks are destroyed so
        // far; successful outputs stay alive with the Run.
        CHECK(TrackedOutput::destructions.load() == 2);
        for (int i = 0; i < kSuccesses; ++i) {
            CHECK(run.get(nodes[static_cast<std::size_t>(i)]).value == i);
        }
    }
    CHECK(TrackedOutput::destructions.load() == kSuccesses + 2);
}

TEST(default_constructed_output_throw_fails_node_without_leak) {
    ThrowingDefaultOutput::construction_attempts.store(
        0, std::memory_order_relaxed);
    ThrowingDefaultOutput::destructions.store(0, std::memory_order_relaxed);
    GraphBuilder builder;
    auto failing = builder.source<ThrowingDefaultOutput>(
        [](ThrowingDefaultOutput&) {});
    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(1);
    Run run = graph.run_to_completion(pool);
    RunReport report = run.wait();
    CHECK(!report.ok());
    CHECK(report.nodes[failing.node()].state == NodeState::Failed);
    CHECK(ThrowingDefaultOutput::construction_attempts.load() == 1);
    CHECK(ThrowingDefaultOutput::destructions.load() == 0);
    expect_original_error([&] { (void)run.get(failing); }, 13);
}

TEST(tracked_output_share_extends_lifetime_past_run) {
    TrackedOutput::reset();
    GraphBuilder builder;
    auto root = builder.source<int>([](int& out) { out = 7; });
    auto tracked = builder.compute<TrackedOutput>().depends_on(
        root, [](const int& in, TrackedOutput& out) { out.value = in; });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);
    std::shared_ptr<const TrackedOutput> kept;
    {
        Run run = graph.start(pool);
        kept = run.share(tracked);
        CHECK(kept != nullptr);
        CHECK(kept->value == 7);
        CHECK(run.wait().ok());
        CHECK(TrackedOutput::destructions.load() == 0);
    }
    CHECK(kept != nullptr);
    CHECK(kept->value == 7);
    CHECK(TrackedOutput::destructions.load() == 0);
    kept.reset();
    CHECK(TrackedOutput::destructions.load() == 1);
}

TEST(multi_input_failure_skips_join) {
    GraphBuilder builder;

    auto good = builder.source<int>([](int& out, RunContext&) { out = 5; });
    auto failing = builder.compute<int>().depends_on(
        good, [](const int&, int&) { throw CustomError(7); });
    auto failing_first = builder.compute<int>().depends_on(
        failing, good,
        [](const int& a, const int& b, int& out) { out = a + b; });
    auto good_first = builder.compute<int>().depends_on(
        good, failing,
        [](const int& a, const int& b, int& out) { out = a + b; });
    auto sibling = builder.compute<int>().depends_on(
        good, [](const int& in, int& out) { out = in + 100; });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);
    Run run = graph.start(pool);
    RunReport report = run.wait();

    CHECK(!report.ok());
    CHECK(report.nodes[good.node()].state == NodeState::Succeeded);
    CHECK(report.nodes[failing.node()].state == NodeState::Failed);
    CHECK(report.nodes[failing_first.node()].state == NodeState::Skipped);
    CHECK(report.nodes[failing_first.node()].root_cause == failing.node());
    CHECK(report.nodes[good_first.node()].state == NodeState::Skipped);
    CHECK(report.nodes[good_first.node()].root_cause == failing.node());
    CHECK(report.nodes[sibling.node()].state == NodeState::Succeeded);
    CHECK(run.get(sibling) == 105);

    for (const ComputeHandle<int>& skipped : {failing_first, good_first}) {
        bool caught = false;
        try {
            (void)run.get(skipped);
        } catch (const UpstreamFailed& error) {
            caught = true;
            CHECK(error.root() == failing.node());
            CHECK(error.root_error() != nullptr);
        }
        CHECK(caught);
        CHECK_THROWS_AS((void)run.share(skipped), UpstreamFailed);
    }
    CHECK_THROWS_AS((void)run.share(failing), CustomError);
}

TEST(source_failure_skips_descendants) {
    GraphBuilder builder;

    auto failing = builder.source<int>(
        [](int&, RunContext&) { throw CustomError(11); });
    auto child = builder.compute<int>().depends_on(
        failing, [](const int& in, int& out) { out = in + 1; });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(1);
    Run run = graph.start(pool);
    RunReport report = run.wait();

    CHECK(!report.ok());
    CHECK(report.nodes[failing.node()].state == NodeState::Failed);
    CHECK(report.nodes[child.node()].state == NodeState::Skipped);
    CHECK(report.nodes[child.node()].root_cause == failing.node());
    expect_original_error([&] { (void)run.get(failing); }, 11);
}

TEST(throwing_callback_discards_partial_output) {
    struct Partial {
        int a = 1;
        int b = 2;
    };

    GraphBuilder builder;
    auto root = builder.source<int>([](int& out) { out = 5; });
    auto failing = builder.compute<Partial>().depends_on(
        root, [](const int& in, Partial& out) {
            out.a = in * 10;
            throw CustomError(3);
        });
    auto child = builder.compute<int>().depends_on(
        failing, [](const Partial& p, int& out) { out = p.a + p.b; });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(1);
    Run run = graph.start(pool);
    RunReport report = run.wait();

    CHECK(!report.ok());
    CHECK(report.nodes[failing.node()].state == NodeState::Failed);
    CHECK(report.nodes[child.node()].state == NodeState::Skipped);
    CHECK(report.nodes[child.node()].root_cause == failing.node());
    expect_original_error([&] { (void)run.get(failing); }, 3);
}

TEST(failure_continue_skips_only_descendants) {
    GraphBuilder builder;

    auto root = builder.source<int>([](int& out, RunContext&) { out = 1; });
    auto failing = builder.compute<int>().depends_on(
        root, [](const int&, int&) { throw CustomError(7); });
    auto child = builder.compute<int>().depends_on(
        failing, [](const int& in, int& out) { out = in + 1; });
    auto sibling = builder.compute<int>().depends_on(
        root, [](const int& in, int& out) { out = in + 100; });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);

    Run run = graph.start(pool);
    RunReport report = run.wait();

    CHECK(!report.ok());
    CHECK(report.nodes[root.node()].state == NodeState::Succeeded);
    CHECK(report.nodes[failing.node()].state == NodeState::Failed);
    CHECK(report.nodes[failing.node()].error != nullptr);
    CHECK(report.nodes[child.node()].state == NodeState::Skipped);
    CHECK(report.nodes[child.node()].root_cause == failing.node());
    CHECK(report.nodes[sibling.node()].state == NodeState::Succeeded);

    expect_original_error([&] { (void)run.get(failing); }, 7);

    bool caught_upstream = false;
    try {
        (void)run.get(child);
    } catch (const UpstreamFailed& error) {
        caught_upstream = true;
        CHECK(error.root() == failing.node());
        CHECK(error.root_error() != nullptr);
        try {
            std::rethrow_exception(error.root_error());
        } catch (const CustomError& original) {
            CHECK(original.code == 7);
        }
    }
    CHECK(caught_upstream);

    CHECK(run.get(sibling) == 101);
}

TEST(failure_failfast_cancels_unstarted_work) {
    GraphBuilder builder;

    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    bool slow_started = false;
    bool release_slow = false;
    std::atomic<bool> downstream_ran{false};

    auto root = builder.source<int>([](int& out, RunContext&) { out = 1; });

    [[maybe_unused]] auto slow = builder.compute<int>().depends_on(
        root, [&](const int& in, int& out) {
            {
                std::lock_guard<std::mutex> lock(gate_mutex);
                slow_started = true;
            }
            gate_cv.notify_all();

            std::unique_lock<std::mutex> lock(gate_mutex);
            const bool released = gate_cv.wait_for(
                lock, kTestTimeout, [&] { return release_slow; });
            if (!released) {
                throw std::runtime_error("slow node gate timed out");
            }
            out = in + 10;
        });

    auto failing = builder.compute<void>().depends_on(root, [&](const int&) {
        std::unique_lock<std::mutex> lock(gate_mutex);
        const bool started = gate_cv.wait_for(lock, kTestTimeout,
                                              [&] { return slow_started; });
        lock.unlock();
        if (!started) {
            throw std::runtime_error("failing node did not observe slow start");
        }
        throw CustomError(9);
    });

    auto downstream = builder.compute<void>().depends_on(slow, [&](const int&) {
        downstream_ran.store(true, std::memory_order_relaxed);
    });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);
    RunOptions options;
    options.failure_policy = FailurePolicy::FailFast;

    Run run = graph.start(pool, options);

    // Wait until FailFast has cancelled the not-yet-started downstream node.
    CHECK(wait_until([&] {
        RunReport snapshot = run.report();
        return snapshot.nodes[downstream.node()].state == NodeState::Cancelled;
    }));

    {
        std::lock_guard<std::mutex> lock(gate_mutex);
        release_slow = true;
    }
    gate_cv.notify_all();

    RunReport report = run.wait();
    CHECK(report.nodes[root.node()].state == NodeState::Succeeded);
    CHECK(report.nodes[failing.node()].state == NodeState::Failed);
    CHECK(report.nodes[slow.node()].state == NodeState::Succeeded);
    CHECK(report.nodes[downstream.node()].state == NodeState::Cancelled);
    CHECK(!downstream_ran.load());

    CHECK(run.get(slow) == 11);
}

TEST(failfast_does_not_finish_run_while_callback_is_running) {
    GraphBuilder builder;
    auto root = builder.input<int>(1);

    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    bool slow_started = false;
    bool release_slow = false;
    std::atomic<bool> slow_finished{false};

    auto fast_fail = builder.compute<void>().depends_on(root, [&](const int&) {
        {
            std::unique_lock<std::mutex> lock(gate_mutex);
            const bool started = gate_cv.wait_for(lock, kTestTimeout,
                                                  [&] { return slow_started; });
            if (!started) {
                throw std::runtime_error("slow sibling did not start");
            }
        }
        throw CustomError(1);
    });
    auto slow = builder.compute<void>().depends_on(root, [&](const int&) {
        std::unique_lock<std::mutex> lock(gate_mutex);
        slow_started = true;
        gate_cv.notify_all();
        gate_cv.wait(lock, [&] { return release_slow; });
        slow_finished.store(true, std::memory_order_release);
    });

    // Fan-out from an input can start running while start() is still marking
    // later input ports. Those inputs must already be complete before any
    // worker can observe them, or a FailFast failure cancels and double-counts
    // them, finishing the run while `slow` is still executing.
    for (int i = 0; i < 200000; ++i) {
        (void)builder.input<int>(0);
    }

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(4);
    std::atomic<bool> warmed{false};
    pool->submit([&warmed] { warmed.store(true, std::memory_order_release); });
    CHECK(wait_until([&] { return warmed.load(std::memory_order_acquire); }));
    RunOptions options;
    options.failure_policy = FailurePolicy::FailFast;

    Run run = graph.start(pool, options);
    const bool slow_running = wait_until([&] {
        std::lock_guard<std::mutex> lock(gate_mutex);
        return slow_started;
    });
    const bool done_while_running = run.done();

    {
        std::lock_guard<std::mutex> lock(gate_mutex);
        release_slow = true;
    }
    gate_cv.notify_all();
    CHECK(wait_until(
        [&] { return slow_finished.load(std::memory_order_acquire); }));
    RunReport report = run.wait();

    CHECK(slow_running);
    CHECK(!done_while_running);
    CHECK(report.nodes[fast_fail.node()].state == NodeState::Failed);
    CHECK(report.nodes[slow.node()].state == NodeState::Succeeded);
}

TEST(cancel_wakes_get_waiters_and_lets_running_finish) {
    GraphBuilder builder;

    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    bool slow_started = false;
    bool release_slow = false;

    auto root = builder.source<int>([](int& out, RunContext&) { out = 2; });

    [[maybe_unused]] auto slow = builder.compute<int>().depends_on(
        root, [&](const int& in, int& out) {
            {
                std::lock_guard<std::mutex> lock(gate_mutex);
                slow_started = true;
            }
            gate_cv.notify_all();

            std::unique_lock<std::mutex> lock(gate_mutex);
            const bool released = gate_cv.wait_for(
                lock, kTestTimeout, [&] { return release_slow; });
            if (!released) {
                throw std::runtime_error("slow node gate timed out");
            }
            out = in * 3;
        });

    auto after = builder.compute<int>().depends_on(
        slow, [](const int& in, int& out) { out = in + 1; });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);
    Run run = graph.start(pool);

    {
        std::unique_lock<std::mutex> lock(gate_mutex);
        CHECK(
            gate_cv.wait_for(lock, kTestTimeout, [&] { return slow_started; }));
    }

    std::atomic<bool> waiter_started{false};
    std::exception_ptr waiter_error;
    std::thread waiter([&] {
        waiter_started.store(true, std::memory_order_release);
        try {
            (void)run.get(after);
        } catch (...) {
            waiter_error = std::current_exception();
        }
    });

    CHECK(wait_until(
        [&] { return waiter_started.load(std::memory_order_acquire); }));
    // Give the waiter time to register in RunWaiters and park before cancel,
    // so this exercises the wakeup path rather than the already-cancelled fast
    // path in get().
    std::this_thread::sleep_for(50ms);
    const RunReport before_cancel = run.report();
    CHECK(before_cancel.nodes[after.node()].state == NodeState::Pending ||
          before_cancel.nodes[after.node()].state == NodeState::Queued);
    run.cancel();
    waiter.join();

    CHECK(waiter_error != nullptr);
    bool caught_cancelled = false;
    try {
        std::rethrow_exception(waiter_error);
    } catch (const RunCancelled& error) {
        caught_cancelled = true;
        CHECK(error.node() == after.node());
    }
    CHECK(caught_cancelled);

    {
        std::lock_guard<std::mutex> lock(gate_mutex);
        release_slow = true;
    }
    gate_cv.notify_all();

    RunReport report = run.wait();
    CHECK(report.nodes[root.node()].state == NodeState::Succeeded);
    CHECK(report.nodes[slow.node()].state == NodeState::Succeeded);
    CHECK(report.nodes[after.node()].state == NodeState::Cancelled);
    CHECK(run.get(slow) == 6);
    CHECK_THROWS_AS(run.get(after), RunCancelled);
    CHECK_THROWS_AS((void)run.share(after), RunCancelled);
}

TEST(run_destructor_cancels_and_waits_for_callbacks) {
    GraphBuilder builder;

    std::atomic<bool> started{false};
    std::atomic<bool> finished{false};
    std::atomic<bool> observed_cancel{false};
    std::atomic<int> polls{0};

    auto root = builder.source<int>([](int& out, RunContext&) { out = 1; });
    [[maybe_unused]] auto slow = builder.compute<void>().depends_on(
        root, [&](const int&, RunContext& ctx) {
            started.store(true, std::memory_order_release);
            while (!ctx.cancelled() && polls.fetch_add(1) < 2000) {
                std::this_thread::sleep_for(1ms);
            }
            observed_cancel.store(ctx.cancelled(), std::memory_order_release);
            finished.store(true, std::memory_order_release);
        });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);

    {
        Run run = graph.start(pool);
        CHECK(wait_until(
            [&] { return started.load(std::memory_order_acquire); }));
    }

    CHECK(finished.load(std::memory_order_acquire));
    // The destructor must actually request cancellation, not just wait for
    // the callback's poll limit to expire.
    CHECK(observed_cancel.load(std::memory_order_acquire));
}
