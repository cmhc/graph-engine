#include "test_harness.hpp"

#include "../src/plan.hpp"
#include "../src/runtime.hpp"

#include <concepts>
#include <memory>
#include <string>

using namespace graph;
using namespace graph::detail;
using namespace test_support;

// Internal construction boundaries: runtime state is created only by
// RunState::start(), and the slot table has no dependency on output storage.
static_assert(!std::constructible_from<RunState, std::shared_ptr<const Plan>,
                                       std::shared_ptr<ThreadPool>, RunOptions,
                                       RunInputs>);
static_assert(std::constructible_from<NodeSlotTable, const Plan&>);
static_assert(
    !std::constructible_from<NodeSlotTable, const Plan&, OutputStorage&>);

namespace {

PendingNode compute_depending_on(std::vector<NodeId> upstreams) {
    PendingNode pending;
    pending.descriptor.kind = NodeKind::Compute;
    pending.descriptor.has_readable_output = true;
    pending.upstreams = std::move(upstreams);
    return pending;
}

} // namespace

TEST(build_plan_rejects_dependency_cycle) {
    BuilderCore core(1);
    core.nodes.push_back(compute_depending_on({1}));
    core.nodes.push_back(compute_depending_on({0}));

    bool caught = false;
    try {
        (void)build_plan(core);
    } catch (const BuildError& error) {
        caught = true;
        const Diagnostic* diagnostic = find_diagnostic(error, "E_CYCLE", 0);
        CHECK(diagnostic != nullptr);
        CHECK(diagnostic->message.find("cycle") != std::string::npos);
    }
    CHECK(caught);

    // A failed build leaves the builder state intact.
    CHECK(core.nodes.size() == 2);
    CHECK(core.nodes[0].upstreams == std::vector<NodeId>{1});
    CHECK(core.nodes[1].upstreams == std::vector<NodeId>{0});
}

TEST(cycle_diagnostic_does_not_claim_downstream_node_is_on_cycle) {
    BuilderCore core(1);
    // Node 0 depends on the 1 <-> 2 cycle but is not part of the cycle itself.
    core.nodes.push_back(compute_depending_on({1}));
    core.nodes.push_back(compute_depending_on({2}));
    core.nodes.push_back(compute_depending_on({1}));

    bool caught = false;
    try {
        (void)build_plan(core);
    } catch (const BuildError& error) {
        caught = true;
        const Diagnostic* diagnostic = find_diagnostic(error, "E_CYCLE", 0);
        CHECK(diagnostic != nullptr);
        CHECK(diagnostic->message.find(
                  "participates in or depends on a dependency cycle") !=
              std::string::npos);
    }
    CHECK(caught);
}

TEST(node_slot_table_leaves_input_defaults_to_input_binder) {
    Plan plan;
    plan.nodes.resize(1);
    plan.exec_info.resize(1);
    plan.kinds.push_back(NodeKind::Input);
    plan.locations.emplace_back();
    plan.input_nodes = {0};
    plan.required_inputs = {};
    plan.nodes[0].kind = NodeKind::Input;
    plan.nodes[0].has_readable_output = true;
    plan.nodes[0].default_value = std::make_shared<const std::string>(
        "default");
    plan.output_layout = std::make_shared<OutputLayout>();

    // Slot storage only allocates runtime slots; applying build-time input
    // defaults (and later per-run bindings) is InputBinder's job.
    NodeSlotTable slots(plan);
    CHECK(slots.slot(0).input_value() == nullptr);

    InputBinder::apply_defaults(slots, plan);
    CHECK(slots.slot(0).input_value() != nullptr);
    CHECK(*static_cast<const std::string*>(slots.slot(0).input_value().get()) ==
          "default");
}
