#pragma once

#include "handles.hpp"
#include "report.hpp"

#include <memory>

namespace graph {

namespace detail {
class RunState;
}

// Handle to one execution of a Graph. Move-only; usable from multiple external
// threads for get/share/wait/report/done/cancel.
//
// A moved-from Run is an empty handle: done() returns false, cancel() is a
// no-op, and get()/share()/wait()/report() throw std::logic_error.
//
// Destroying a Run requests cancellation and waits for running callbacks.
// Move assignment first does the same to the current target run (cancels it
// and waits for running callbacks) before taking ownership of the source
// state, exactly like reset() followed by a move construction.
//
// Do not call get()/wait() on the same Run from inside one of its node
// callbacks, and do not destroy or move-assign any Run from a callback running
// on that pool's workers: waiting for queued work while occupying a worker can
// deadlock the pool.
class Run {
public:
    Run(Run&& other) noexcept;
    Run& operator=(Run&& other) noexcept;

    Run(const Run&) = delete;
    Run& operator=(const Run&) = delete;

    ~Run();

    // Blocks until the node's output is available and returns const T&.
    // External input ports are already available when start() returns; source
    // and compute outputs become available once their node succeeds.
    // Terminal void compute handles have no readable output and are rejected
    // by the Producer constraint.
    template <class H>
        requires Producer<H>
    const output_type_t<H>& get(const H& node) const {
        using T = output_type_t<H>;
        return *static_cast<const T*>(get_erased(node.graph(), node.node()));
    }

    // Blocks until available and returns shared ownership of the immutable
    // output. The returned pointer may outlive this Run.
    template <class H>
        requires Producer<H>
    std::shared_ptr<const output_type_t<H>> share(const H& node) const {
        using T = output_type_t<H>;
        return std::static_pointer_cast<const T>(
            share_erased(node.graph(), node.node()));
    }

    // Waits for all nodes to reach a terminal state. Does not throw node
    // errors; inspect the returned report or call get()/share().
    RunReport wait() const;

    // Snapshot of the current state without waiting.
    RunReport report() const;

    bool done() const noexcept;

    // Requests cooperative cancellation. Already running callbacks finish.
    void cancel() noexcept;

private:
    friend class Graph;

    explicit Run(std::shared_ptr<detail::RunState> state) noexcept;

    const void* get_erased(GraphId graph, NodeId node) const;
    std::shared_ptr<const void> share_erased(GraphId graph, NodeId node) const;
    void wait_until_done() const;
    void cancel_and_wait() noexcept;

    std::shared_ptr<detail::RunState> state_;
};

} // namespace graph
