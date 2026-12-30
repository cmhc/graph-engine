#include "test_harness.hpp"

#include "../src/plan.hpp"
#include "../src/runtime.hpp"

using namespace graph;
using namespace graph::detail;
using namespace test_support;

namespace {

PendingNode compute_depending_on(std::vector<NodeId> upstreams) {
    PendingNode pending;
    pending.descriptor.kind = NodeKind::Compute;
    pending.descriptor.has_readable_output = true;
    pending.upstreams = std::move(upstreams);
    return pending;
}

std::shared_ptr<Plan> make_plan(std::vector<std::vector<NodeId>> edges) {
    BuilderCore core(1);
    for (auto& upstreams : edges) {
        core.nodes.push_back(compute_depending_on(std::move(upstreams)));
    }
    return build_plan(core);
}

} // namespace

TEST(failure_coordinator_fail_before_start_propagates_failfast_and_counts) {
    // 0 -> 1 -> 2; node 1 is queued and its submission fails.
    auto plan = make_plan({{}, {0}, {1}});
    NodeSlotTable slots(*plan);
    CancelToken cancel;
    CompletionTracker completion(3);
    FailureCoordinator coordinator(*plan, slots, cancel, completion);

    CHECK(slots.slot(1).try_mark_queued());
    const auto outcome = coordinator.fail_before_start(
        1, std::make_exception_ptr(CustomError(9)), true);
    CHECK(outcome.failed);
    CHECK(outcome.run_completed);
    CHECK(cancel.cancelled());
    CHECK(slots.slot(0).committed_state() == NodeState::Cancelled);
    CHECK(slots.slot(1).committed_state() == NodeState::Failed);
    CHECK(slots.slot(1).error() != nullptr);
    CHECK(slots.slot(2).committed_state() == NodeState::Skipped);
    CHECK(slots.slot(2).root_cause() == 1);
}

TEST(failure_coordinator_skips_diamond_descendants_once) {
    // 0 -> {1, 2} -> 3; node 3 is reachable through two skipped parents.
    auto plan = make_plan({{}, {0}, {0}, {1, 2}});
    NodeSlotTable slots(*plan);
    CancelToken cancel;
    CompletionTracker completion(4);
    FailureCoordinator coordinator(*plan, slots, cancel, completion);

    CHECK(slots.slot(0).try_mark_queued());
    const auto outcome = coordinator.fail_before_start(
        0, std::make_exception_ptr(CustomError(5)), false);
    CHECK(outcome.failed);
    CHECK(outcome.run_completed);
    for (NodeId id = 1; id <= 3; ++id) {
        CHECK(slots.slot(id).committed_state() == NodeState::Skipped);
        CHECK(slots.slot(id).root_cause() == 0);
    }
}

TEST(failure_coordinator_propagates_committed_failure_then_cancels_unstarted) {
    // 0 -> 1 -> 2; node 1 has already committed Failed before propagation.
    auto plan = make_plan({{}, {0}, {1}});
    NodeSlotTable slots(*plan);
    CancelToken cancel;
    CompletionTracker completion(3);
    FailureCoordinator coordinator(*plan, slots, cancel, completion);

    CHECK(slots.slot(1).try_mark_queued());
    const auto now = NodeSlot::Clock::now();
    CHECK(slots.slot(1).try_mark_running(now, false));
    slots.slot(1).commit_failure(std::make_exception_ptr(CustomError(6)), now,
                                 false);

    CHECK(!coordinator.propagate_failure(1, false));
    CHECK(slots.slot(2).committed_state() == NodeState::Skipped);
    CHECK(slots.slot(2).root_cause() == 1);
    CHECK(slots.slot(0).committed_state() == NodeState::Pending);
    CHECK(!cancel.cancelled());

    CHECK(coordinator.cancel_unstarted());
    CHECK(cancel.cancelled());
    CHECK(slots.slot(0).committed_state() == NodeState::Cancelled);
}
