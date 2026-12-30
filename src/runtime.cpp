#include "graph/errors.hpp"
#include "graph/run.hpp"
#include "runtime.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>

namespace graph::detail {

FailureCoordinator::FailureCoordinator(const Plan& plan, NodeSlotTable& slots,
                                       CancelToken& cancel,
                                       CompletionTracker& completion)
    : plan_(plan),
      slots_(slots),
      cancel_(cancel),
      completion_(completion) {
    // Failure propagation runs in noexcept scheduler paths. Each edge is
    // pushed at most once, so reserving the edge count keeps skip_stack_
    // allocation-free for the lifetime of the run.
    skip_stack_.reserve(plan.successors.size());
}

FailureCoordinator::FailureOutcome FailureCoordinator::fail_before_start(
    NodeId id, std::exception_ptr error, bool fail_fast) noexcept {
    FailureOutcome outcome;
    std::lock_guard<std::mutex> lock(mutex_);
    if (slots_.slot(id).try_fail_before_start(std::move(error))) {
        outcome.failed = true;
        outcome.run_completed = complete_failure_locked(id, fail_fast);
    }
    return outcome;
}

bool FailureCoordinator::propagate_failure(NodeId id, bool fail_fast) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return complete_failure_locked(id, fail_fast);
}

bool FailureCoordinator::cancel_unstarted() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    cancel_.request();
    return cancel_unstarted_locked();
}

bool FailureCoordinator::complete_failure_locked(NodeId id,
                                                 bool fail_fast) noexcept {
    if (fail_fast) {
        cancel_.request();
    }
    bool completed = record_terminal_node(id);
    completed = skip_descendants_locked(id) || completed;
    if (fail_fast) {
        completed = cancel_unstarted_locked() || completed;
    }
    return completed;
}

bool FailureCoordinator::record_terminal_node(NodeId) noexcept {
    return completion_.record_and_check_run_complete(1);
}

bool FailureCoordinator::skip_descendants_locked(NodeId root) noexcept {
    skip_stack_.clear();
    auto push_downstream = [&](NodeId parent) {
        const NodeExecInfo& info = plan_.exec_info[parent];
        const NodeId* children = plan_.successors.data() + info.successor_begin;
        for (std::uint32_t i = 0; i < info.successor_count; ++i) {
            skip_stack_.push_back(children[i]);
        }
    };

    bool completed = false;
    push_downstream(root);
    while (!skip_stack_.empty()) {
        const NodeId current = skip_stack_.back();
        skip_stack_.pop_back();
        if (slots_.slot(current).try_mark_skipped(root)) {
            completed = record_terminal_node(current) || completed;
            push_downstream(current);
        }
    }
    return completed;
}

bool FailureCoordinator::cancel_unstarted_locked() noexcept {
    bool completed = false;
    const NodeId node_count = static_cast<NodeId>(plan_.nodes.size());
    for (NodeId i = 0; i < node_count; ++i) {
        if (slots_.slot(i).try_mark_cancelled()) {
            completed = record_terminal_node(i) || completed;
        }
    }
    return completed;
}

} // namespace graph::detail

namespace graph::detail {
namespace {

template <class Rep, class Period>
std::chrono::nanoseconds non_negative(
    std::chrono::duration<Rep, Period> duration) {
    return duration > std::chrono::duration<Rep, Period>::zero()
               ? std::chrono::duration_cast<std::chrono::nanoseconds>(duration)
               : std::chrono::nanoseconds::zero();
}

} // namespace

RunReport build_run_report(const ReportSnapshotInput& input) {
    RunReport report;
    const std::size_t n = input.plan.nodes.size();
    report.nodes.reserve(n);
    const NodeKind* kinds = input.plan.kinds.data();
    const std::source_location* locations = input.plan.locations.data();
    const bool timing = input.options.collect_timing;
    const auto total_duration = (input.end_time ? *input.end_time : input.now) -
                                input.start_time;
    const std::chrono::nanoseconds total_elapsed = non_negative(total_duration);

    for (std::size_t i = 0; i < n; ++i) {
        const NodeSlot& slot = input.slots.slot(static_cast<NodeId>(i));
        const NodeState state = slot.committed_state();
        report.nodes.emplace_back();
        NodeReport& entry = report.nodes.back();
        entry.id = static_cast<NodeId>(i);
        entry.kind = kinds[i];
        entry.location = locations[i];
        entry.state = state;
        if (state == NodeState::Failed) {
            entry.error = slot.error();
        } else if (state == NodeState::Skipped) {
            entry.root_cause = slot.root_cause();
        }
        if (timing) {
            if (state == NodeState::Running) {
                // A snapshot captures timestamps before walking the slots, so
                // a node may legitimately start after `input.now` and finish
                // after `input.now` while this loop is running. Clamp both
                // edges so a snapshot never reports negative or inverted
                // elapsed values.
                const auto started = slot.start_time();
                entry.node_elapsed = std::min(non_negative(input.now - started),
                                              total_elapsed);
            } else if (state == NodeState::Succeeded ||
                       state == NodeState::Failed) {
                const auto elapsed = std::chrono::duration_cast<
                    std::chrono::nanoseconds>(slot.callback_elapsed());
                entry.node_elapsed = std::min(non_negative(elapsed),
                                              total_elapsed);
            }
        }
    }

    if (timing) {
        report.total_elapsed = total_elapsed;
    }
    return report;
}

} // namespace graph::detail

namespace graph::detail {

RunResultAccess::RunResultAccess(const Plan& plan, const NodeSlotTable& slots,
                                 const RunWaiters& waiters,
                                 const std::shared_ptr<OutputStorage>& storage,
                                 std::size_t node_count) noexcept
    : plan_(plan),
      slots_(slots),
      waiters_(waiters),
      storage_(storage),
      node_count_(node_count) {}

void RunResultAccess::validate_readable_output(GraphId graph, NodeId id) const {
    if (graph != plan_.graph_id) {
        throw WrongGraphError(
            "graph: output handle belongs to a different graph");
    }
    if (static_cast<std::size_t>(id) >= node_count_ ||
        !plan_.nodes[id].has_readable_output) {
        throw WrongGraphError(
            "graph: output handle does not reference readable data");
    }
}

const void* RunResultAccess::wait_for_output_address(GraphId graph,
                                                     NodeId id) const {
    validate_readable_output(graph, id);
    const NodeSlot& node = slots_.slot(id);
    if (!node.is_terminal()) {
        waiters_.wait_for_terminal(node);
    }
    switch (node.committed_state()) {
        case NodeState::Succeeded:
            return outputs_[id];
        case NodeState::Failed:
            std::rethrow_exception(node.error());
        case NodeState::Skipped: {
            const NodeId root = node.root_cause();
            std::exception_ptr root_error = slots_.slot(root).error();
            throw UpstreamFailed(root, root_error);
        }
        case NodeState::Cancelled:
            throw RunCancelled(id);
        default:
            throw std::logic_error("graph: output slot is not available");
    }
}

const void* RunResultAccess::wait_for_borrowed_output(GraphId graph,
                                                      NodeId id) const {
    const void* value = wait_for_output_address(graph, id);
    if (value == nullptr) {
        throw std::logic_error("graph: output slot is not available");
    }
    return value;
}

std::shared_ptr<const void> RunResultAccess::wait_for_shared_output(
    GraphId graph, NodeId id) const {
    const void* raw = wait_for_output_address(graph, id);
    if (plan_.kinds[id] == NodeKind::Input) {
        const std::shared_ptr<const void>& owned = slots_.slot(id)
                                                       .input_value();
        if (!owned) {
            throw std::logic_error("graph: output slot is not available");
        }
        return owned;
    }
    if (raw == nullptr) {
        throw std::logic_error("graph: output slot is not available");
    }
    return std::shared_ptr<const void>(storage_, raw);
}

} // namespace graph::detail

namespace graph::detail {
namespace {

constexpr int kDoneSpinIterations = 512;

} // namespace

void RunWaiters::wait_for_terminal(const NodeSlot& node) const {
    std::unique_lock<std::mutex> lock(mutex_);
    if (node.is_terminal()) {
        return;
    }
    node_waiters_.fetch_add(1, std::memory_order_acq_rel);
    // Pairs with the notifier's fence between its terminal store and waiter
    // count load; the predicate below runs after this fence.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    node_cv_.wait(lock, [&node] { return node.is_terminal(); });
    node_waiters_.fetch_sub(1, std::memory_order_relaxed);
}

void RunWaiters::wait_until_done(
    const std::atomic<std::int64_t>& end_time_ns) const {
    for (int spin = 0; spin < kDoneSpinIterations; ++spin) {
        if (end_time_ns.load(std::memory_order_acquire) >= 0) {
            return;
        }
        cpu_relax();
    }
    std::unique_lock<std::mutex> lock(mutex_);
    if (end_time_ns.load(std::memory_order_acquire) >= 0) {
        return;
    }
    done_waiters_.fetch_add(1, std::memory_order_acq_rel);
    // See wait_for_terminal(): order the waiter registration before checking
    // the end time inside the condition-variable predicate.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    done_cv_.wait(lock, [&end_time_ns] {
        return end_time_ns.load(std::memory_order_acquire) >= 0;
    });
    done_waiters_.fetch_sub(1, std::memory_order_relaxed);
}

void RunWaiters::notify_node_waiters() noexcept {
    // Orders the caller's preceding terminal-state stores before the waiter
    // count load, pairing with the fence in wait_for_terminal().
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (node_waiters_.load(std::memory_order_acquire) != 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        node_cv_.notify_all();
    }
}

void RunWaiters::notify_done_waiters() noexcept {
    // Orders the caller's preceding end-time publication before the waiter
    // count load, pairing with the fence in wait_until_done().
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (done_waiters_.load(std::memory_order_acquire) != 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        done_cv_.notify_all();
    }
}

} // namespace graph::detail

namespace graph::detail {

NodeSlotTable::NodeSlotTable(const Plan& plan) {
    size_ = plan.nodes.size();
    if (size_ == 0) {
        return;
    }
    heap_storage_ = ::operator new(size_ * sizeof(NodeSlot),
                                   std::align_val_t{alignof(NodeSlot)});
    slots_ = static_cast<NodeSlot*>(heap_storage_);
    const NodeExecInfo* exec_info = plan.exec_info.data();
    for (NodeId i = 0; i < size_; ++i) {
        ::new (static_cast<void*>(slots_ + i))
            NodeSlot(exec_info[i].upstream_count);
    }
}

NodeSlotTable::~NodeSlotTable() {
    for (std::size_t i = 0; i < size_; ++i) {
        slots_[i].~NodeSlot();
    }
    if (heap_storage_ != nullptr) {
        ::operator delete(heap_storage_, std::align_val_t{alignof(NodeSlot)});
    }
}

void NodeRuntimeView::collect_inputs(NodeId self, const void** out) const {
    const NodeExecInfo& info = exec_info_[self];
    const NodeId* upstreams = upstreams_ + info.upstream_begin;
    for (std::uint32_t i = 0; i < info.upstream_count; ++i) {
        out[i] = outputs_[upstreams[i]];
    }
}

RunContext NodeRuntimeView::context(NodeId self) const noexcept {
    const Plan& plan = *state_->plan_;
    return RunContext(state_->cancel_.flag(), self, plan.kinds[self],
                      plan.locations[self]);
}

namespace {

RunState::Clock::time_point from_ns(std::int64_t ns) noexcept {
    return RunState::Clock::time_point(
        std::chrono::duration_cast<RunState::Clock::duration>(
            std::chrono::nanoseconds(ns)));
}

} // namespace

std::int64_t RunState::now_ns() noexcept {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(RunState::Clock::now().time_since_epoch())
        .count();
}

std::shared_ptr<RunState> RunState::start(std::shared_ptr<const Plan> plan,
                                          std::shared_ptr<ThreadPool> pool,
                                          RunOptions options,
                                          RunInputs inputs) {
    InputBinder::validate(*plan, inputs);
    std::shared_ptr<RunState> state(new RunState(
        std::move(plan), std::move(pool), options, std::move(inputs)));
    state->self_weak_ = state;
    state->scheduler_.start_scheduling();
    return state;
}

RunState::RunState(std::shared_ptr<const Plan> plan,
                   std::shared_ptr<ThreadPool> pool, RunOptions options,
                   RunInputs inputs)
    : plan_(std::move(plan)),
      pool_(std::move(pool)),
      options_(options),
      storage_(std::make_shared<OutputStorage>(plan_->output_layout)),
      slots_(*plan_),
      node_count_(plan_->nodes.size()),
      has_nontrivial_outputs_(plan_->output_layout->has_nontrivial_outputs),
      completion_(plan_->nodes.size()),
      failures_(*plan_, slots_, cancel_, completion_),
      results_(*plan_, slots_, waiters_, storage_, plan_->nodes.size()),
      scheduler_(*this) {
    InputBinder::apply_defaults(slots_, *plan_);
    InputBinder::apply_overrides(slots_, std::move(inputs));
    initialize_outputs_and_runtime_view();
}

void RunState::initialize_outputs_and_runtime_view() {
    if (node_count_ != 0) {
        outputs_table_ = std::unique_ptr<const void*[]>(
            new const void*[node_count_]);
        outputs_ = outputs_table_.get();
    }
    const std::uint64_t* output_offsets = plan_->output_offsets.data();
    std::byte* arena = storage_->data();
    for (NodeId i = 0; i < node_count_; ++i) {
        outputs_[i] = output_offsets[i] != kNoOutputOffset
                          ? arena + output_offsets[i]
                          : nullptr;
    }
    for (NodeId id : plan_->input_nodes) {
        // Inputs were validated in start() and defaults/bindings were applied
        // before this table is built, so each input already owns its value.
        outputs_[id] = slots_.slot(id).input_value().get();
    }

    runtime_view_.exec_info_ = plan_->exec_info.data();
    runtime_view_.upstreams_ = plan_->upstreams.data();
    runtime_view_.outputs_ = outputs_;
    runtime_view_.arena_ = arena;
    runtime_view_.output_offsets_ = output_offsets;
    runtime_view_.state_ = this;
    results_.set_outputs(outputs_);
}

void RunState::complete_failure(NodeId id, std::exception_ptr error) {
    NodeSlot& node = slots_.slot(id);
    const Clock::time_point now = options_.collect_timing ? Clock::now()
                                                          : Clock::time_point{};
    node.commit_failure(std::move(error), now, options_.collect_timing);

    const bool fail_fast = options_.failure_policy == FailurePolicy::FailFast;
    if (failures_.propagate_failure(id, fail_fast)) {
        mark_run_finished();
    }
    // Wake waiters for this failed node and for any descendants that were
    // skipped or cancelled by the failure policy.
    waiters_.notify_node_waiters();
}

void RunState::record_terminal_count(std::uint32_t count) noexcept {
    if (completion_.record_and_check_run_complete(count)) {
        mark_run_finished();
    }
}

void RunState::mark_run_finished() noexcept {
    if (end_time_ns_.load(std::memory_order_relaxed) >= 0) {
        return;
    }
    std::int64_t expected = -1;
    const std::int64_t now = RunState::now_ns();
    if (end_time_ns_.compare_exchange_strong(expected, now,
                                             std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
        waiters_.notify_done_waiters();
    }
}

void RunState::request_cancel() noexcept {
    if (end_time_ns_.load(std::memory_order_acquire) >= 0) {
        return;
    }
    if (failures_.cancel_unstarted()) {
        mark_run_finished();
    }
    waiters_.notify_node_waiters();
}

bool RunState::done() const noexcept {
    return end_time_ns_.load(std::memory_order_acquire) >= 0;
}

void RunState::wait_until_done() const {
    waiters_.wait_until_done(end_time_ns_);
}

RunReport RunState::wait_for_report() const {
    wait_until_done();
    return snapshot_report();
}

RunReport RunState::snapshot_report() const {
    const std::int64_t start = start_time_ns_.load(std::memory_order_acquire);
    const std::int64_t end = end_time_ns_.load(std::memory_order_acquire);
    const Clock::time_point now = Clock::now();
    return build_run_report(ReportSnapshotInput{
        *plan_, slots_, options_, from_ns(start),
        end >= 0 ? std::optional<Clock::time_point>(from_ns(end))
                 : std::nullopt,
        now});
}

const void* RunState::wait_for_borrowed_output(GraphId graph, NodeId id) const {
    return results_.wait_for_borrowed_output(graph, id);
}

std::shared_ptr<const void> RunState::wait_for_shared_output(GraphId graph,
                                                             NodeId id) const {
    return results_.wait_for_shared_output(graph, id);
}

} // namespace graph::detail

namespace graph {
namespace {

const detail::RunState& state_or_throw(
    const std::shared_ptr<detail::RunState>& state) {
    if (!state) {
        throw std::logic_error("graph: Run has no state (moved-from)");
    }
    return *state;
}

} // namespace

Run::Run(std::shared_ptr<detail::RunState> state) noexcept
    : state_(std::move(state)) {}

Run::Run(Run&& other) noexcept : state_(std::move(other.state_)) {}

Run& Run::operator=(Run&& other) noexcept {
    if (this != &other) {
        cancel_and_wait();
        state_ = std::move(other.state_);
    }
    return *this;
}

Run::~Run() { cancel_and_wait(); }

const void* Run::get_erased(GraphId graph, NodeId node) const {
    return state_or_throw(state_).wait_for_borrowed_output(graph, node);
}

std::shared_ptr<const void> Run::share_erased(GraphId graph,
                                              NodeId node) const {
    return state_or_throw(state_).wait_for_shared_output(graph, node);
}

RunReport Run::wait() const { return state_or_throw(state_).wait_for_report(); }

RunReport Run::report() const {
    return state_or_throw(state_).snapshot_report();
}

bool Run::done() const noexcept { return state_ != nullptr && state_->done(); }

void Run::cancel() noexcept {
    if (state_ != nullptr) {
        state_->request_cancel();
    }
}

void Run::wait_until_done() const { state_or_throw(state_).wait_until_done(); }

void Run::cancel_and_wait() noexcept {
    if (state_ == nullptr) {
        return;
    }
    if (!state_->done()) {
        state_->request_cancel();
        state_->wait_until_done();
    }
    state_.reset();
}

} // namespace graph
