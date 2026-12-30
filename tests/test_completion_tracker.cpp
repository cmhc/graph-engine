#include "test_harness.hpp"

#include "../src/runtime.hpp"

using namespace graph;
using namespace graph::detail;
using namespace test_support;

namespace {

// Records every node individually (count = 1) and returns the id at which the
// tracker reported completion, or kInvalidNode if it never did.
NodeId complete_one_by_one(CompletionTracker& tracker, std::size_t node_count) {
    NodeId completed_at = kInvalidNode;
    for (std::size_t i = 0; i < node_count; ++i) {
        const NodeId id = static_cast<NodeId>(i);
        if (tracker.record_and_check_run_complete(1)) {
            CHECK(completed_at == kInvalidNode);
            completed_at = id;
        }
    }
    return completed_at;
}

} // namespace

TEST(completion_tracker_reports_completion_on_last_node) {
    for (const std::size_t n :
         {std::size_t{0}, std::size_t{1}, std::size_t{63}, std::size_t{64},
          std::size_t{65}, std::size_t{1024}, std::size_t{2049}}) {
        CompletionTracker tracker(n);
        const NodeId completed_at = complete_one_by_one(tracker, n);
        if (n == 0) {
            // An empty graph has no per-node completion event; RunState marks
            // it finished directly in start_scheduling().
            CHECK(completed_at == kInvalidNode);
        } else {
            CHECK(completed_at == static_cast<NodeId>(n - 1));
        }
    }
}

TEST(completion_tracker_ignores_zero_count_records) {
    CompletionTracker tracker(5);
    CHECK(!tracker.record_and_check_run_complete(0));
    const NodeId completed_at = complete_one_by_one(tracker, 5);
    CHECK(completed_at == 4);
    CHECK(!tracker.record_and_check_run_complete(0));
}

TEST(completion_tracker_batches_completions) {
    CompletionTracker tracker(1024);
    for (int i = 0; i < 31; ++i) {
        CHECK(!tracker.record_and_check_run_complete(32));
    }
    CHECK(tracker.record_and_check_run_complete(32));
    CHECK(!tracker.record_and_check_run_complete(0));
}
