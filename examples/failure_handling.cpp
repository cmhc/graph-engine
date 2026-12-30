#include "graph/graph.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>

using namespace graph;
using namespace std::chrono_literals;

namespace {

constexpr std::chrono::seconds kTimeout{5};

const char* state_name(NodeState state) {
    switch (state) {
        case NodeState::Pending:
            return "Pending";
        case NodeState::Queued:
            return "Queued";
        case NodeState::Running:
            return "Running";
        case NodeState::Succeeded:
            return "Succeeded";
        case NodeState::Failed:
            return "Failed";
        case NodeState::Skipped:
            return "Skipped";
        case NodeState::Cancelled:
            return "Cancelled";
    }
    return "Unknown";
}

bool run_continue_demo() {
    std::cout << "== FailurePolicy::Continue ==\n";

    GraphBuilder builder;
    auto root = builder.source<int>([](int& out) { out = 1; });
    auto failing = builder.compute<int>().depends_on(
        root, [](const int&, int&) {
            throw std::runtime_error("simulated node failure");
        });
    auto child = builder.compute<int>().depends_on(
        failing, [](const int& in, int& out) { out = in + 1; });
    auto sibling = builder.compute<int>().depends_on(
        root, [](const int& in, int& out) { out = in + 100; });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);

    RunOptions options;
    options.failure_policy = FailurePolicy::Continue; // default policy
    Run run = graph.start(pool, options);
    RunReport report = run.wait();

    const NodeReport& root_report = report.nodes[root.node()];
    const NodeReport& failing_report = report.nodes[failing.node()];
    const NodeReport& child_report = report.nodes[child.node()];
    const NodeReport& sibling_report = report.nodes[sibling.node()];

    std::cout << "  root:    " << state_name(root_report.state) << '\n';
    std::cout << "  failing: " << state_name(failing_report.state)
              << ", error recorded: " << (failing_report.error ? "yes" : "no")
              << '\n';
    if (failing_report.error) {
        try {
            std::rethrow_exception(failing_report.error);
        } catch (const std::exception& error) {
            std::cout << "  failing error: " << error.what() << '\n';
        }
    }
    std::cout << "  child:   " << state_name(child_report.state)
              << ", root_cause matches failing: "
              << (child_report.root_cause == failing.node() ? "true" : "false")
              << '\n';
    std::cout << "  sibling: " << state_name(sibling_report.state)
              << ", value = " << run.get(sibling) << '\n';

    bool child_threw = false;
    try {
        (void)run.get(child);
    } catch (const UpstreamFailed& error) {
        child_threw = error.root() == failing.node();
        std::cout << "  reading child threw UpstreamFailed, root matches "
                     "failing: "
                  << (child_threw ? "true" : "false") << '\n';
    } catch (...) {
        std::cout << "  reading child threw an unexpected exception\n";
    }

    return !report.ok() && root_report.state == NodeState::Succeeded &&
           failing_report.state == NodeState::Failed &&
           failing_report.error != nullptr &&
           child_report.state == NodeState::Skipped &&
           child_report.root_cause == failing.node() &&
           sibling_report.state == NodeState::Succeeded &&
           run.get(sibling) == 101 && child_threw;
}

bool run_failfast_demo() {
    std::cout << "\n== FailurePolicy::FailFast ==\n";

    std::mutex gate_mutex;
    std::condition_variable gate_cv;
    bool slow_started = false;
    bool release_slow = false;
    std::atomic<bool> downstream_ran{false};

    GraphBuilder builder;
    auto root = builder.source<int>([](int& out) { out = 1; });

    auto slow = builder.compute<int>().depends_on(root, [&](const int& in,
                                                            int& out) {
        std::unique_lock<std::mutex> lock(gate_mutex);
        slow_started = true;
        gate_cv.notify_all();
        const bool released = gate_cv.wait_for(lock, kTimeout,
                                               [&] { return release_slow; });
        if (!released) {
            throw std::runtime_error("slow branch gate timed out");
        }
        out = in + 10;
    });

    auto failing = builder.compute<void>().depends_on(root, [&](const int&) {
        std::unique_lock<std::mutex> lock(gate_mutex);
        const bool started = gate_cv.wait_for(lock, kTimeout,
                                              [&] { return slow_started; });
        lock.unlock();
        if (!started) {
            throw std::runtime_error(
                "failing node did not observe slow branch start");
        }
        throw std::runtime_error("fail-fast trigger");
    });

    auto downstream = builder.compute<void>().depends_on(
        slow, [&](const int&) { downstream_ran.store(true); });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);

    RunOptions options;
    options.failure_policy = FailurePolicy::FailFast;
    Run run = graph.start(pool, options);

    // Wait until FailFast has cancelled the not-yet-started downstream node.
    bool downstream_cancelled = false;
    const auto deadline = std::chrono::steady_clock::now() + kTimeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (run.report().nodes[downstream.node()].state ==
            NodeState::Cancelled) {
            downstream_cancelled = true;
            break;
        }
        std::this_thread::sleep_for(1ms);
    }

    {
        std::lock_guard<std::mutex> lock(gate_mutex);
        release_slow = true;
    }
    gate_cv.notify_all();

    RunReport report = run.wait();

    const NodeReport& root_report = report.nodes[root.node()];
    const NodeReport& slow_report = report.nodes[slow.node()];
    const NodeReport& failing_report = report.nodes[failing.node()];
    const NodeReport& downstream_report = report.nodes[downstream.node()];

    std::cout << "  root:       " << state_name(root_report.state) << '\n';
    std::cout << "  slow:       " << state_name(slow_report.state)
              << ", value = " << run.get(slow) << '\n';
    std::cout << "  failing:    " << state_name(failing_report.state) << '\n';
    std::cout << "  downstream: " << state_name(downstream_report.state)
              << ", ran: " << (downstream_ran.load() ? "true" : "false")
              << '\n';

    return downstream_cancelled && !report.ok() &&
           root_report.state == NodeState::Succeeded &&
           slow_report.state == NodeState::Succeeded && run.get(slow) == 11 &&
           failing_report.state == NodeState::Failed &&
           downstream_report.state == NodeState::Cancelled &&
           !downstream_ran.load();
}

bool run_cancel_demo() {
    std::cout << "\n== Cooperative cancellation (Run::cancel) ==\n";

    std::mutex started_mutex;
    std::condition_variable started_cv;
    bool started = false;
    std::atomic<bool> saw_cancelled{false};

    GraphBuilder builder;
    auto root = builder.source<int>([](int& out) { out = 2; });

    auto loop = builder.compute<int>().depends_on(
        root, [&](const int& in, int& out, RunContext& ctx) {
            {
                std::lock_guard<std::mutex> lock(started_mutex);
                started = true;
            }
            started_cv.notify_all();
            const auto deadline = std::chrono::steady_clock::now() + kTimeout;
            while (!ctx.cancelled() &&
                   std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(1ms);
            }
            saw_cancelled.store(ctx.cancelled());
            out = in * 3;
        });

    auto after = builder.compute<int>().depends_on(
        loop, [](const int& in, int& out) { out = in + 1; });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(2);
    Run run = graph.start(pool);

    {
        std::unique_lock<std::mutex> lock(started_mutex);
        const bool did_start = started_cv.wait_for(lock, kTimeout,
                                                   [&] { return started; });
        if (!did_start) {
            run.cancel();
            (void)run.wait();
            std::cout << "  worker node did not start in time\n";
            return false;
        }
    }

    run.cancel();
    RunReport report = run.wait();

    const NodeReport& root_report = report.nodes[root.node()];
    const NodeReport& loop_report = report.nodes[loop.node()];
    const NodeReport& after_report = report.nodes[after.node()];

    std::cout << "  root:       " << state_name(root_report.state) << '\n';
    std::cout << "  worker:     " << state_name(loop_report.state)
              << ", observed cancelled: "
              << (saw_cancelled.load() ? "true" : "false") << '\n';
    std::cout << "  downstream: " << state_name(after_report.state) << '\n';

    bool after_threw = false;
    try {
        (void)run.get(after);
    } catch (const RunCancelled& error) {
        after_threw = error.node() == after.node();
    } catch (...) {
    }
    std::cout << "  reading downstream threw RunCancelled: "
              << (after_threw ? "true" : "false") << '\n';

    return root_report.state == NodeState::Succeeded &&
           loop_report.state == NodeState::Succeeded && saw_cancelled.load() &&
           run.get(loop) == 6 && after_report.state == NodeState::Cancelled &&
           after_threw;
}

} // namespace

int main() {
    const bool continue_ok = run_continue_demo();
    const bool failfast_ok = run_failfast_demo();
    const bool cancel_ok = run_cancel_demo();

    const bool all_ok = continue_ok && failfast_ok && cancel_ok;
    std::cout << "\nall failure-handling scenarios passed: "
              << (all_ok ? "true" : "false") << '\n';
    return all_ok ? 0 : 1;
}
