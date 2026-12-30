#pragma once

#include "types.hpp"

#include <chrono>
#include <exception>
#include <source_location>
#include <vector>

namespace graph {

struct NodeReport {
    NodeId id = kInvalidNode;
    NodeKind kind = NodeKind::Compute;
    std::source_location location{};
    NodeState state = NodeState::Pending;
    // Set for Failed nodes; null for every other state.
    std::exception_ptr error;
    // For Skipped nodes, the id of the Failed ancestor that caused the skip;
    // kInvalidNode for every other state.
    NodeId root_cause = kInvalidNode;
    // Zero when collect_timing is off. When on: elapsed callback time for
    // Succeeded/Failed nodes, time elapsed since this node started for Running
    // nodes in a snapshot report, and zero for nodes that have not started.
    std::chrono::nanoseconds node_elapsed{};
};

struct RunReport {
    // Indexed by NodeId: nodes[i].id == i and nodes.size() equals the graph's
    // node count.
    std::vector<NodeReport> nodes;
    // Wall-clock duration of the whole run. Zero when collect_timing is off;
    // for an in-progress snapshot it is the time since the run started.
    std::chrono::nanoseconds total_elapsed{};

    bool ok() const noexcept {
        for (const auto& node : nodes) {
            if (node.state != NodeState::Succeeded) {
                return false;
            }
        }
        return true;
    }
};

} // namespace graph
