#include "test_harness.hpp"

using namespace graph;
using namespace test_support;
using namespace std::chrono_literals;

TEST(independent_source_nodes_run_in_parallel) {
    GraphBuilder builder;

    std::mutex mutex;
    std::condition_variable cv;
    int started = 0;

    auto rendezvous = [&](int& out, RunContext&) {
        std::unique_lock<std::mutex> lock(mutex);
        ++started;
        cv.notify_all();
        const bool met = cv.wait_for(lock, kTestTimeout,
                                     [&] { return started >= 2; });
        if (!met) {
            throw std::runtime_error(
                "independent nodes did not run in parallel");
        }
        out = started;
    };

    auto left = builder.source<int>(rendezvous);
    auto right = builder.source<int>(rendezvous);

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);

    Run run = graph.run_to_completion(pool);
    RunReport report = run.wait();
    CHECK(report.ok());
    CHECK(run.get(left) == 2);
    CHECK(run.get(right) == 2);
}

TEST(no_layer_barrier) {
    GraphBuilder builder;

    std::mutex mutex;
    std::condition_variable cv;
    bool fast_done = false;

    auto root = builder.source<int>([](int& out, RunContext&) { out = 1; });

    auto fast1 = builder.compute<int>().depends_on(
        root, [](const int& in, int& out) { out = in + 1; });

    [[maybe_unused]] auto fast2 = builder.compute<void>().depends_on(
        fast1, [&](const int& in) {
            CHECK(in == 2);
            {
                std::lock_guard<std::mutex> lock(mutex);
                fast_done = true;
            }
            cv.notify_all();
        });

    [[maybe_unused]] auto slow = builder.compute<void>().depends_on(
        root, [&](const int&) {
            std::unique_lock<std::mutex> lock(mutex);
            const bool ok = cv.wait_for(lock, kTestTimeout,
                                        [&] { return fast_done; });
            if (!ok) {
                throw std::runtime_error(
                    "scheduler appears to wait for a whole layer");
            }
        });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);

    Run run = graph.run_to_completion(pool);
    CHECK(run.wait().ok());
}

TEST(single_worker_chain_and_fanout) {
    GraphBuilder builder;
    std::atomic<int> root_runs{0};

    auto root = builder.source<int>([&root_runs](int& out, RunContext&) {
        root_runs.fetch_add(1, std::memory_order_relaxed);
        out = 5;
    });
    auto a = builder.compute<int>().depends_on(
        root, [](const int& in, int& out) { out = in + 1; });
    auto b = builder.compute<int>().depends_on(
        root, [](const int& in, int& out) { out = in + 2; });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(1);

    Run run = graph.run_to_completion(pool);
    CHECK(run.wait().ok());
    CHECK(root_runs.load() == 1);
    CHECK(run.get(a) == 6);
    CHECK(run.get(b) == 7);
}

TEST(long_single_dependency_chain_uses_bounded_stack) {
    constexpr int kNodes = 10000;
    GraphBuilder builder;
    auto root = builder.source<int>([](int& out) { out = 0; });
    ComputeHandle<int> current = builder.compute<int>().depends_on(
        root, [](const int& in, int& out) { out = in + 1; });
    for (int i = 1; i < kNodes; ++i) {
        current = builder.compute<int>().depends_on(
            current, [](const int& in, int& out) { out = in + 1; });
    }
    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(1);
    Run run = graph.run_to_completion(pool);
    CHECK(run.wait().ok());
    CHECK(run.get(current) == kNodes);
}

TEST(multi_input_waits_for_all_upstreams) {
    GraphBuilder builder;

    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    bool slow_started = false;
    bool release_slow = false;

    std::mutex join_mutex;
    std::condition_variable join_cv;
    std::atomic<bool> fast_done{false};
    std::atomic<bool> slow_done{false};
    bool join_ran = false;

    auto fast = builder.source<int>([&](int& out, RunContext&) {
        fast_done.store(true, std::memory_order_release);
        out = 1;
    });

    auto slow = builder.source<int>([&](int& out, RunContext&) {
        std::unique_lock<std::mutex> lock(gate_mutex);
        slow_started = true;
        gate_cv.notify_all();
        const bool released = gate_cv.wait_for(lock, kTestTimeout,
                                               [&] { return release_slow; });
        if (!released) {
            throw std::runtime_error("slow source gate timed out");
        }
        slow_done.store(true, std::memory_order_release);
        out = 2;
    });

    [[maybe_unused]] auto
        join = builder.compute<int>().depends_on(fast).depends_on(slow).then(
            [&](const int& a, const int& b, int& out) {
                {
                    std::lock_guard<std::mutex> lock(join_mutex);
                    join_ran = true;
                }
                join_cv.notify_all();
                if (!slow_done.load(std::memory_order_acquire)) {
                    throw std::runtime_error(
                        "join ran before all upstreams finished");
                }
                out = a + b;
            });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);
    Run run = graph.start(pool);

    {
        std::unique_lock<std::mutex> lock(gate_mutex);
        CHECK(
            gate_cv.wait_for(lock, kTestTimeout, [&] { return slow_started; }));
    }

    // Wait until the fast upstream finishes. Then watch for an early join
    // while the slow upstream is still blocked; this is a heuristic negative
    // window (a buggy scheduler would run the join and notify immediately).
    CHECK(
        wait_until([&] { return fast_done.load(std::memory_order_acquire); }));
    {
        std::unique_lock<std::mutex> lock(join_mutex);
        const bool ran_early = join_cv.wait_for(lock, 30ms,
                                                [&] { return join_ran; });
        CHECK(!ran_early);
        CHECK(!join_ran);
    }

    {
        std::lock_guard<std::mutex> lock(gate_mutex);
        release_slow = true;
    }
    gate_cv.notify_all();

    RunReport report = run.wait();
    CHECK(report.ok());
    {
        std::lock_guard<std::mutex> lock(join_mutex);
        CHECK(join_ran);
    }
    CHECK(run.get(join) == 3);
}

TEST(multi_input_order_and_overloads) {
    GraphBuilder builder;
    auto a = builder.input<int>();
    auto b = builder.source<double>([](double& out) { out = 3.5; });
    auto c = builder.compute<int>().depends_on(
        a, [](const int& in, int& out) { out = in * 2; });

    auto chained = builder.compute<std::string>()
                       .depends_on(a)
                       .depends_on(b)
                       .depends_on(c)
                       .then([](const int& va, const double& vb, const int& vc,
                                std::string& out) {
                           out = std::to_string(va) + ":" + std::to_string(vb) +
                                 ":" + std::to_string(vc);
                       });

    auto immediate = builder.compute<std::string>().depends_on(
        a, b, c,
        [](const int& va, const double& vb, const int& vc, std::string& out) {
            out = std::to_string(va) + "/" + std::to_string(vb) + "/" +
                  std::to_string(vc);
        });

    auto two = builder.compute<double>().depends_on(
        a, b, [](const int& va, const double& vb, double& out) {
            out = static_cast<double>(va) * vb;
        });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(4);
    RunInputs inputs;
    inputs.bind(a, 2);
    Run run = graph.run_to_completion(pool, std::move(inputs));

    CHECK(run.wait().ok());
    CHECK(run.get(chained) == "2:3.500000:4");
    CHECK(run.get(immediate) == "2/3.500000/4");
    CHECK(run.get(two) == 7.0);
}

TEST(diamond_dependency_runs_join_once) {
    GraphBuilder builder;
    std::atomic<int> join_calls{0};

    auto root = builder.input<int>();
    auto left = builder.compute<int>().depends_on(
        root, [](const int& in, int& out) { out = in + 1; });
    auto right = builder.compute<int>().depends_on(
        root, [](const int& in, int& out) { out = in * 2; });
    [[maybe_unused]] auto join = builder.compute<int>().depends_on(
        left, right, [&join_calls](const int& l, const int& r, int& out) {
            join_calls.fetch_add(1, std::memory_order_relaxed);
            out = l + r;
        });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(4);
    RunInputs inputs;
    inputs.bind(root, 3);
    Run run = graph.run_to_completion(pool, std::move(inputs));

    RunReport report = run.wait();
    CHECK(report.ok());
    CHECK(join_calls.load() == 1);
    CHECK(run.get(join) == 10);
}

TEST(wide_fanout_exercises_batched_submission) {
    GraphBuilder builder;
    auto root = builder.source<int>([](int& out) { out = 1; });
    std::vector<ComputeHandle<int>> leaves;
    leaves.reserve(300);
    for (int i = 0; i < 300; ++i) {
        leaves.push_back(builder.compute<int>().depends_on(
            root, [i](const int& in, int& out) { out = in + i; }));
    }

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(4);
    Run run = graph.run_to_completion(pool);
    RunReport report = run.wait();
    CHECK(report.ok());
    for (int i = 0; i < 300; ++i) {
        CHECK(run.get(leaves[static_cast<std::size_t>(i)]) == 1 + i);
    }
}

TEST(thread_pool_reports_and_survives_throwing_job) {
    std::atomic<bool> reported{false};
    std::atomic<bool> ran{false};

    ThreadPool pool(1, [&reported](std::exception_ptr error) {
        try {
            std::rethrow_exception(error);
        } catch (const std::runtime_error& error) {
            if (std::string(error.what()) == "job failure") {
                reported.store(true, std::memory_order_release);
            }
        }
    });

    pool.submit([] { throw std::runtime_error("job failure"); });
    pool.submit([&ran] { ran.store(true, std::memory_order_release); });

    CHECK(wait_until([&] {
        return ran.load(std::memory_order_acquire) &&
               reported.load(std::memory_order_acquire);
    }));
}

TEST(thread_pool_submit_accepts_move_only_and_large_callables) {
    ThreadPool pool(2);

    CHECK_THROWS_AS(pool.submit(std::function<void()>{}),
                    std::invalid_argument);

    std::atomic<int> value{0};
    // Move-only closure, stored inline by Job.
    pool.submit([slot = std::make_unique<int>(0), &value]() mutable {
        *slot = 7;
        value.store(*slot, std::memory_order_release);
    });
    CHECK(
        wait_until([&] { return value.load(std::memory_order_acquire) == 7; }));

    // Large capture exceeds the inline buffer and takes the heap path.
    pool.submit([payload = std::array<int, 32>{}, &value]() mutable {
        payload[31] = 9;
        value.store(payload[31], std::memory_order_release);
    });
    CHECK(
        wait_until([&] { return value.load(std::memory_order_acquire) == 9; }));

    std::atomic<bool> via_function{false};
    pool.submit(std::function<void()>{[&via_function] {
        via_function.store(true, std::memory_order_release);
    }});
    CHECK(wait_until(
        [&] { return via_function.load(std::memory_order_acquire); }));
}

TEST(thread_pool_worker_job_can_submit_and_wait_for_child) {
    ThreadPool pool(2);
    std::mutex mutex;
    std::condition_variable child_cv;
    bool child_done = false;
    std::atomic<bool> parent_finished{false};
    std::atomic<bool> child_ran{false};
    std::atomic<bool> parent_observed_child{false};

    pool.submit([&] {
        // Let the other worker park so this exercises the sleeping-worker path.
        std::this_thread::sleep_for(50ms);
        pool.submit([&] {
            {
                std::lock_guard<std::mutex> lock(mutex);
                child_done = true;
                child_ran.store(true, std::memory_order_release);
            }
            child_cv.notify_all();
        });
        std::unique_lock<std::mutex> lock(mutex);
        const bool observed = child_cv.wait_for(lock, kTestTimeout,
                                                [&] { return child_done; });
        parent_observed_child.store(observed, std::memory_order_release);
        parent_finished.store(true, std::memory_order_release);
    });

    CHECK(wait_until(
        [&] { return parent_finished.load(std::memory_order_acquire); }));
    CHECK(parent_observed_child.load(std::memory_order_acquire));
    CHECK(child_ran.load(std::memory_order_acquire));
}

TEST(thread_pool_rejects_empty_std_function_lvalue) {
    ThreadPool pool(1);
    std::function<void()> empty;
    CHECK_THROWS_AS(pool.submit(empty), std::invalid_argument);

    // Explicit template arguments must not bypass the empty-callable check.
    CHECK_THROWS_AS(pool.submit<std::function<void()>>(std::function<void()>{}),
                    std::invalid_argument);

    std::atomic<bool> ran{false};
    pool.submit<std::function<void()>>(std::function<void()>{
        [&ran] { ran.store(true, std::memory_order_release); }});
    CHECK(wait_until([&] { return ran.load(std::memory_order_acquire); }));
}

TEST(thread_pool_destroys_from_worker_and_discards_queued_jobs) {
    struct SharedState {
        std::mutex mutex;
        std::condition_variable cv;
        bool release = false;
        std::atomic<bool> job_returning{false};
    };

    // All state touched by the worker lives on the heap so the worker cannot
    // outlive a test stack frame after the pool object is destroyed.
    auto state = std::make_shared<SharedState>();
    std::weak_ptr<ThreadPool> weak_pool;
    auto queued_ran = std::make_shared<std::atomic<bool>>(false);

    auto pool = std::make_shared<ThreadPool>(1);
    weak_pool = pool;
    pool->submit([owner = pool, state]() mutable {
        std::unique_lock<std::mutex> lock(state->mutex);
        state->cv.wait(lock, [&] { return state->release; });
        lock.unlock();
        owner.reset(); // destroys the pool on its own worker thread
        // The destructor has returned by now even though this job is still
        // unwinding; signal the test after the destructive call completes.
        state->job_returning.store(true, std::memory_order_release);
    });
    pool->submit(
        [queued_ran] { queued_ran->store(true, std::memory_order_release); });
    pool.reset();

    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->release = true;
    }
    state->cv.notify_all();

    CHECK(wait_until([&] { return weak_pool.expired(); }));
    CHECK(wait_until(
        [&] { return state->job_returning.load(std::memory_order_acquire); }));
    CHECK(!queued_ran->load(std::memory_order_acquire));
}

TEST(thread_pool_exception_handler_throw_is_ignored) {
    std::atomic<int> handled{0};
    ThreadPool pool(1, [&handled](std::exception_ptr) {
        handled.fetch_add(1, std::memory_order_relaxed);
        throw std::runtime_error("handler failure");
    });

    pool.submit([] { throw std::runtime_error("job failure"); });
    std::atomic<bool> next_ran{false};
    pool.submit(
        [&next_ran] { next_ran.store(true, std::memory_order_release); });

    CHECK(wait_until(
        [&next_ran] { return next_ran.load(std::memory_order_acquire); }));
    CHECK(handled.load(std::memory_order_relaxed) == 1);
}

TEST(thread_pool_worker_submitted_jobs_are_processed_by_stealing_workers) {
    constexpr int kChildren = 200;
    for (int round = 0; round < 5; ++round) {
        ThreadPool pool(3);
        std::mutex mutex;
        std::condition_variable cv;
        int ran = 0;
        bool parent_started = false;
        std::atomic<bool> parent_timed_out{false};

        pool.submit([&] {
            {
                std::lock_guard<std::mutex> lock(mutex);
                parent_started = true;
            }
            cv.notify_all();
            // Submit children to this worker's local queue, then block inside
            // the parent job. Only the other workers can steal and finish them.
            for (int i = 0; i < kChildren; ++i) {
                pool.submit([&] {
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        ++ran;
                    }
                    cv.notify_all();
                });
            }
            std::unique_lock<std::mutex> lock(mutex);
            if (!cv.wait_for(lock, kTestTimeout,
                             [&] { return ran == kChildren; })) {
                parent_timed_out.store(true, std::memory_order_release);
            }
        });

        CHECK(wait_until([&] {
            std::lock_guard<std::mutex> lock(mutex);
            return parent_started;
        }));
        CHECK(wait_until([&] {
            std::lock_guard<std::mutex> lock(mutex);
            return ran == kChildren;
        }));
        CHECK(!parent_timed_out.load(std::memory_order_acquire));
    }
}

TEST(thread_pool_destructor_waits_for_all_workers_and_discards_queue) {
    constexpr int kWorkers = 4;
    constexpr int kQueued = 64;
    auto pool = std::make_unique<ThreadPool>(kWorkers);
    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    int started = 0;
    bool release = false;
    std::atomic<int> running_finished{0};
    std::atomic<int> queued_ran{0};

    for (int i = 0; i < kWorkers; ++i) {
        pool->submit([&] {
            {
                std::lock_guard<std::mutex> lock(gate_mutex);
                ++started;
            }
            gate_cv.notify_all();
            std::unique_lock<std::mutex> lock(gate_mutex);
            gate_cv.wait(lock, [&] { return release; });
            running_finished.fetch_add(1, std::memory_order_release);
        });
    }
    {
        std::unique_lock<std::mutex> lock(gate_mutex);
        CHECK(gate_cv.wait_for(lock, kTestTimeout,
                               [&] { return started == kWorkers; }));
    }
    for (int i = 0; i < kQueued; ++i) {
        pool->submit([&queued_ran] {
            queued_ran.fetch_add(1, std::memory_order_relaxed);
        });
    }

    std::atomic<bool> destroyer_done{false};
    std::thread destroyer([&] {
        pool.reset();
        destroyer_done.store(true, std::memory_order_release);
    });
    CHECK(!wait_until(
        [&] { return destroyer_done.load(std::memory_order_acquire); },
        std::chrono::milliseconds(50)));
    {
        std::lock_guard<std::mutex> lock(gate_mutex);
        release = true;
    }
    gate_cv.notify_all();
    destroyer.join();
    CHECK(destroyer_done.load(std::memory_order_acquire));
    CHECK(running_finished.load(std::memory_order_acquire) == kWorkers);
    CHECK(queued_ran.load(std::memory_order_relaxed) == 0);
}

TEST(thread_pool_concurrent_submit_does_not_lose_wakeups) {
    ThreadPool pool(2);
    for (int round = 0; round < 300; ++round) {
        std::mutex mutex;
        std::condition_variable cv;
        bool second_ran = false;
        bool timed_out = false;
        int finished = 0;

        // Submit the waiter and the job it depends on from two threads at
        // nearly the same time, while one worker is parked and the other may
        // be spinning. The waiter must never be left asleep behind the
        // spinner while its dependency sits queued.
        std::thread second_submitter([&] {
            pool.submit([&] {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    second_ran = true;
                }
                cv.notify_all();
                {
                    std::lock_guard<std::mutex> guard(mutex);
                    ++finished;
                }
                cv.notify_all();
            });
        });
        pool.submit([&] {
            std::unique_lock<std::mutex> lock(mutex);
            if (!cv.wait_for(lock, std::chrono::milliseconds(200),
                             [&] { return second_ran; })) {
                timed_out = true;
            }
            ++finished;
            cv.notify_all();
        });
        second_submitter.join();
        CHECK(wait_until([&] {
            std::lock_guard<std::mutex> lock(mutex);
            return finished == 2;
        }));
        CHECK(!timed_out);
    }
}

TEST(thread_pool_destructor_waits_for_running_job) {
    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    bool started = false;
    bool release = false;
    std::atomic<bool> finished{false};
    std::atomic<bool> destroyer_done{false};

    auto pool = std::make_unique<ThreadPool>(1);
    pool->submit([&] {
        {
            std::lock_guard<std::mutex> lock(gate_mutex);
            started = true;
        }
        gate_cv.notify_all();
        std::unique_lock<std::mutex> lock(gate_mutex);
        gate_cv.wait(lock, [&] { return release; });
        finished.store(true, std::memory_order_release);
    });

    {
        std::unique_lock<std::mutex> lock(gate_mutex);
        CHECK(gate_cv.wait_for(lock, kTestTimeout, [&] { return started; }));
    }

    std::thread destroyer([&] {
        pool.reset();
        destroyer_done.store(true, std::memory_order_release);
    });
    std::this_thread::sleep_for(20ms);
    CHECK(!destroyer_done.load(std::memory_order_acquire));

    {
        std::lock_guard<std::mutex> lock(gate_mutex);
        release = true;
    }
    gate_cv.notify_all();
    destroyer.join();
    CHECK(finished.load(std::memory_order_acquire));
    CHECK(destroyer_done.load(std::memory_order_acquire));
}
