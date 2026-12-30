#include "test_harness.hpp"

using namespace graph;
using namespace test_support;
using namespace std::chrono_literals;

TEST(graph_destroyed_before_run_and_share_outlives_run) {
    auto pool = std::make_shared<ThreadPool>(2);
    std::shared_ptr<const std::string> kept;

    {
        GraphBuilder builder;
        auto source_node = builder.source<std::string>(
            [](std::string& out, RunContext&) { out = "payload"; });
        auto upper = builder.compute<std::string>().depends_on(
            source_node, [](const std::string& in, std::string& out) {
                out = in + "-done";
            });

        Graph graph = builder.build();
        Run run = graph.start(pool);
        kept = run.share(upper);
        CHECK(run.wait().ok());
        // graph is destroyed here; the Run keeps the Plan alive.
    }

    CHECK(kept != nullptr);
    CHECK(*kept == "payload-done");
}

TEST(repeated_and_concurrent_runs_are_isolated) {
    auto counter = std::make_shared<std::atomic<int>>(0);

    GraphBuilder builder;
    auto source = builder.source<std::string>(
        [counter](std::string& out, RunContext&) {
            const int n = counter->fetch_add(1, std::memory_order_relaxed) + 1;
            out = "run-" + std::to_string(n);
        });
    auto finish = builder.compute<std::string>().depends_on(
        source,
        [](const std::string& in, std::string& out) { out = in + "!"; });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);

    std::vector<std::string> results;
    {
        Run first = graph.start(pool);
        results.push_back(*first.share(finish));
        CHECK(first.wait().ok());
    }

    Run second = graph.start(pool);
    Run third = graph.start(pool);
    results.push_back(*second.share(finish));
    results.push_back(*third.share(finish));
    CHECK(second.wait().ok());
    CHECK(third.wait().ok());

    std::sort(results.begin(), results.end());
    CHECK(results == (std::vector<std::string>{"run-1!", "run-2!", "run-3!"}));
}

TEST(concurrent_runs_with_different_external_inputs) {
    GraphBuilder builder;
    auto input = builder.input<int>();
    auto factor = builder.input<int>(1);
    auto doubled = builder.compute<int>().depends_on(
        input, [](const int& in, int& out) { out = in * 2; });
    auto scaled = builder.compute<int>()
                      .depends_on(doubled)
                      .depends_on(factor)
                      .then([](const int& d, const int& f, int& out) {
                          out = d * f;
                      });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(4);

    constexpr int kRuns = 16;
    std::vector<Run> runs;
    runs.reserve(kRuns);
    for (int i = 0; i < kRuns; ++i) {
        RunInputs inputs;
        inputs.bind(input, i);
        if (i % 2 == 0) {
            inputs.bind(factor, i + 1);
        }
        runs.push_back(graph.start(pool, std::move(inputs)));
    }

    for (int i = 0; i < kRuns; ++i) {
        const int expected_factor = (i % 2 == 0) ? (i + 1) : 1;
        CHECK(runs[static_cast<std::size_t>(i)].get(scaled) ==
              i * 2 * expected_factor);
        CHECK(runs[static_cast<std::size_t>(i)].get(input) == i);
        CHECK(runs[static_cast<std::size_t>(i)].get(factor) == expected_factor);
    }
    for (Run& run : runs) {
        CHECK(run.wait().ok());
    }
}

TEST(stress_cancel_reports_and_concurrent_readers) {
    GraphBuilder builder;
    std::atomic<int> root_calls{0};

    auto root = builder.source<int>([&root_calls](int& out, RunContext&) {
        out = root_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    });
    auto mid = builder.compute<int>().depends_on(
        root, [](const int& in, int& out, RunContext& ctx) {
            for (int i = 0; i < 20 && !ctx.cancelled(); ++i) {
                std::this_thread::yield();
            }
            out = in + 1;
        });
    auto side = builder.compute<int>().depends_on(
        root, [](const int& in, int& out, RunContext& ctx) {
            for (int i = 0; i < 20 && !ctx.cancelled(); ++i) {
                std::this_thread::yield();
            }
            out = in + 2;
        });
    [[maybe_unused]] auto leaf1 = builder.compute<void>().depends_on(
        mid, [](const int&, RunContext& ctx) {
            for (int i = 0; i < 20 && !ctx.cancelled(); ++i) {
                std::this_thread::yield();
            }
        });
    [[maybe_unused]] auto leaf2 = builder.compute<void>().depends_on(
        side, [](const int&, RunContext& ctx) {
            for (int i = 0; i < 20 && !ctx.cancelled(); ++i) {
                std::this_thread::yield();
            }
        });
    [[maybe_unused]] auto join = builder.compute<int>().depends_on(
        mid, side, [](const int& a, const int& b, int& out) { out = a + b; });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(4);

    for (int i = 0; i < 100; ++i) {
        RunOptions options;
        options.failure_policy = (i % 2 == 0) ? FailurePolicy::Continue
                                              : FailurePolicy::FailFast;
        options.collect_timing = (i % 5 == 0);

        Run run = graph.start(pool, options);

        std::thread canceller([&run, i] {
            if (i % 3 == 0) {
                std::this_thread::yield();
                run.cancel();
            }
        });
        std::atomic<bool> unexpected_error{false};
        std::thread reader([&run, mid, side, &unexpected_error] {
            auto record_exception = [&unexpected_error](std::exception_ptr ep) {
                try {
                    std::rethrow_exception(ep);
                } catch (const RunCancelled&) {
                    // Expected when cancel wins the race.
                } catch (...) {
                    unexpected_error.store(true, std::memory_order_release);
                }
            };
            try {
                const int value = run.get(mid);
                if (value < 2 || value > 101) {
                    unexpected_error.store(true, std::memory_order_release);
                }
            } catch (...) {
                record_exception(std::current_exception());
            }
            try {
                const std::shared_ptr<const int> value = run.share(side);
                if (!value || *value < 3 || *value > 102) {
                    unexpected_error.store(true, std::memory_order_release);
                }
            } catch (...) {
                record_exception(std::current_exception());
            }
        });

        (void)run.report();
        canceller.join();
        reader.join();

        CHECK(!unexpected_error.load(std::memory_order_acquire));
        RunReport report = run.wait();
        CHECK(report.nodes.size() == 6);
        for (const NodeReport& node : report.nodes) {
            // No callback fails in this test, so Failed/Skipped would indicate
            // an engine bug that the old catch-all assertions would hide.
            CHECK(node.state == NodeState::Succeeded ||
                  node.state == NodeState::Cancelled);
        }
        CHECK(run.done());
    }
}

TEST(stress_multi_input_diamond_with_external_inputs) {
    GraphBuilder builder;
    auto input = builder.input<int>();
    auto left = builder.compute<int>().depends_on(
        input, [](const int& in, int& out) { out = in + 1; });
    auto right = builder.compute<int>().depends_on(
        input, [](const int& in, int& out) { out = in * 3; });
    [[maybe_unused]] auto join = builder.compute<int>().depends_on(
        left, right, [](const int& a, const int& b, int& out) { out = b - a; });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(4);

    for (int round = 0; round < 50; ++round) {
        RunInputs inputs;
        inputs.bind(input, round);
        Run run = graph.start(pool, std::move(inputs));
        RunReport report = run.wait();
        CHECK(report.ok());
        CHECK(run.get(join) == round * 3 - (round + 1));
    }
}

TEST(temporary_pool_and_queued_jobs_lifetime) {
    GraphBuilder builder;
    auto root = builder.source<int>([](int& out, RunContext&) { out = 1; });
    std::atomic<int> started{0};
    std::atomic<int> finished{0};
    std::atomic<int> observed_cancel{0};

    constexpr int kNodes = 8;
    for (int i = 0; i < kNodes; ++i) {
        auto node = builder.compute<void>().depends_on(
            root, [&](const int&, RunContext& ctx) {
                started.fetch_add(1, std::memory_order_relaxed);
                for (int poll = 0; poll < 500 && !ctx.cancelled(); ++poll) {
                    std::this_thread::sleep_for(1ms);
                }
                if (ctx.cancelled()) {
                    observed_cancel.fetch_add(1, std::memory_order_relaxed);
                }
                finished.fetch_add(1, std::memory_order_relaxed);
            });
        (void)node;
    }

    Graph graph = builder.build();
    std::weak_ptr<ThreadPool> weak_pool;
    {
        // The only owner of the pool is the Run/RunState. Queued jobs hold
        // only weak references to RunState; the last active callback may still
        // release the pool on a worker thread and must not self-join.
        auto pool = std::make_shared<ThreadPool>(2);
        weak_pool = pool;
        Run run = graph.start(pool);
        pool.reset();
        CHECK(!weak_pool.expired());

        CHECK(wait_until(
            [&] { return started.load(std::memory_order_relaxed) >= 2; }));
    }

    // Once the active callbacks observe cancellation, the pool must be
    // released and every callback that started must have finished.
    CHECK(wait_until([&] { return weak_pool.expired(); }));
    CHECK(finished.load(std::memory_order_relaxed) ==
          started.load(std::memory_order_relaxed));
    // Every started callback must actually have observed cancellation rather
    // than exiting only because its poll limit expired.
    CHECK(observed_cancel.load(std::memory_order_relaxed) ==
          started.load(std::memory_order_relaxed));
}

TEST(destroyed_run_releases_plan_while_jobs_are_queued) {
    // Gate variables are declared before `pool` so they outlive the pool's
    // destructor, which waits for the blocker job to finish reading them.
    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    bool blocker_started = false;
    bool release_blocker = false;

    auto sentinel = std::make_shared<int>(0);
    std::weak_ptr<int> weak_sentinel = sentinel;
    auto pool = std::make_shared<ThreadPool>(1);

    // Occupy the only worker so all node jobs stay queued in the pool.
    pool->submit([&] {
        std::unique_lock<std::mutex> lock(gate_mutex);
        blocker_started = true;
        gate_cv.notify_all();
        gate_cv.wait(lock, [&] { return release_blocker; });
    });
    {
        std::unique_lock<std::mutex> lock(gate_mutex);
        CHECK(gate_cv.wait_for(lock, kTestTimeout,
                               [&] { return blocker_started; }));
    }

    std::unique_ptr<Graph> graph;
    {
        GraphBuilder builder;
        auto root = builder.source<int>(
            [sentinel](int& out) { out = *sentinel; });
        [[maybe_unused]] auto child = builder.compute<int>().depends_on(
            root, [sentinel](const int& in, int& out) { out = in + 1; });
        graph = std::make_unique<Graph>(builder.build());
    }
    sentinel.reset();
    CHECK(!weak_sentinel.expired());

    Run scheduled = graph->start(pool);
    graph.reset(); // RunState is now the only owner of the Plan.
    CHECK(!weak_sentinel.expired());

    {
        Run scoped = std::move(scheduled);
        CHECK(!scoped.done());
    } // ~Run cancels queued nodes; RunState/Plan must be released promptly.

    CHECK(weak_sentinel.expired());

    {
        std::lock_guard<std::mutex> lock(gate_mutex);
        release_blocker = true;
    }
    gate_cv.notify_all();
}

TEST(snapshot_report_shows_running_node_elapsed) {
    GraphBuilder builder;
    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    bool started = false;
    bool release = false;

    auto node = builder.source<int>([&](int& out, RunContext&) {
        {
            std::lock_guard<std::mutex> lock(gate_mutex);
            started = true;
        }
        gate_cv.notify_all();
        std::unique_lock<std::mutex> lock(gate_mutex);
        const bool released = gate_cv.wait_for(lock, kTestTimeout,
                                               [&] { return release; });
        if (!released) {
            throw std::runtime_error("gate timed out");
        }
        out = 7;
    });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(1);
    RunOptions options;
    options.collect_timing = true;
    Run run = graph.start(pool, options);

    {
        std::unique_lock<std::mutex> lock(gate_mutex);
        CHECK(gate_cv.wait_for(lock, kTestTimeout, [&] { return started; }));
    }
    const bool observed = wait_until([&] {
        RunReport snapshot = run.report();
        const NodeReport& entry = snapshot.nodes[node.node()];
        return entry.state == NodeState::Running &&
               entry.node_elapsed > std::chrono::nanoseconds::zero();
    });

    {
        std::lock_guard<std::mutex> lock(gate_mutex);
        release = true;
    }
    gate_cv.notify_all();
    CHECK(run.wait().ok());
    CHECK(observed);
    CHECK(run.get(node) == 7);
}

TEST(moved_from_run_is_empty_handle) {
    GraphBuilder builder;
    auto node = builder.source<int>([](int& out) { out = 3; });
    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(1);

    Run original = graph.start(pool);
    CHECK(original.wait().ok());
    Run moved = std::move(original);

    CHECK(!original.done());
    CHECK_THROWS_AS((void)original.wait(), std::logic_error);
    CHECK_THROWS_AS((void)original.report(), std::logic_error);
    CHECK_THROWS_AS((void)original.get(node), std::logic_error);
    CHECK_THROWS_AS((void)original.share(node), std::logic_error);
    original.cancel(); // no-op on an empty handle
    CHECK(moved.done());
    CHECK(moved.get(node) == 3);
}

TEST(run_move_assignment_cancels_and_waits_for_old_run) {
    GraphBuilder slow_builder;
    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    bool started = false;
    bool release = false;
    std::atomic<bool> observed_cancel{false};
    std::atomic<bool> finished{false};

    auto slow = slow_builder.source<int>([&](int& out, RunContext& ctx) {
        {
            std::lock_guard<std::mutex> lock(gate_mutex);
            started = true;
        }
        gate_cv.notify_all();
        std::unique_lock<std::mutex> lock(gate_mutex);
        const bool released = gate_cv.wait_for(lock, kTestTimeout,
                                               [&] { return release; });
        if (!released) {
            throw std::runtime_error("gate timed out");
        }
        observed_cancel.store(ctx.cancelled(), std::memory_order_release);
        finished.store(true, std::memory_order_release);
        out = 1;
    });
    Graph slow_graph = slow_builder.build();

    GraphBuilder fast_builder;
    auto fast = fast_builder.source<int>([](int& out) { out = 7; });
    Graph fast_graph = fast_builder.build();

    auto pool = std::make_shared<ThreadPool>(2);
    Run target = slow_graph.start(pool);
    while (true) {
        std::lock_guard<std::mutex> lock(gate_mutex);
        if (started) {
            break;
        }
        std::this_thread::yield();
    }

    Run replacement = fast_graph.run_to_completion(pool);
    CHECK(replacement.done());

    std::atomic<bool> assign_started{false};
    std::atomic<bool> assign_done{false};
    std::thread assigner([&] {
        assign_started.store(true, std::memory_order_release);
        target = std::move(replacement);
        assign_done.store(true, std::memory_order_release);
    });
    CHECK(wait_until(
        [&] { return assign_started.load(std::memory_order_acquire); }));
    std::this_thread::sleep_for(50ms);
    // The old callback is still blocked, so move assignment must still be
    // waiting for it after requesting cancellation.
    CHECK(!assign_done.load(std::memory_order_acquire));
    {
        std::lock_guard<std::mutex> lock(gate_mutex);
        release = true;
    }
    gate_cv.notify_all();
    assigner.join();

    CHECK(assign_done.load(std::memory_order_acquire));
    CHECK(finished.load(std::memory_order_acquire));
    CHECK(observed_cancel.load(std::memory_order_acquire));
    CHECK(target.done());
    CHECK(target.get(fast) == 7);
    CHECK(!replacement.done());
    (void)slow;
}

TEST(concurrent_get_waiters_all_wake_when_node_completes) {
    GraphBuilder builder;
    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    bool started = false;
    bool release = false;
    auto node = builder.source<int>([&](int& out) {
        {
            std::lock_guard<std::mutex> lock(gate_mutex);
            started = true;
        }
        gate_cv.notify_all();
        std::unique_lock<std::mutex> lock(gate_mutex);
        const bool released = gate_cv.wait_for(lock, kTestTimeout,
                                               [&] { return release; });
        if (!released) {
            throw std::runtime_error("gate timed out");
        }
        out = 42;
    });
    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);
    Run run = graph.start(pool);
    while (true) {
        std::lock_guard<std::mutex> lock(gate_mutex);
        if (started) {
            break;
        }
        std::this_thread::yield();
    }

    constexpr int kWaiters = 4;
    std::array<int, kWaiters> values{};
    std::atomic<int> ready{0};
    std::vector<std::thread> waiters;
    for (int i = 0; i < kWaiters; ++i) {
        waiters.emplace_back([&, i] {
            ready.fetch_add(1, std::memory_order_release);
            values[static_cast<std::size_t>(i)] = run.get(node);
        });
    }
    CHECK(wait_until(
        [&] { return ready.load(std::memory_order_acquire) == kWaiters; }));
    // Give the waiters time to register on the condition variable before the
    // node completes so the notify_all wakeup path is usually exercised.
    std::this_thread::sleep_for(30ms);
    {
        std::lock_guard<std::mutex> lock(gate_mutex);
        release = true;
    }
    gate_cv.notify_all();
    for (std::thread& waiter : waiters) {
        waiter.join();
    }
    for (int value : values) {
        CHECK(value == 42);
    }
    CHECK(run.wait().ok());
}

TEST(timing_report_is_populated_when_requested) {
    GraphBuilder builder;
    auto root = builder.input<int>(1);
    auto node = builder.compute<int>().depends_on(
        root, [](const int& in, int& out) {
            std::this_thread::sleep_for(5ms);
            out = in + 1;
        });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);
    RunOptions options;
    options.collect_timing = true;
    Run run = graph.run_to_completion(pool, options);
    RunReport report = run.wait();
    CHECK(report.ok());
    CHECK(report.total_elapsed >= 5ms);
    CHECK(report.nodes[node.node()].node_elapsed >= 5ms);
    CHECK(report.nodes[root.node()].node_elapsed ==
          std::chrono::nanoseconds::zero());
}

TEST(cancelling_one_run_does_not_affect_concurrent_run_on_shared_pool) {
    GraphBuilder slow_builder;
    auto slow_root = slow_builder.source<int>([](int& out) { out = 1; });
    auto slow_child = slow_builder.compute<int>().depends_on(
        slow_root, [](const int& in, int& out, RunContext& ctx) {
            while (!ctx.cancelled()) {
                std::this_thread::yield();
            }
            out = in + 1;
        });
    Graph slow_graph = slow_builder.build();

    GraphBuilder fast_builder;
    auto fast_root = fast_builder.source<int>([](int& out) { out = 10; });
    auto fast_child = fast_builder.compute<int>().depends_on(
        fast_root, [](const int& in, int& out) { out = in + 1; });
    Graph fast_graph = fast_builder.build();

    auto pool = std::make_shared<ThreadPool>(4);
    Run slow_run = slow_graph.start(pool);
    Run fast_run = fast_graph.start(pool);
    slow_run.cancel();

    RunReport fast_report = fast_run.wait();
    CHECK(fast_report.ok());
    CHECK(fast_run.get(fast_child) == 11);

    RunReport slow_report = slow_run.wait();
    for (const NodeReport& node : slow_report.nodes) {
        CHECK(node.state == NodeState::Succeeded ||
              node.state == NodeState::Cancelled);
    }
    (void)slow_child;
}
