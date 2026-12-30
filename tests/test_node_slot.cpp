#include "test_harness.hpp"

#include "../src/plan.hpp"
#include "../src/runtime.hpp"

using namespace graph;
using namespace graph::detail;
using namespace test_support;
using namespace std::chrono_literals;

TEST(node_slot_commits_success_and_records_elapsed_time) {
    NodeSlot slot(0);
    CHECK(slot.try_mark_queued());

    const auto start = NodeSlot::Clock::time_point(100ns);
    const auto finish = NodeSlot::Clock::time_point(160ns);
    CHECK(slot.try_mark_running(start, true));
    CHECK(slot.committed_state() == NodeState::Running);
    CHECK(slot.start_time() == start);
    CHECK(!slot.is_terminal());

    slot.commit_success(finish, true);
    CHECK(slot.committed_state() == NodeState::Succeeded);
    CHECK(slot.callback_elapsed() == 60ns);
    CHECK(slot.is_terminal());
}

TEST(node_slot_records_failure_and_blocks_restart) {
    NodeSlot slot(0);
    CHECK(slot.try_mark_queued());
    CHECK(slot.try_mark_running(NodeSlot::Clock::time_point(100ns), true));

    slot.commit_failure(std::make_exception_ptr(std::runtime_error("boom")),
                        NodeSlot::Clock::time_point(130ns), true);

    CHECK(slot.committed_state() == NodeState::Failed);
    CHECK(slot.is_terminal());
    CHECK(slot.error() != nullptr);
    CHECK(slot.root_cause() == kInvalidNode);
    CHECK(slot.callback_elapsed() == 30ns);
    CHECK(!slot.try_mark_queued());
}

TEST(node_slot_failed_running_attempt_does_not_touch_timing) {
    NodeSlot slot(0);
    CHECK(slot.try_mark_queued());
    const auto first_start = NodeSlot::Clock::time_point(100ns);
    CHECK(slot.try_mark_running(first_start, true));
    const auto later_start = NodeSlot::Clock::time_point(200ns);
    CHECK(!slot.try_mark_running(later_start, true));
    CHECK(slot.committed_state() == NodeState::Running);
    CHECK(slot.start_time() == first_start);

    NodeSlot cancelled(0);
    CHECK(cancelled.try_mark_cancelled());
    CHECK(!cancelled.try_mark_running(later_start, true));
    CHECK(cancelled.committed_state() == NodeState::Cancelled);
    CHECK(cancelled.callback_elapsed() == 0ns);
}

TEST(node_slot_input_completion_is_one_shot) {
    NodeSlot input(0);
    CHECK(input.try_mark_input_succeeded());
    CHECK(input.committed_state() == NodeState::Succeeded);
    CHECK(!input.try_mark_input_succeeded());
    CHECK(!input.try_mark_cancelled());

    NodeSlot cancelled(0);
    CHECK(cancelled.try_mark_cancelled());
    CHECK(!cancelled.try_mark_input_succeeded());
    CHECK(cancelled.committed_state() == NodeState::Cancelled);
}

TEST(snapshot_elapsed_for_running_node_is_never_negative) {
    Plan plan;
    plan.nodes.resize(1);
    plan.exec_info.resize(1);
    plan.kinds.push_back(NodeKind::Compute);
    plan.locations.emplace_back();
    NodeSlotTable slots(plan);

    NodeSlot& slot = slots.slot(0);
    CHECK(slot.try_mark_queued());
    const auto started = NodeSlot::Clock::time_point(100ns);
    CHECK(slot.try_mark_running(started, true));

    RunOptions options;
    options.collect_timing = true;
    const ReportSnapshotInput before_start{
        plan,         slots,
        options,      NodeSlot::Clock::time_point(0ns),
        std::nullopt, NodeSlot::Clock::time_point(90ns)};
    const RunReport early = build_run_report(before_start);
    CHECK(early.nodes.size() == 1);
    CHECK(early.nodes[0].state == NodeState::Running);
    CHECK(early.nodes[0].node_elapsed == 0ns);

    const ReportSnapshotInput after_start{
        plan,         slots,
        options,      NodeSlot::Clock::time_point(0ns),
        std::nullopt, NodeSlot::Clock::time_point(160ns)};
    const RunReport later = build_run_report(after_start);
    CHECK(later.nodes[0].node_elapsed == 60ns);

    // A node can also finish after the snapshot timestamp was captured.
    slot.commit_success(NodeSlot::Clock::time_point(200ns), true);
    const ReportSnapshotInput finished_after_capture{
        plan,         slots,
        options,      NodeSlot::Clock::time_point(0ns),
        std::nullopt, NodeSlot::Clock::time_point(90ns)};
    const RunReport clamped = build_run_report(finished_after_capture);
    CHECK(clamped.nodes[0].state == NodeState::Succeeded);
    CHECK(clamped.nodes[0].node_elapsed == 90ns);
}

TEST(node_slot_terminal_transitions_keep_fields_consistent) {
    NodeSlot skipped(1);
    CHECK(skipped.try_mark_skipped(3));
    CHECK(skipped.committed_state() == NodeState::Skipped);
    CHECK(skipped.root_cause() == 3);
    CHECK(skipped.error() == nullptr);
    CHECK(!skipped.try_mark_skipped(4));
    CHECK(!skipped.try_mark_queued());
    CHECK(!skipped.try_mark_cancelled());

    NodeSlot cancelled(0);
    CHECK(cancelled.try_mark_cancelled());
    CHECK(cancelled.committed_state() == NodeState::Cancelled);
    CHECK(cancelled.root_cause() == kInvalidNode);
    CHECK(cancelled.error() == nullptr);
    CHECK(!cancelled.try_mark_running(NodeSlot::Clock::now(), false));
    CHECK(!cancelled.try_mark_cancelled());

    NodeSlot submit_failed(0);
    CHECK(submit_failed.try_mark_queued());
    CHECK(submit_failed.try_fail_before_start(
        std::make_exception_ptr(std::runtime_error("pool stopped"))));
    CHECK(submit_failed.committed_state() == NodeState::Failed);
    CHECK(submit_failed.error() != nullptr);
    CHECK(submit_failed.root_cause() == kInvalidNode);
    CHECK(!submit_failed.try_fail_before_start(nullptr));
}
