#pragma once

#include "builder.hpp"
#include "context.hpp"
#include "errors.hpp"
#include "executor.hpp"
#include "handles.hpp"
#include "report.hpp"
#include "run.hpp"
#include "run_inputs.hpp"

#include <memory>
#include <utility>

namespace graph {

namespace detail {
struct Plan;
}

// Immutable compiled graph. Copyable; all copies share the same Plan and may be
// started repeatedly or concurrently.
class Graph {
public:
    Graph() = default;
    Graph(const Graph&) = default;
    Graph& operator=(const Graph&) = default;
    Graph(Graph&&) noexcept = default;
    Graph& operator=(Graph&&) noexcept = default;

    // Non-blocking: creates an independent Run and submits runnable nodes.
    // The returned Run keeps the pool alive.
    Run start(std::shared_ptr<ThreadPool> pool, RunOptions options = {}) const;

    // Same, with per-run values for external input nodes. Throws InputError if
    // a required input has no value, before any node is scheduled.
    Run start(std::shared_ptr<ThreadPool> pool, RunInputs inputs,
              RunOptions options = {}) const;

    // Blocking convenience: start() followed by wait(). The returned Run still
    // exposes all outputs and the final report.
    Run run_to_completion(std::shared_ptr<ThreadPool> pool,
                          RunOptions options = {}) const;

    Run run_to_completion(std::shared_ptr<ThreadPool> pool, RunInputs inputs,
                          RunOptions options = {}) const;

private:
    friend class GraphBuilder;

    explicit Graph(std::shared_ptr<const detail::Plan> plan) noexcept
        : plan_(std::move(plan)) {}

    std::shared_ptr<const detail::Plan> plan_;
};

} // namespace graph
