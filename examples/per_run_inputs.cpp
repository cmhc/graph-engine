#include "graph/graph.hpp"

#include <chrono>
#include <condition_variable>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>

using namespace graph;

namespace {

// A small barrier used to prove that two runs of the same Graph are in flight
// at the same time.
class Rendezvous {
public:
    explicit Rendezvous(int participants) : participants_(participants) {}

    void arrive_and_wait() {
        std::unique_lock<std::mutex> lock(mutex_);
        ++arrived_;
        cv_.notify_all();
        const bool all_arrived = cv_.wait_for(
            lock, std::chrono::seconds(5),
            [this] { return arrived_ >= participants_; });
        if (!all_arrived) {
            throw std::runtime_error(
                "concurrent runs did not overlap within the timeout");
        }
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    int participants_;
    int arrived_ = 0;
};

} // namespace

int main() {
    auto rendezvous = std::make_shared<Rendezvous>(2);

    GraphBuilder builder;

    auto price = builder.input<int>();              // required per-run input
    auto units = builder.input<int>(1);             // defaulted per-run input
    auto tax_percent = builder.input<double>(10.0); // defaulted per-run input
    auto handling_fee = builder.source<int>([rendezvous](int& out) {
        rendezvous->arrive_and_wait();
        out = 5;
    });

    auto subtotal = builder.compute<int>().depends_on(
        price, units,
        [](const int& p, const int& u, int& out) { out = p * u; });

    auto total = builder.compute<double>().depends_on(
        subtotal, tax_percent, handling_fee,
        [](const int& sub, const double& tax, const int& fee, double& out) {
            out = static_cast<double>(sub) * (1.0 + tax / 100.0) +
                  static_cast<double>(fee);
        });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(4);

    // First run only binds the required input and relies on build-time
    // defaults for `units` and `tax_percent`.
    RunInputs first_inputs;
    first_inputs.bind(price, 100);

    // Second run overrides all three inputs.
    RunInputs second_inputs;
    second_inputs.bind(price, 50);
    second_inputs.bind(units, 4);
    second_inputs.bind(tax_percent, 20.0);

    std::shared_ptr<const double> first_total;
    std::shared_ptr<const double> second_total;
    bool both_reports_ok = false;

    {
        Run first = graph.start(pool, std::move(first_inputs));
        Run second = graph.start(pool, std::move(second_inputs));

        // share() blocks until the output is ready and keeps it alive after
        // the Run object is destroyed.
        first_total = first.share(total);
        second_total = second.share(total);

        RunReport first_report = first.wait();
        RunReport second_report = second.wait();
        both_reports_ok = first_report.ok() && second_report.ok();
    } // Both Run objects are destroyed here.

    const bool values_ok = std::abs(*first_total - 115.0) < 1e-9 &&
                           std::abs(*second_total - 245.0) < 1e-9;

    std::cout << std::fixed << std::setprecision(2);
    std::cout << "first run (defaults):  total = " << *first_total << '\n';
    std::cout << "second run (overrides): total = " << *second_total << '\n';
    std::cout << "concurrent runs ok: " << (both_reports_ok ? "true" : "false")
              << '\n';
    std::cout << "shared outputs read after Run destruction: " << *first_total
              << ", " << *second_total << '\n';

    return (both_reports_ok && values_ok) ? 0 : 1;
}
