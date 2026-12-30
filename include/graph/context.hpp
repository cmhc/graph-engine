#pragma once

#include "types.hpp"

#include <atomic>
#include <source_location>

namespace graph::detail {
class RunState;
class NodeRuntimeView;
}

namespace graph {

// Metadata and cooperative cancellation visible to a running node callback.
// Valid only for the duration of the callback invocation.
class RunContext {
public:
    bool cancelled() const noexcept {
        return cancel_flag_ != nullptr &&
               cancel_flag_->load(std::memory_order_acquire);
    }

    NodeId node() const noexcept { return node_; }
    NodeKind kind() const noexcept { return kind_; }
    std::source_location location() const noexcept { return location_; }

private:
    friend class detail::RunState;
    friend class detail::NodeRuntimeView;

    RunContext(const std::atomic<bool>* cancel_flag, NodeId node, NodeKind kind,
               std::source_location location) noexcept
        : cancel_flag_(cancel_flag),
          node_(node),
          kind_(kind),
          location_(location) {}

    const std::atomic<bool>* cancel_flag_ = nullptr;
    NodeId node_ = kInvalidNode;
    NodeKind kind_ = NodeKind::Compute;
    std::source_location location_{};
};

} // namespace graph
