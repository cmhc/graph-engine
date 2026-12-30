#include "graph/graph.hpp"

#include "graph/detail/builder_access.hpp"
#include "graph/detail/builder_registration.hpp"
#include "graph/errors.hpp"
#include "graph/run_inputs.hpp"
#include "plan.hpp"
#include "runtime.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace graph {
namespace {

std::string summarize_diagnostics(const std::vector<Diagnostic>& diagnostics) {
    if (diagnostics.empty()) {
        return "graph build failed";
    }

    std::string message = "graph build failed:";
    for (const Diagnostic& diagnostic : diagnostics) {
        message += "\n  [";
        message += diagnostic.code;
        message += "] ";
        message += diagnostic.message;
    }
    return message;
}

} // namespace

BuildError::BuildError(std::vector<Diagnostic> diagnostics)
    : std::runtime_error(summarize_diagnostics(diagnostics)),
      diagnostics_(std::move(diagnostics)) {}

UpstreamFailed::UpstreamFailed(NodeId root, std::exception_ptr error)
    : std::runtime_error("graph: output is unavailable because upstream node " +
                         std::to_string(root) + " failed"),
      root_(root),
      error_(std::move(error)) {}

RunCancelled::RunCancelled(NodeId node)
    : std::runtime_error("graph: output of node " + std::to_string(node) +
                         " was cancelled"),
      node_(node) {}

} // namespace graph

namespace graph {
namespace {

GraphId next_graph_id() noexcept {
    static std::atomic<GraphId> next{1};
    GraphId id = next.fetch_add(1, std::memory_order_relaxed);
    if (id == 0) {
        id = next.fetch_add(1, std::memory_order_relaxed);
    }
    return id;
}

} // namespace

namespace detail {
namespace {

// The single append path for every node kind registered through the builder.
// Callers validate inputs/handles; this only owns the node-count limit and
// storage mutation.
NodeId append_pending_node(BuilderCore& core, NodeDesc descriptor,
                           std::vector<NodeId> upstreams) {
    if (core.nodes.size() >= static_cast<std::size_t>(kInvalidNode)) {
        throw std::length_error("graph: too many nodes");
    }
    const NodeId id = static_cast<NodeId>(core.nodes.size());
    PendingNode pending;
    pending.descriptor = std::move(descriptor);
    pending.upstreams = std::move(upstreams);
    core.nodes.push_back(std::move(pending));
    return id;
}

} // namespace

GraphId builder_graph_id(const BuilderCore& core) noexcept {
    return core.graph_id;
}

RegisteredNode register_input_node(BuilderCore& core,
                                   std::shared_ptr<const void> default_value,
                                   std::source_location location) {
    NodeDesc descriptor;
    descriptor.kind = NodeKind::Input;
    descriptor.default_value = std::move(default_value);
    descriptor.has_readable_output = true;
    descriptor.location = location;
    const NodeId id = append_pending_node(core, std::move(descriptor), {});
    return RegisteredNode{core.graph_id, id};
}

RegisteredNode register_source_node(BuilderCore& core,
                                    std::unique_ptr<NodeModelBase> model,
                                    std::source_location location) {
    NodeDesc descriptor;
    descriptor.kind = NodeKind::Source;
    descriptor.has_readable_output = model->has_readable_output();
    descriptor.location = location;
    descriptor.model = std::move(model);
    const NodeId id = append_pending_node(core, std::move(descriptor), {});
    return RegisteredNode{core.graph_id, id};
}

RegisteredNode register_compute_node(
    BuilderCore& core, std::unique_ptr<NodeModelBase> model,
    std::source_location location,
    const std::vector<std::pair<GraphId, NodeId>>& upstreams) {
    if (upstreams.empty()) {
        throw std::logic_error(
            "graph: compute node must declare at least one dependency");
    }
    std::vector<NodeId> upstream_ids;
    upstream_ids.reserve(upstreams.size());
    for (const auto& [graph, node] : upstreams) {
        if (graph != core.graph_id) {
            throw WrongGraphError(
                "graph: depends_on() received a handle from another graph");
        }
        if (static_cast<std::size_t>(node) >= core.nodes.size()) {
            throw WrongGraphError(
                "graph: depends_on() received an invalid node handle");
        }
        upstream_ids.push_back(node);
    }

    NodeDesc descriptor;
    descriptor.kind = NodeKind::Compute;
    descriptor.has_readable_output = model->has_readable_output();
    descriptor.location = location;
    descriptor.model = std::move(model);
    const NodeId id = append_pending_node(core, std::move(descriptor),
                                          std::move(upstream_ids));
    return RegisteredNode{core.graph_id, id};
}

} // namespace detail

GraphBuilder::GraphBuilder()
    : core_(std::make_shared<detail::BuilderCore>(next_graph_id())) {}

GraphBuilder::~GraphBuilder() = default;

Graph GraphBuilder::build() {
    if (!core_) {
        throw InvalidBuilderState(detail::kBuilderUnavailable);
    }

    auto plan = detail::build_plan(*core_);
    core_.reset();
    return Graph(std::move(plan));
}

} // namespace graph

namespace graph::detail {
namespace {

[[noreturn]] void throw_missing_input(const Plan& plan, NodeId id) {
    const std::source_location& location = plan.locations[id];
    std::ostringstream message;
    message << "graph: input node #" << id << " at " << location.file_name()
            << ":" << location.line()
            << " has no value; bind it in RunInputs or declare a "
               "default with input<T>(value)";
    throw InputError(message.str());
}

} // namespace

void InputBinder::validate_binding_target(const Plan& plan, GraphId graph,
                                          NodeId id) {
    if (graph != plan.graph_id) {
        throw WrongGraphError(
            "graph: RunInputs binding refers to a handle from another graph");
    }
    if (static_cast<std::size_t>(id) >= plan.nodes.size()) {
        throw WrongGraphError(
            "graph: RunInputs binding has an invalid node id");
    }
    if (plan.kinds[id] != NodeKind::Input) {
        throw InputError(
            "graph: RunInputs can only bind input<T>() ports (node #" +
            std::to_string(id) + " is not an input port)");
    }
}

void InputBinder::validate(const Plan& plan, const RunInputs& inputs) {
    const std::size_t k = inputs.size();
    if (k == 0) {
        if (!plan.required_inputs.empty()) {
            throw_missing_input(plan, plan.required_inputs.front());
        }
        return;
    }

    for (std::size_t i = 0; i < k; ++i) {
        const auto& binding = inputs.data()[i];
        validate_binding_target(plan, binding.graph_id, binding.node_id);
    }

    // Duplicate detection and required-port coverage use only the bound ids
    // (O(K log K)), instead of allocating and scanning a node-sized array on
    // every run. Small binding sets stay on the stack. required_inputs is
    // ordered by ascending node id (input nodes are collected in node-id order
    // while building the plan), which lets the coverage scan below merge two
    // sorted lists.
    constexpr std::size_t kInline = 32;
    std::array<NodeId, kInline> inline_ids{};
    std::vector<NodeId> heap_ids;
    NodeId* ids = inline_ids.data();
    if (k > kInline) {
        heap_ids.resize(k);
        ids = heap_ids.data();
    }
    for (std::size_t i = 0; i < k; ++i) {
        ids[i] = inputs.data()[i].node_id;
    }
    std::sort(ids, ids + k);
    for (std::size_t i = 1; i < k; ++i) {
        if (ids[i] == ids[i - 1]) {
            throw InputError("graph: input node #" + std::to_string(ids[i]) +
                             " was bound more than once in RunInputs");
        }
    }

    std::size_t bound_idx = 0;
    for (NodeId required : plan.required_inputs) {
        while (bound_idx < k && ids[bound_idx] < required) {
            ++bound_idx;
        }
        if (bound_idx >= k || ids[bound_idx] != required) {
            throw_missing_input(plan, required);
        }
    }
}

void InputBinder::apply_defaults(NodeSlotTable& slots,
                                 const Plan& plan) noexcept {
    for (NodeId id : plan.input_nodes) {
        if (const auto& value = plan.nodes[id].default_value) {
            slots.slot(id).set_input_value(value);
        }
    }
}

void InputBinder::apply_overrides(NodeSlotTable& slots,
                                  RunInputs&& inputs) noexcept {
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        auto& binding = inputs.data()[i];
        slots.slot(binding.node_id).set_input_value(std::move(binding.value));
    }
}

} // namespace graph::detail

namespace graph::detail {
namespace {

using UpstreamLists = std::vector<std::vector<NodeId>>;

std::string node_label(const BuilderCore& core, NodeId id) {
    const NodeKind kind = core.nodes[id].descriptor.kind;
    const char* prefix = "compute";
    if (kind == NodeKind::Input) {
        prefix = "input";
    } else if (kind == NodeKind::Source) {
        prefix = "source";
    }
    return std::string(prefix) + "#" + std::to_string(id);
}

void add_diagnostic(const BuilderCore& core,
                    std::vector<Diagnostic>& diagnostics, std::string code,
                    NodeId node, std::string message) {
    Diagnostic diagnostic;
    diagnostic.code = std::move(code);
    diagnostic.node = node;
    if (node < core.nodes.size()) {
        diagnostic.location = core.nodes[node].descriptor.location;
    }
    diagnostic.message = std::move(message);
    diagnostics.push_back(std::move(diagnostic));
}

// Copies per-node upstream lists and reports duplicate dependencies and
// cycles. The public builder only accepts handles to already-created nodes, so
// cycles cannot be produced through it today; the explicit check keeps
// build_plan safe for any internal caller and turns a future regression into a
// BuildError instead of a scheduler that never finishes.
UpstreamLists validate_dependencies(const BuilderCore& core,
                                    std::vector<Diagnostic>& diagnostics) {
    const std::size_t n = core.nodes.size();
    UpstreamLists upstreams(n);
    for (NodeId i = 0; i < n; ++i) {
        upstreams[i] = core.nodes[i].upstreams;
    }

    for (NodeId i = 0; i < n; ++i) {
        if (upstreams[i].size() < 2) {
            continue;
        }
        std::vector<NodeId> sorted = upstreams[i];
        std::sort(sorted.begin(), sorted.end());
        const auto duplicate = std::adjacent_find(sorted.begin(), sorted.end());
        if (duplicate != sorted.end()) {
            add_diagnostic(core, diagnostics, "E_DUPLICATE_DEPENDENCY", i,
                           node_label(core, i) + " depends on upstream node " +
                               std::to_string(*duplicate) + " more than once");
        }
    }
    if (!diagnostics.empty()) {
        return upstreams;
    }

    // Kahn's algorithm over the upstream lists; duplicate edges were ruled out
    // above, so remaining > 0 after the traversal identifies a cycle.
    std::vector<std::uint32_t> remaining(n);
    std::vector<std::vector<NodeId>> dependants(n);
    std::vector<NodeId> ready;
    ready.reserve(n);
    for (NodeId i = 0; i < n; ++i) {
        remaining[i] = static_cast<std::uint32_t>(upstreams[i].size());
        if (remaining[i] == 0) {
            ready.push_back(i);
        }
        for (NodeId upstream : upstreams[i]) {
            dependants[upstream].push_back(i);
        }
    }

    std::size_t visited = 0;
    while (!ready.empty()) {
        const NodeId node = ready.back();
        ready.pop_back();
        ++visited;
        for (NodeId child : dependants[node]) {
            if (--remaining[child] == 0) {
                ready.push_back(child);
            }
        }
    }
    if (visited != n) {
        for (NodeId i = 0; i < n; ++i) {
            if (remaining[i] != 0) {
                // Kahn's algorithm also leaves nodes downstream of a cycle
                // unvisited, so do not claim this node is itself on the cycle.
                add_diagnostic(core, diagnostics, "E_CYCLE", i,
                               node_label(core, i) +
                                   " participates in or depends on a "
                                   "dependency cycle");
                break;
            }
        }
    }

    return upstreams;
}

// Built from the still-intact builder state so a failed allocation cannot
// leave moved-from nodes behind; descriptors are moved only by build_plan().
void build_edges_and_metadata(const BuilderCore& core,
                              const UpstreamLists& upstreams, Plan& plan) {
    const std::size_t n = core.nodes.size();
    std::vector<std::uint32_t> out_degree(n, 0);
    std::size_t up_total = 0;
    for (NodeId i = 0; i < n; ++i) {
        const NodeDesc& node = core.nodes[i].descriptor;
        up_total += upstreams[i].size();
        if (node.kind == NodeKind::Source) {
            plan.source_nodes.push_back(i);
        } else if (node.kind == NodeKind::Input) {
            // Input nodes are visited in ascending node-id order, so both
            // lists stay sorted by id (InputBinder relies on required_inputs
            // being sorted when merging bound ids with required ports).
            plan.input_nodes.push_back(i);
            if (!node.default_value) {
                plan.required_inputs.push_back(i);
            }
        }
        for (NodeId upstream : upstreams[i]) {
            ++out_degree[upstream];
        }
    }

    plan.upstreams.reserve(up_total);
    for (NodeId i = 0; i < n; ++i) {
        plan.upstreams.insert(plan.upstreams.end(), upstreams[i].begin(),
                              upstreams[i].end());
    }

    std::vector<std::uint32_t> succ_begin(n);
    std::uint32_t offset = 0;
    for (NodeId i = 0; i < n; ++i) {
        succ_begin[i] = offset;
        offset += out_degree[i];
    }
    plan.successors.resize(offset);

    std::vector<std::uint32_t> cursor = succ_begin;
    for (NodeId i = 0; i < n; ++i) {
        for (NodeId upstream : upstreams[i]) {
            plan.successors[cursor[upstream]++] = i;
        }
    }

    plan.exec_info.resize(n);
    plan.kinds.resize(n);
    plan.locations.resize(n);
    std::uint32_t up_offset = 0;
    for (NodeId i = 0; i < n; ++i) {
        const NodeDesc& node = core.nodes[i].descriptor;
        plan.kinds[i] = node.kind;
        plan.locations[i] = node.location;
        NodeExecInfo& info = plan.exec_info[i];
        info.model = node.model.get();
        info.invoke_fn = node.model ? node.model->invoke_fn : nullptr;
        info.upstream_begin = up_offset;
        info.upstream_count = static_cast<std::uint32_t>(upstreams[i].size());
        info.successor_begin = succ_begin[i];
        info.successor_count = out_degree[i];
        up_offset += info.upstream_count;
    }
}

// Runs before descriptors are moved so a failed allocation leaves the builder
// intact.
void build_output_layout(const BuilderCore& core, Plan& plan) {
    const std::size_t n = core.nodes.size();
    plan.output_offsets.assign(n, kNoOutputOffset);
    auto output = std::make_shared<OutputLayout>();
    output->node_count = n;
    std::size_t total = 0;
    std::size_t max_align = 1;
    for (NodeId i = 0; i < n; ++i) {
        const NodeDesc& node = core.nodes[i].descriptor;
        if (node.kind == NodeKind::Input || !node.has_readable_output ||
            !node.model) {
            continue;
        }
        const std::size_t size = node.model->output_size();
        if (size == 0) {
            continue;
        }
        std::size_t align = node.model->output_alignment();
        if (align < 1) {
            align = 1;
        }
        total = (total + align - 1) / align * align;
        plan.output_offsets[i] = static_cast<std::uint64_t>(total);
        const auto destroy = node.model->output_destroy();
        if (destroy != nullptr) {
            output->has_nontrivial_outputs = true;
        }
        output->entries.push_back(
            OutputEntry{static_cast<std::uint64_t>(total), destroy, i});
        total += size;
        if (align > max_align) {
            max_align = align;
        }
    }
    output->total_bytes = total;
    output->alignment = max_align;
    plan.output_layout = std::move(output);
}

} // namespace

std::shared_ptr<Plan> build_plan(BuilderCore& core) {
    const std::size_t n = core.nodes.size();
    std::vector<Diagnostic> diagnostics;

    UpstreamLists upstreams = validate_dependencies(core, diagnostics);
    if (!diagnostics.empty()) {
        throw BuildError(std::move(diagnostics));
    }

    // Perform every fallible allocation before moving descriptors out of the
    // builder; afterwards only noexcept moves and scalar field writes remain.
    auto plan = std::make_shared<Plan>();
    plan->graph_id = core.graph_id;
    plan->nodes.resize(n);
    build_edges_and_metadata(core, upstreams, *plan);
    build_output_layout(core, *plan);
    for (NodeId i = 0; i < n; ++i) {
        plan->nodes[i] = std::move(core.nodes[i].descriptor);
    }
    return plan;
}

} // namespace graph::detail
