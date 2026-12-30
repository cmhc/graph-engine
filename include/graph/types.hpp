#pragma once

#include <cstdint>
#include <limits>

namespace graph {

using NodeId = std::uint32_t;
using GraphId = std::uint64_t;

inline constexpr NodeId kInvalidNode = std::numeric_limits<NodeId>::max();

// Distinguishes the three node roles: an external input port, a callback data
// source, and a compute node.
enum class NodeKind : std::uint8_t { Input, Source, Compute };

enum class FailurePolicy : std::uint8_t {
    Continue,
    FailFast,
};

enum class NodeState : std::uint8_t {
    Pending,
    Queued,
    Running,
    Succeeded,
    Failed,
    Skipped,
    Cancelled,
};

struct RunOptions {
    FailurePolicy failure_policy = FailurePolicy::Continue;
    bool collect_timing = false;
};

} // namespace graph
