// Minimal runtime benchmark for graph-engine.
//
// Measures whole-run latency (start + completion) for a few graph shapes that
// exercise the scheduler fast paths:
//   empty        - run lifecycle / allocation floor with no nodes
//   chain_4      - small chain, inline slot/output tables, direct continuation
//   chain_64     - long chain, direct continuation dominates
//   chain_256    - very long chain, O(1) stack trampoline
//   join_8       - 8 independent sources feeding one compute node
//   fanout_64    - one source fanning out to 64 terminal leaves
//   fanout_512   - one source fanning out to 512 terminal leaves
//
// Usage: graph_bench [--workers N]
// Every scenario is verified once before timing; a failed check exits non-zero.

#include "graph/graph.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace graph;
using Clock = std::chrono::steady_clock;

namespace {

// A prepared graph plus the operations the benchmark loop needs. `start`
// performs one complete run; `check` reads back the result of that run and
// returns true when it is correct.
struct Scenario {
    std::string name;
    std::size_t nodes = 0;
    std::size_t runs = 0;
    std::function<Run(const std::shared_ptr<ThreadPool>&)> start;
    std::function<bool(const Run&)> check;
    std::function<bool(const RunReport&)> report_ok;
};

Scenario make_empty(std::size_t runs) {
    GraphBuilder builder;
    Graph graph = builder.build();
    Scenario s;
    s.name = "empty";
    s.nodes = 0;
    s.runs = runs;
    s.start = [graph](const std::shared_ptr<ThreadPool>& pool) {
        return graph.run_to_completion(pool);
    };
    s.check = [](const Run&) { return true; };
    s.report_ok = [](const RunReport& report) { return report.ok(); };
    return s;
}

Scenario make_chain(std::string name, std::size_t length, std::size_t runs) {
    GraphBuilder builder;
    auto source = builder.source<int>([](int& out) { out = 0; });
    auto last = builder.compute<int>().depends_on(
        source, [](const int& in, int& out) { out = in + 1; });
    for (std::size_t i = 2; i < length; ++i) {
        last = builder.compute<int>().depends_on(
            last, [](const int& in, int& out) { out = in + 1; });
    }
    Graph graph = builder.build();
    const int expected = static_cast<int>(length - 1);
    Scenario s;
    s.name = std::move(name);
    s.nodes = length;
    s.runs = runs;
    s.start = [graph](const std::shared_ptr<ThreadPool>& pool) {
        return graph.run_to_completion(pool);
    };
    s.check = [last, expected](const Run& run) {
        return run.get(last) == expected;
    };
    s.report_ok = [](const RunReport& report) { return report.ok(); };
    return s;
}

Scenario make_join8(std::size_t runs) {
    GraphBuilder builder;
    auto s0 = builder.source<int>([](int& out) { out = 1; });
    auto s1 = builder.source<int>([](int& out) { out = 2; });
    auto s2 = builder.source<int>([](int& out) { out = 3; });
    auto s3 = builder.source<int>([](int& out) { out = 4; });
    auto s4 = builder.source<int>([](int& out) { out = 5; });
    auto s5 = builder.source<int>([](int& out) { out = 6; });
    auto s6 = builder.source<int>([](int& out) { out = 7; });
    auto s7 = builder.source<int>([](int& out) { out = 8; });
    auto join = builder.compute<int>()
                    .depends_on(s0, s1, s2, s3, s4, s5, s6, s7)
                    .then([](const int& a, const int& b, const int& c,
                             const int& d, const int& e, const int& f,
                             const int& g, const int& h, int& out) {
                        out = a + b + c + d + e + f + g + h;
                    });
    Graph graph = builder.build();
    Scenario s;
    s.name = "join_8";
    s.nodes = 9;
    s.runs = runs;
    s.start = [graph](const std::shared_ptr<ThreadPool>& pool) {
        return graph.run_to_completion(pool);
    };
    s.check = [join](const Run& run) { return run.get(join) == 36; };
    s.report_ok = [](const RunReport& report) { return report.ok(); };
    return s;
}

Scenario make_fanout(std::string name, std::size_t leaves, std::size_t runs) {
    GraphBuilder builder;
    auto base = builder.source<int>([](int& out) { out = 7; });
    for (std::size_t i = 0; i < leaves; ++i) {
        builder.compute<void>().depends_on(base, [](const int&) {});
    }
    Graph graph = builder.build();
    Scenario s;
    s.name = std::move(name);
    s.nodes = leaves + 1;
    s.runs = runs;
    s.start = [graph](const std::shared_ptr<ThreadPool>& pool) {
        return graph.run_to_completion(pool);
    };
    s.check = [](const Run&) { return true; };
    s.report_ok = [](const RunReport& report) { return report.ok(); };
    return s;
}

std::vector<Scenario> make_scenarios() {
    std::vector<Scenario> scenarios;
    scenarios.push_back(make_empty(1000000));
    scenarios.push_back(make_chain("chain_4", 4, 100000));
    scenarios.push_back(make_chain("chain_64", 64, 30000));
    scenarios.push_back(make_chain("chain_256", 256, 15000));
    scenarios.push_back(make_join8(30000));
    scenarios.push_back(make_fanout("fanout_64", 64, 15000));
    scenarios.push_back(make_fanout("fanout_512", 512, 10000));
    return scenarios;
}

} // namespace

int main(int argc, char** argv) {
    std::size_t workers = 4;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--workers") == 0 && i + 1 < argc) {
            workers = static_cast<std::size_t>(
                std::strtoull(argv[++i], nullptr, 10));
            if (workers == 0) {
                std::fprintf(stderr, "graph_bench: --workers must be >= 1\n");
                return 2;
            }
        } else {
            std::fprintf(stderr, "usage: graph_bench [--workers N]\n");
            return 2;
        }
    }

    auto pool = std::make_shared<ThreadPool>(workers);
    auto scenarios = make_scenarios();

    // Verify every scenario once before timing anything.
    for (const Scenario& scenario : scenarios) {
        Run run = scenario.start(pool);
        RunReport report = run.wait();
        if (!report.ok() || !scenario.report_ok(report) ||
            !scenario.check(run)) {
            std::fprintf(stderr, "graph_bench: verification failed for %s\n",
                         scenario.name.c_str());
            return 1;
        }
    }

    std::printf("%-12s %6s %8s %10s %10s\n", "scenario", "nodes", "runs",
                "us/run", "ns/node");
    constexpr int kTrials = 3;
    for (const Scenario& scenario : scenarios) {
        const std::size_t warmup = scenario.runs / 10;
        for (std::size_t i = 0; i < warmup; ++i) {
            Run run = scenario.start(pool);
        }

        double best_per_run = 0.0;
        for (int trial = 0; trial < kTrials; ++trial) {
            const auto begin = Clock::now();
            for (std::size_t i = 0; i < scenario.runs; ++i) {
                Run run = scenario.start(pool);
            }
            const auto end = Clock::now();
            const double total_ns = std::chrono::duration<double, std::nano>(
                                        end - begin)
                                        .count();
            const double per_run = total_ns /
                                   static_cast<double>(scenario.runs);
            if (trial == 0 || per_run < best_per_run) {
                best_per_run = per_run;
            }
        }
        const double per_node = scenario.nodes != 0
                                    ? best_per_run /
                                          static_cast<double>(scenario.nodes)
                                    : 0.0;
        std::printf("%-12s %6zu %8zu %10.3f %10.2f\n", scenario.name.c_str(),
                    scenario.nodes, scenario.runs, best_per_run / 1.0e3,
                    per_node);
    }
    std::printf("workers=%zu\n", workers);
    return 0;
}
