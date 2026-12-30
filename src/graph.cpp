#include "graph/graph.hpp"

#include "runtime.hpp"

#include <memory>
#include <stdexcept>
#include <utility>

namespace graph {

Run Graph::start(std::shared_ptr<ThreadPool> pool, RunOptions options) const {
    return start(std::move(pool), RunInputs{}, options);
}

Run Graph::start(std::shared_ptr<ThreadPool> pool, RunInputs inputs,
                 RunOptions options) const {
    if (!plan_) {
        throw std::logic_error("graph: cannot start an empty Graph");
    }
    if (!pool) {
        throw std::invalid_argument("graph: ThreadPool must not be null");
    }

    auto state = detail::RunState::start(plan_, std::move(pool), options,
                                         std::move(inputs));
    return Run(std::move(state));
}

Run Graph::run_to_completion(std::shared_ptr<ThreadPool> pool,
                             RunOptions options) const {
    return run_to_completion(std::move(pool), RunInputs{}, options);
}

Run Graph::run_to_completion(std::shared_ptr<ThreadPool> pool, RunInputs inputs,
                             RunOptions options) const {
    Run handle = start(std::move(pool), std::move(inputs), options);
    handle.wait_until_done();
    return handle;
}

} // namespace graph
