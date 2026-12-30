#pragma once

#include "graph/detail/node_runtime.hpp"
#include "graph/report.hpp"
#include "graph/run_inputs.hpp"
#include "graph/types.hpp"
#include "plan.hpp"

#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace graph {
class ThreadPool;
}

namespace graph::detail {

// Cancellation flag shared between RunState and the RunContext handles passed
// to callbacks. Callbacks read the atomic flag without taking any lock.
class CancelToken {
public:
    const std::atomic<bool>* flag() const noexcept { return &flag_; }

    bool cancelled() const noexcept {
        return flag_.load(std::memory_order_acquire);
    }

    void request() noexcept { flag_.store(true, std::memory_order_release); }

private:
    std::atomic<bool> flag_{false};
};

// Short spin hint for scheduler and worker wait loops on the supported POSIX
// architectures.
inline void cpu_relax() noexcept {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#else
    std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
}

// Counts terminal nodes for one run and reports completion exactly once when
// the last expected node has been recorded. Callers batch several completions
// into one record to keep the atomic traffic low.
class CompletionTracker {
public:
    explicit CompletionTracker(std::size_t node_count) noexcept
        : target_(static_cast<std::uint32_t>(node_count)) {}

    CompletionTracker(const CompletionTracker&) = delete;
    CompletionTracker& operator=(const CompletionTracker&) = delete;

    // Records `count` newly terminal nodes. Returns true exactly once: for
    // the call that records the last expected node. A zero count records
    // nothing and always returns false.
    bool record_and_check_run_complete(std::uint32_t count) noexcept {
        if (count == 0) {
            return false;
        }
        const std::uint32_t now = count_.fetch_add(count,
                                                   std::memory_order_acq_rel) +
                                  count;
        assert(now <= target_);
        if (now >= target_ &&
            !completed_.exchange(true, std::memory_order_acq_rel)) {
            return true;
        }
        return false;
    }

private:
    std::atomic<std::uint32_t> count_{0};
    std::uint32_t target_ = 0;
    std::atomic<bool> completed_{false};
};

struct Plan;

// Compact per-node runtime slot. State transitions are lock-free: the hot
// scheduler path only touches the atomic state and dependency counter; failure
// fields are written by the node owner before the release-store of its final
// state and read by other threads only after an acquire-load of that state.
// Callback outputs live in OutputStorage, not in the slot; external input
// ports keep their immutable shared value here. The layout fits one 64-byte
// cache line per node.
class alignas(64) NodeSlot {
public:
    using Clock = std::chrono::steady_clock;

    explicit NodeSlot(std::uint32_t dependency_count = 0) noexcept
        : remaining_deps_(dependency_count) {}

    NodeSlot(const NodeSlot&) = delete;
    NodeSlot& operator=(const NodeSlot&) = delete;

    // Reads a committed state, waiting out the tiny internal transition
    // window used while publishing failure fields or starting a node. The
    // transient value is never exposed to callers.
    NodeState committed_state() const noexcept {
        for (int spin = 0;; ++spin) {
            const NodeState s = state_.load(std::memory_order_acquire);
            if (s != kTransitioning) {
                return s;
            }
            wait_for_transition(spin);
        }
    }

    const std::shared_ptr<const void>& input_value() const noexcept {
        return input_value_;
    }
    std::exception_ptr error() const noexcept { return error_; }
    NodeId root_cause() const noexcept { return root_cause_; }
    Clock::time_point start_time() const noexcept { return start_; }
    std::chrono::nanoseconds callback_elapsed() const noexcept {
        return callback_elapsed_;
    }

    bool is_terminal() const noexcept {
        const NodeState s = state_.load(std::memory_order_acquire);
        return s == NodeState::Succeeded || s == NodeState::Failed ||
               s == NodeState::Skipped || s == NodeState::Cancelled;
    }

    // ---- Pre-run setup (single-threaded before start_scheduling()) ---------

    void set_input_value(std::shared_ptr<const void> value) noexcept {
        input_value_ = std::move(value);
    }

    // ---- Scheduler transitions ---------------------------------------------

    // Pre-completes an external input port in start_scheduling(), before any
    // successor is submitted to the pool. Returns false if the slot was
    // already moved to another state, so callers never overwrite or double
    // count a terminal node.
    bool try_mark_input_succeeded() noexcept {
        NodeState expected = NodeState::Pending;
        return state_.compare_exchange_strong(expected, NodeState::Succeeded,
                                              std::memory_order_acq_rel,
                                              std::memory_order_acquire);
    }

    bool try_mark_queued() noexcept {
        NodeState expected = NodeState::Pending;
        return state_.compare_exchange_strong(expected, NodeState::Queued,
                                              std::memory_order_acq_rel,
                                              std::memory_order_acquire);
    }

    bool try_mark_running(Clock::time_point now, bool collect_timing) noexcept {
        return try_mark_running_from(NodeState::Queued, now, collect_timing);
    }

    // Pending -> Running for a direct continuation: the node became ready on
    // this worker and is run without first passing through the queued state.
    bool try_mark_running_from_pending(Clock::time_point now,
                                       bool collect_timing) noexcept {
        return try_mark_running_from(NodeState::Pending, now, collect_timing);
    }

    // Running -> Succeeded. Output data lives in the per-run output arena; the
    // release store publishes it together with the recorded timing fields to
    // readers that acquire-load the state.
    void commit_success(Clock::time_point now, bool collect_timing) noexcept {
        if (collect_timing) {
            callback_elapsed_ = now - start_;
        }
        state_.store(NodeState::Succeeded, std::memory_order_release);
    }

    // Running -> Failed after the callback threw.
    void commit_failure(std::exception_ptr error, Clock::time_point now,
                        bool collect_timing) noexcept {
        root_cause_ = kInvalidNode;
        error_ = std::move(error);
        if (collect_timing) {
            callback_elapsed_ = now - start_;
        }
        state_.store(NodeState::Failed, std::memory_order_release);
    }

    bool try_fail_before_start(std::exception_ptr error) noexcept {
        NodeState expected = NodeState::Queued;
        if (!state_.compare_exchange_strong(expected, kTransitioning,
                                            std::memory_order_acq_rel,
                                            std::memory_order_acquire)) {
            return false;
        }
        root_cause_ = kInvalidNode;
        error_ = std::move(error);
        state_.store(NodeState::Failed, std::memory_order_release);
        return true;
    }

    // Pending/Queued -> Skipped because an ancestor failed. Returns true only
    // for the caller that performed the transition.
    bool try_mark_skipped(NodeId root) noexcept {
        if (!claim_unstarted()) {
            return false;
        }
        root_cause_ = root;
        error_ = nullptr;
        state_.store(NodeState::Skipped, std::memory_order_release);
        return true;
    }

    // Pending/Queued -> Cancelled because the run was cancelled or FailFast.
    // No payload fields change on this transition, so a direct CAS avoids the
    // transient kTransitioning state and halves the atomic operations.
    bool try_mark_cancelled() noexcept {
        NodeState expected = state_.load(std::memory_order_acquire);
        while (expected == NodeState::Pending ||
               expected == NodeState::Queued) {
            if (state_.compare_exchange_weak(expected, NodeState::Cancelled,
                                             std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
                return true;
            }
        }
        return false;
    }

    bool release_dependency_and_check_last() noexcept {
        return remaining_deps_.fetch_sub(1, std::memory_order_acq_rel) == 1;
    }

private:
    // Internal transient state used while publishing extra fields (start time
    // or failure payload) before a real state becomes observable. Never
    // returned by committed_state().
    static constexpr NodeState kTransitioning = static_cast<NodeState>(0xFF);

    // Transitions `expected_state` -> Running through kTransitioning so the
    // winning caller publishes start_ before Running becomes observable; a
    // failed attempt never writes timing fields.
    bool try_mark_running_from(NodeState expected_state, Clock::time_point now,
                               bool collect_timing) noexcept {
        NodeState expected = expected_state;
        if (!state_.compare_exchange_strong(expected, kTransitioning,
                                            std::memory_order_acq_rel,
                                            std::memory_order_acquire)) {
            return false;
        }
        if (collect_timing) {
            start_ = now;
        }
        state_.store(NodeState::Running, std::memory_order_release);
        return true;
    }

    static constexpr int kTransitionSpinLimit = 64;

    static void wait_for_transition(int spin) noexcept {
        if (spin < kTransitionSpinLimit) {
            cpu_relax();
        } else {
            std::this_thread::yield();
        }
    }

    bool claim_unstarted() noexcept {
        for (int spin = 0;; ++spin) {
            NodeState current = state_.load(std::memory_order_acquire);
            if (current == kTransitioning) {
                wait_for_transition(spin);
                continue;
            }
            if (current != NodeState::Pending && current != NodeState::Queued) {
                return false;
            }
            if (state_.compare_exchange_weak(current, kTransitioning,
                                             std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
                return true;
            }
        }
    }

    std::atomic<NodeState> state_{NodeState::Pending};

    std::atomic<std::uint32_t> remaining_deps_;

    NodeId root_cause_ = kInvalidNode;
    std::exception_ptr error_;
    std::shared_ptr<const void> input_value_;

    Clock::time_point start_{};
    std::chrono::nanoseconds callback_elapsed_{};
};

static_assert(sizeof(NodeSlot) == 64, "NodeSlot should fit in one cache line");

class NodeSlotTable {
public:
    explicit NodeSlotTable(const Plan& plan);
    ~NodeSlotTable();

    NodeSlotTable(const NodeSlotTable&) = delete;
    NodeSlotTable& operator=(const NodeSlotTable&) = delete;

    NodeSlot& slot(NodeId id) noexcept { return slots_[id]; }
    const NodeSlot& slot(NodeId id) const noexcept { return slots_[id]; }

private:
    NodeSlot* slots_ = nullptr;
    void* heap_storage_ = nullptr;
    std::size_t size_ = 0;
};

// Per-run output arena. All callback outputs live in one contiguous buffer;
// Run::share() aliases this storage's shared ownership instead of allocating a
// control block per node output. Small graphs fit entirely in an inline buffer
// so a run needs no output heap allocation at all.
class OutputStorage {
public:
    explicit OutputStorage(std::shared_ptr<const OutputLayout> layout)
        : layout_(std::move(layout)) {
        alignment_ = layout_->alignment == 0 ? 1 : layout_->alignment;
        if (layout_->has_nontrivial_outputs) {
            const std::size_t nodes = layout_->node_count;
            if (nodes <= kInlineNodes) {
                flags_ = inline_flags_;
                for (std::size_t i = 0; i < nodes; ++i) {
                    inline_flags_[i] = 0;
                }
            } else {
                constructed_.assign(nodes, 0);
                flags_ = constructed_.data();
            }
        }

        if (layout_->total_bytes != 0) {
            if (layout_->total_bytes <= kInlineBytes &&
                alignment_ <= alignof(std::max_align_t)) {
                buffer_ = inline_buffer_;
                use_inline_ = true;
            } else if (alignment_ <= __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
                buffer_ = static_cast<std::byte*>(
                    ::operator new(layout_->total_bytes));
            } else {
                aligned_ = true;
                buffer_ = static_cast<std::byte*>(::operator new(
                    layout_->total_bytes, std::align_val_t{alignment_}));
            }
        }
    }

    ~OutputStorage() {
        if (buffer_ != nullptr) {
            if (flags_ != nullptr) {
                for (const OutputEntry& entry : layout_->entries) {
                    if (entry.destroy != nullptr &&
                        flags_[entry.node_id] != 0) {
                        entry.destroy(buffer_ + entry.offset);
                    }
                }
            }
            if (!use_inline_) {
                if (aligned_) {
                    ::operator delete(buffer_, std::align_val_t{alignment_});
                } else {
                    ::operator delete(buffer_);
                }
            }
        }
    }

    OutputStorage(const OutputStorage&) = delete;
    OutputStorage& operator=(const OutputStorage&) = delete;

    std::byte* data() noexcept { return buffer_; }

    void mark_constructed(NodeId node) noexcept {
        if (flags_ != nullptr) {
            flags_[node] = 1;
        }
    }

private:
    static constexpr std::size_t kInlineNodes = 16;
    static constexpr std::size_t kInlineBytes = 128;

    std::shared_ptr<const OutputLayout> layout_;
    std::vector<std::uint8_t> constructed_;
    alignas(std::max_align_t) std::byte inline_buffer_[kInlineBytes]{};
    std::uint8_t inline_flags_[kInlineNodes]{};
    std::uint8_t* flags_ = nullptr;
    std::byte* buffer_ = nullptr;
    std::size_t alignment_ = 1;
    bool aligned_ = false;
    bool use_inline_ = false;
};

class NodeSlot;

// Blocking wait coordination for one RunState. Nodes carry their own terminal
// state; this class only parks and wakes threads waiting for a node or for the
// whole run to finish.
//
// Notification protocol: the notifier publishes the terminal state, then
// executes a seq_cst fence before checking its waiter counter; a waiter
// increments its counter, executes a seq_cst fence, then rechecks the
// terminal state. This symmetric Dekker handshake prevents the store-load
// lost-wakeup on weakly ordered CPUs without putting the notifier's common
// no-waiter path behind a mutex.
class RunWaiters {
public:
    void wait_for_terminal(const NodeSlot& node) const;

    void wait_until_done(const std::atomic<std::int64_t>& end_time_ns) const;

    // Called after publishing one or more terminal node states.
    // noexcept for the scheduler's atomic transition paths; a std::mutex lock
    // failure (std::system_error) is not recoverable and terminates.
    void notify_node_waiters() noexcept;

    // Called after publishing the run's end time. Same lock-failure contract
    // as notify_node_waiters().
    void notify_done_waiters() noexcept;

private:
    mutable std::mutex mutex_;
    mutable std::condition_variable node_cv_;
    mutable std::condition_variable done_cv_;
    mutable std::atomic<std::size_t> node_waiters_{0};
    mutable std::atomic<std::size_t> done_waiters_{0};
};

struct Plan;
class NodeSlotTable;
class RunWaiters;
class OutputStorage;

// External output access for one run: validates handles, waits for a node's
// terminal state and maps Failed/Skipped/Cancelled nodes to their exceptions.
// Read-only with respect to scheduler state; safe to call from any thread.
class RunResultAccess {
public:
    RunResultAccess(const Plan& plan, const NodeSlotTable& slots,
                    const RunWaiters& waiters,
                    const std::shared_ptr<OutputStorage>& storage,
                    std::size_t node_count) noexcept;

    RunResultAccess(const RunResultAccess&) = delete;
    RunResultAccess& operator=(const RunResultAccess&) = delete;

    // Registered once during RunState construction, before the Run is exposed.
    void set_outputs(const void* const* outputs) noexcept {
        outputs_ = outputs;
    }

    const void* wait_for_borrowed_output(GraphId graph, NodeId id) const;
    std::shared_ptr<const void> wait_for_shared_output(GraphId graph,
                                                       NodeId id) const;

private:
    void validate_readable_output(GraphId graph, NodeId id) const;
    const void* wait_for_output_address(GraphId graph, NodeId id) const;

    const Plan& plan_;
    const NodeSlotTable& slots_;
    const RunWaiters& waiters_;
    const std::shared_ptr<OutputStorage>& storage_;
    const void* const* outputs_ = nullptr;
    std::size_t node_count_ = 0;
};

struct Plan;
class NodeSlotTable;
class CancelToken;
class CompletionTracker;

// Serializes the cold failure/cancellation paths of one run: marking a node
// failed before start, skipping descendants, cancelling unstarted nodes and
// recording the resulting terminal transitions. Hot scheduling paths never
// take its mutex; they only drive atomic NodeSlot transitions.
class FailureCoordinator {
public:
    struct FailureOutcome {
        bool failed = false;
        bool run_completed = false;
    };

    // Reserves the skip stack and is therefore not noexcept (may throw
    // std::bad_alloc while constructing the RunState).
    FailureCoordinator(const Plan& plan, NodeSlotTable& slots,
                       CancelToken& cancel, CompletionTracker& completion);

    FailureCoordinator(const FailureCoordinator&) = delete;
    FailureCoordinator& operator=(const FailureCoordinator&) = delete;

    FailureOutcome fail_before_start(NodeId id, std::exception_ptr error,
                                     bool fail_fast) noexcept;

    // Propagates a failure whose Failed state has already been committed.
    // Returns true when this call recorded the last terminal node and the run
    // is now complete.
    //
    // The remaining methods are noexcept because the scheduler transitions
    // calling them are noexcept. A std::mutex lock failure (std::system_error)
    // is not recoverable here and terminates.
    bool propagate_failure(NodeId id, bool fail_fast) noexcept;

    // Requests cancellation and cancels every unstarted node. Returns true
    // when this call recorded the last terminal node and the run is complete.
    bool cancel_unstarted() noexcept;

private:
    bool record_terminal_node(NodeId id) noexcept;
    bool complete_failure_locked(NodeId id, bool fail_fast) noexcept;
    bool skip_descendants_locked(NodeId root) noexcept;
    bool cancel_unstarted_locked() noexcept;

    const Plan& plan_;
    NodeSlotTable& slots_;
    CancelToken& cancel_;
    CompletionTracker& completion_;
    std::mutex mutex_;
    std::vector<NodeId> skip_stack_;
};

class RunState;

// Scheduling and execution engine for one RunState. Translates ready nodes
// into pool jobs (or direct continuations), runs callbacks, batches terminal
// completion counts and propagates submission failures. Owned by RunState as
// an implementation detail; hot-path state transitions still live in NodeSlot
// atomics.
class RunScheduler {
public:
    explicit RunScheduler(RunState& owner);

    RunScheduler(const RunScheduler&) = delete;
    RunScheduler& operator=(const RunScheduler&) = delete;

    void start_scheduling();

private:
    void execute_node(NodeId id);
    void execute_batch(const NodeId* ids, std::size_t count);
    void schedule_node(NodeId id) noexcept;
    void submit_ready_batch(const NodeId* ids, std::size_t count) noexcept;
    void handle_submit_failure(NodeId id, std::exception_ptr error) noexcept;

    // Releases dependency counters after `id` succeeded. Other newly ready
    // nodes are submitted to the pool in batches; when exactly one node is
    // picked for direct execution it is returned still Pending and the caller
    // must start it (kInvalidNode means nothing was picked or it was already
    // submitted).
    NodeId release_successors_and_pick_direct_continuation(NodeId id);
    NodeId publish_success_and_continue(NodeId id);

    static constexpr std::size_t kInlineBatchIds = 16;
    std::array<NodeId, kInlineBatchIds> inline_batch_ids_{};
    std::unique_ptr<NodeId[]> heap_batch_ids_;
    NodeId* batch_ids_ = nullptr;
    std::atomic<std::size_t> next_batch_offset_{0};
    RunState& owner_;
};

struct Plan;
class NodeSlotTable;

// Everything report construction needs, grouped so the caller passes one value
// instead of a long parameter list and a separate finished flag.
struct ReportSnapshotInput {
    const Plan& plan;
    const NodeSlotTable& slots;
    const RunOptions& options;
    std::chrono::steady_clock::time_point start_time;
    std::optional<std::chrono::steady_clock::time_point> end_time;
    std::chrono::steady_clock::time_point now;
};

// Builds a RunReport snapshot from immutable plan metadata and current runtime
// state. Safe to call concurrently with running nodes: node states are read
// with acquire loads and output values are never inspected here.
RunReport build_run_report(const ReportSnapshotInput& input);

struct Plan;
class OutputStorage;

// Per-run lifecycle and coordination facade. RunScheduler drives scheduling
// and execution, FailureCoordinator owns the cold failure/cancellation mutex,
// RunResultAccess handles external output waits, and RunWaiters owns the
// run-level condition variables.
class RunState final {
public:
    using Clock = std::chrono::steady_clock;

    // Validates RunInputs, creates runtime state, applies bindings and begins
    // scheduling. Throws InputError / WrongGraphError before allocating runtime
    // state or scheduling any node.
    static std::shared_ptr<RunState> start(std::shared_ptr<const Plan> plan,
                                           std::shared_ptr<ThreadPool> pool,
                                           RunOptions options,
                                           RunInputs inputs);

    // ---- Called by Run on arbitrary external threads -----------------------

    const void* wait_for_borrowed_output(GraphId graph, NodeId id) const;
    std::shared_ptr<const void> wait_for_shared_output(GraphId graph,
                                                       NodeId id) const;
    void request_cancel() noexcept;
    bool done() const noexcept;
    void wait_until_done() const;
    RunReport wait_for_report() const;
    RunReport snapshot_report() const;

private:
    // Internal; construct through start() so validation, allocation and
    // scheduling always happen in that order.
    RunState(std::shared_ptr<const Plan> plan, std::shared_ptr<ThreadPool> pool,
             RunOptions options, RunInputs inputs);

    void initialize_outputs_and_runtime_view();
    static std::int64_t now_ns() noexcept;
    void complete_failure(NodeId id, std::exception_ptr error);

    void record_terminal_count(std::uint32_t count) noexcept;
    void record_terminal_node(NodeId) noexcept { record_terminal_count(1); }
    void mark_run_finished() noexcept;

    NodeSlot& slot(NodeId id) noexcept { return slots_.slot(id); }

    friend class NodeRuntimeView;
    friend class RunScheduler;

    std::shared_ptr<const Plan> plan_;
    std::shared_ptr<ThreadPool> pool_;
    RunOptions options_;
    std::shared_ptr<OutputStorage> storage_;
    NodeSlotTable slots_;
    NodeRuntimeView runtime_view_;
    std::weak_ptr<RunState> self_weak_;
    std::size_t node_count_ = 0;
    bool has_nontrivial_outputs_ = false;

    // Per-run contiguous pointers to each node's readable output (callback
    // arena slot or external input value).
    std::unique_ptr<const void*[]> outputs_table_;
    const void** outputs_ = nullptr;

    CompletionTracker completion_;

    RunWaiters waiters_;

    std::atomic<std::int64_t> start_time_ns_{0};
    alignas(64) std::atomic<std::int64_t> end_time_ns_{-1};
    alignas(64) CancelToken cancel_;
    FailureCoordinator failures_;
    RunResultAccess results_;
    RunScheduler scheduler_;
};

} // namespace graph::detail
