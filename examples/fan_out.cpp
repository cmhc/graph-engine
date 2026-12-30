#include "graph/graph.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>

using namespace graph;

namespace {

constexpr std::chrono::seconds kTimeout{5};

class Rendezvous {
public:
    explicit Rendezvous(int participants) : participants_(participants) {}

    void arrive_and_wait() {
        std::unique_lock<std::mutex> lock(mutex_);
        ++arrived_;
        cv_.notify_all();
        const bool all_arrived = cv_.wait_for(
            lock, kTimeout, [this] { return arrived_ >= participants_; });
        if (!all_arrived) {
            throw std::runtime_error(
                "fan-out branches did not run in parallel");
        }
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    int participants_;
    int arrived_ = 0;
};

class Signal {
public:
    void set() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            set_ = true;
        }
        cv_.notify_all();
    }

    void wait() {
        std::unique_lock<std::mutex> lock(mutex_);
        const bool observed = cv_.wait_for(lock, kTimeout,
                                           [this] { return set_; });
        if (!observed) {
            throw std::runtime_error(
                "downstream of fast branch did not run while slow branch waited");
        }
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    bool set_ = false;
};

} // namespace

int main() {
    auto fanout = std::make_shared<Rendezvous>(3);
    auto fast_downstream_ran = std::make_shared<Signal>();
    auto sink_value = std::make_shared<std::atomic<int>>(0);

    GraphBuilder builder;

    // Source node: computed by a callback without any external input.
    auto base = builder.source<int>([](int& out) { out = 10; });

    // Three downstream nodes fan out from `base`. They wait for each other at
    // the start of their callbacks, showing that all three execute in parallel.
    auto fast = builder.compute<int>().depends_on(
        base, [fanout](const int& in, int& out) {
            fanout->arrive_and_wait();
            out = in + 1;
        });

    auto slow = builder.compute<int>().depends_on(
        base, [fanout, fast_downstream_ran](const int& in, int& out) {
            fanout->arrive_and_wait();
            // `after_fast` is one level below this branch. Waiting for it
            // proves the scheduler has no layer-wide barrier.
            fast_downstream_ran->wait();
            out = in + 3;
        });

    auto third = builder.compute<int>().depends_on(
        base, [fanout](const int& in, int& out) {
            fanout->arrive_and_wait();
            out = in + 2;
        });

    auto after_fast = builder.compute<int>().depends_on(
        fast, [fast_downstream_ran](const int& in, int& out) {
            out = in * 2;
            fast_downstream_ran->set();
        });

    // Three direct dependencies in one depends_on call.
    auto join = builder.compute<int>().depends_on(
        after_fast, slow, third,
        [](const int& a, const int& b, const int& c, int& out) {
            out = a + b + c;
        });

    // Chained draft form for multiple dependencies.
    auto weighted = builder.compute<int>()
                        .depends_on(join)
                        .depends_on(fast)
                        .then([](const int& j, const int& f, int& out) {
                            out = j * 2 + f;
                        });

    // Void terminal node: no output, used purely for its side effect.
    auto sink = builder.compute<void>().depends_on(
        weighted, [sink_value](const int& in, RunContext& ctx) {
            if (ctx.cancelled()) {
                throw std::runtime_error("fan-out run was cancelled");
            }
            sink_value->store(in, std::memory_order_relaxed);
        });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(4);

    Run run = graph.run_to_completion(pool);
    RunReport report = run.wait();

    const bool values_ok = run.get(fast) == 11 && run.get(third) == 12 &&
                           run.get(slow) == 13 && run.get(after_fast) == 22 &&
                           run.get(join) == 47 && run.get(weighted) == 105 &&
                           sink_value->load(std::memory_order_relaxed) == 105;

    std::cout << "base        = " << run.get(base) << '\n';
    std::cout << "fast        = " << run.get(fast) << '\n';
    std::cout << "third       = " << run.get(third) << '\n';
    std::cout << "slow        = " << run.get(slow) << '\n';
    std::cout << "after_fast  = " << run.get(after_fast) << '\n';
    std::cout << "join        = " << run.get(join) << '\n';
    std::cout << "weighted    = " << run.get(weighted) << '\n';
    std::cout << "void sink observed = "
              << sink_value->load(std::memory_order_relaxed) << '\n';
    std::cout << "report ok: " << (report.ok() ? "true" : "false")
              << ", sink state: "
              << (report.nodes[sink.node()].state == NodeState::Succeeded
                      ? "Succeeded"
                      : "other")
              << '\n';
    const bool checks_ok = report.ok() && values_ok;
    std::cout << "fan-out branches ran in parallel: "
              << (checks_ok ? "true" : "false") << '\n';
    std::cout << "downstream of fast ran before slow finished: "
              << (checks_ok ? "true" : "false") << '\n';

    return checks_ok ? 0 : 1;
}
