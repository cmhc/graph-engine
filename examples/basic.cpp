#include "graph/graph.hpp"

#include <array>
#include <cmath>
#include <iomanip>
#include <iostream>

using namespace graph;

namespace {

constexpr int kYears = 10; // forecast horizon in years

// User input model: one input port carries the whole input struct.
struct UserInput {
    double start_salary = 200000.0; // current annual salary
    double salary_growth = 0.05;    // annual salary growth rate
    double inflation = 0.03;        // annual inflation rate
    int years = kYears;             // forecast horizon in years
};

struct IncomeProjection {
    int years = 0;
    std::array<double, kYears> yearly_nominal{};
    std::array<double, kYears> yearly_real{};
    double total_nominal = 0.0;
    double total_real = 0.0;
};

} // namespace

int main() {
    GraphBuilder builder;

    // User input: a single defaulted input port carrying the UserInput struct.
    auto input = builder.input<UserInput>(UserInput{});

    // Income module: nominal salary in year n is
    //   current salary * (1 + salary growth)^(n - 1),
    // and its value in today's money is
    //   nominal salary / (1 + inflation)^n.
    auto income = builder.compute<IncomeProjection>().depends_on(
        input, [](const UserInput& in, IncomeProjection& out) {
            if (in.years < 1 || in.years > kYears) {
                throw std::out_of_range("years must be between 1 and 10");
            }
            out.years = in.years;
            double nominal = in.start_salary;
            double deflator = 1.0;
            for (int y = 0; y < in.years; ++y) {
                deflator *= (1.0 + in.inflation);
                const double real = nominal / deflator;
                out.yearly_nominal[y] = nominal;
                out.yearly_real[y] = real;
                out.total_nominal += nominal;
                out.total_real += real;
                nominal *= (1.0 + in.salary_growth);
            }
        });

    // Output module: terminal node that prints each year's expected salary,
    // its inflation-adjusted value, and the 10-year totals.
    auto output = builder.compute<void>().depends_on(
        income, [](const IncomeProjection& projection, RunContext& ctx) {
            if (ctx.cancelled()) {
                return;
            }
            std::cout << std::fixed << std::setprecision(2);
            std::cout << "Year | Expected salary | Inflation-adjusted\n";
            for (int y = 0; y < projection.years; ++y) {
                std::cout << std::setw(4) << (y + 1) << " | " << std::setw(15)
                          << projection.yearly_nominal[y] << " | "
                          << std::setw(18) << projection.yearly_real[y] << '\n';
            }
            std::cout << "Total nominal (" << projection.years
                      << " years) = " << projection.total_nominal << '\n';
            std::cout << "Total inflation-adjusted (" << projection.years
                      << " years) = " << projection.total_real << '\n';
        });

    Graph graph = builder.build();
    auto pool = std::make_shared<ThreadPool>(0);

    // Unbound input uses its build-time default struct; RunInputs can
    // override it per run.
    Run run = graph.start(pool);
    RunReport result = run.wait();

    const IncomeProjection& projection = run.get(income);

    const UserInput defaults{};
    double expected_nominal = 0.0;
    double expected_real = 0.0;
    for (int y = 1; y <= defaults.years; ++y) {
        const double salary_y = defaults.start_salary *
                                std::pow(1.0 + defaults.salary_growth, y - 1);
        expected_nominal += salary_y;
        expected_real += salary_y / std::pow(1.0 + defaults.inflation, y);
    }
    const bool values_ok = projection.years == defaults.years &&
                           std::abs(projection.total_nominal -
                                    expected_nominal) < 1e-6 &&
                           std::abs(projection.total_real - expected_real) <
                               1e-6;
    const bool output_ok = result.ok() && result.nodes[output.node()].state ==
                                              NodeState::Succeeded;

    std::cout << "nodes: " << result.nodes.size()
              << ", ok: " << (result.ok() ? "true" : "false")
              << ", checks: " << ((values_ok && output_ok) ? "true" : "false")
              << '\n';
    return (values_ok && output_ok) ? 0 : 1;
}
