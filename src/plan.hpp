#pragma once

#include "graph/detail/node.hpp"
#include "graph/types.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <source_location>
#include <vector>

namespace graph {
class RunInputs;
}

namespace graph::detail {

inline constexpr std::uint64_t kNoOutputOffset = static_cast<std::uint64_t>(-1);

// Compact per-node execution metadata stored contiguously in Plan. The
// scheduler and node models read this instead of the larger NodeDesc table on
// every invocation.
struct NodeExecInfo {
    const NodeModelBase* model = nullptr;
    NodeInvokeFn invoke_fn = nullptr;
    std::uint32_t upstream_begin = 0;
    std::uint32_t upstream_count = 0;
    std::uint32_t successor_begin = 0;
    std::uint32_t successor_count = 0;
};

static_assert(sizeof(NodeExecInfo) == 32, "NodeExecInfo must stay compact");

struct NodeDesc {
    std::source_location location{};

    // For external input ports: optional shared default value (null if the
    // input must be supplied in RunInputs).
    std::shared_ptr<const void> default_value;

    std::unique_ptr<NodeModelBase> model;

    NodeKind kind = NodeKind::Compute;

    // False only for void compute nodes, which produce no readable output.
    bool has_readable_output = false;
};

struct OutputEntry {
    std::uint64_t offset = 0;
    void (*destroy)(void*) noexcept = nullptr;
    // Node id owning this output; used to look up its constructed flag.
    std::uint32_t node_id = 0;
};

struct OutputLayout {
    std::vector<OutputEntry> entries;
    std::size_t node_count = 0;
    std::size_t total_bytes = 0;
    std::size_t alignment = 1;
    bool has_nontrivial_outputs = false;
};

struct Plan {
    GraphId graph_id = 0;
    std::vector<NodeDesc> nodes;
    // Compact, contiguous scheduling metadata (32 bytes per node).
    std::vector<NodeExecInfo> exec_info;
    // Dense metadata for reports and contexts, kept separate from NodeDesc so
    // report construction does not pull the full descriptor into cache.
    std::vector<NodeKind> kinds;
    std::vector<std::source_location> locations;
    // Flat upstream dependency lists, indexed via NodeExecInfo bounds.
    std::vector<NodeId> upstreams;
    std::vector<NodeId> successors;
    // Source nodes created by source<T>(fn) that must be submitted at start.
    std::vector<NodeId> source_nodes;
    // External input ports, in node id order.
    std::vector<NodeId> input_nodes;
    // Input ports with no build-time default; must be bound in RunInputs.
    std::vector<NodeId> required_inputs;
    // Per-node byte offset into the output arena; kNoOutputOffset if none.
    std::vector<std::uint64_t> output_offsets;
    std::shared_ptr<const OutputLayout> output_layout;
};

// One node being declared: its descriptor plus upstream handles in
// depends_on() declaration order. Edges are attached to the node itself, so
// plan construction never depends on global insertion ordering.
struct PendingNode {
    NodeDesc descriptor;
    std::vector<NodeId> upstreams;
};

// Mutable graph state owned by GraphBuilder. Kept in a private header so
// builder registration and plan construction can live in separate translation
// units without exposing either through the public include tree.
struct BuilderCore {
    explicit BuilderCore(GraphId id) : graph_id(id) {}

    GraphId graph_id;
    std::vector<PendingNode> nodes;
};

// Validates the pending graph and builds its immutable Plan. Throws BuildError
// without consuming the builder on validation failure.
std::shared_ptr<Plan> build_plan(BuilderCore& core);

struct Plan;
class NodeSlotTable;

// Validates and applies per-run external input bindings in place. Validation
// happens before any runtime state is allocated and does not allocate for the
// common small number of bindings.
class InputBinder {
public:
    // Checks graph ownership, node bounds, target kind, duplicate ports and
    // missing required inputs. Throws InputError / WrongGraphError.
    static void validate(const Plan& plan, const RunInputs& inputs);

    // Applies build-time defaults to external input slots. Run once before
    // apply(); per-run bindings then override them. Cannot throw.
    static void apply_defaults(NodeSlotTable& slots, const Plan& plan) noexcept;

    // Applies validated per-run bindings from `inputs`, overriding defaults.
    // Cannot throw.
    static void apply_overrides(NodeSlotTable& slots,
                                RunInputs&& inputs) noexcept;

private:
    static void validate_binding_target(const Plan& plan, GraphId graph,
                                        NodeId id);
};

} // namespace graph::detail
