#pragma once

#include "../handles.hpp"
#include "node.hpp"

#include <memory>
#include <source_location>
#include <utility>
#include <vector>

namespace graph::detail {

struct BuilderCore;

template <class H>
constexpr std::pair<GraphId, NodeId> handle_key(const H& handle) noexcept {
    return {handle.graph(), handle.node()};
}

struct RegisteredNode {
    GraphId graph = 0;
    NodeId node = kInvalidNode;
};

GraphId builder_graph_id(const BuilderCore& core) noexcept;

// Node registration entry points used by the template declarations in
// builder.hpp. All three funnel through the same internal append path and are
// implemented in src/builder.cpp; callers must pass a live BuilderCore
// obtained from require_live_builder().
RegisteredNode register_input_node(BuilderCore& core,
                                   std::shared_ptr<const void> default_value,
                                   std::source_location location);
RegisteredNode register_source_node(BuilderCore& core,
                                    std::unique_ptr<NodeModelBase> model,
                                    std::source_location location);
RegisteredNode register_compute_node(
    BuilderCore& core, std::unique_ptr<NodeModelBase> model,
    std::source_location location,
    const std::vector<std::pair<GraphId, NodeId>>& upstreams);

} // namespace graph::detail
