#include "graph/executor.hpp"
#include "runtime.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <memory>
#include <utility>
#include <vector>

namespace graph::detail {

// Private bridge between the graph scheduler and ThreadPool's batched enqueue
// path. Keeping it in this translation unit avoids exposing scheduler-only
// types or wake-up contracts through the public executor header.
struct ThreadPoolAccess {
    using Job = ThreadPool::Job;

    static void submit_batch(ThreadPool& pool, std::vector<Job>&& jobs) {
        pool.submit_batch(std::move(jobs));
    }
};
namespace {

constexpr std::size_t kInlineInitialReady = 16;
constexpr std::size_t kBatchChunksPerWorker = 2;
constexpr std::size_t kMaxBatchChunk = 128;
constexpr std::size_t kReadyFanoutChunk = 256;

} // namespace

RunScheduler::RunScheduler(RunState& owner) : owner_(owner) {
    if (owner_.node_count_ <= kInlineBatchIds) {
        batch_ids_ = inline_batch_ids_.data();
    } else {
        heap_batch_ids_ = std::unique_ptr<NodeId[]>(
            new NodeId[owner_.node_count_]);
        batch_ids_ = heap_batch_ids_.get();
    }
}

void RunScheduler::start_scheduling() {
    owner_.start_time_ns_.store(RunState::now_ns(), std::memory_order_release);

    const std::size_t max_initial = owner_.plan_->input_nodes.size() +
                                    owner_.plan_->source_nodes.size();
    std::array<NodeId, kInlineInitialReady> inline_ready{};
    std::vector<NodeId> overflow;
    NodeId* ready = inline_ready.data();
    if (max_initial > inline_ready.size()) {
        overflow.resize(max_initial);
        ready = overflow.data();
    }
    std::size_t ready_count = 0;
    auto mark_and_collect = [&](NodeId id) {
        if (owner_.slots_.slot(id).try_mark_queued()) {
            ready[ready_count++] = id;
        }
    };

    // Complete every external input before releasing any successor. Releasing
    // an input can already submit fan-out work; a fast FailFast failure in
    // that work must never observe a still-Pending input and cancel it.
    for (NodeId id : owner_.plan_->input_nodes) {
        if (owner_.slots_.slot(id).try_mark_input_succeeded()) {
            owner_.record_terminal_node(id);
        }
    }
    for (NodeId id : owner_.plan_->input_nodes) {
        if (owner_.slots_.slot(id).committed_state() != NodeState::Succeeded) {
            continue;
        }
        const NodeId next = release_successors_and_pick_direct_continuation(id);
        if (next != kInvalidNode) {
            mark_and_collect(next);
        }
    }

    for (NodeId id : owner_.plan_->source_nodes) {
        mark_and_collect(id);
    }
    if (ready_count != 0) {
        submit_ready_batch(ready, ready_count);
    }
    if (owner_.node_count_ == 0) {
        owner_.mark_run_finished();
    }
}

void RunScheduler::schedule_node(NodeId id) noexcept {
    try {
        // Queued jobs only hold a weak reference: a destroyed Run may drop them
        // without keeping RunState, Plan and captured resources alive.
        std::weak_ptr<RunState> weak = owner_.self_weak_;
        owner_.pool_->submit([weak, id] {
            if (auto self = weak.lock()) {
                self->scheduler_.execute_node(id);
            }
        });
    } catch (...) {
        handle_submit_failure(id, std::current_exception());
    }
}

void RunScheduler::submit_ready_batch(const NodeId* ids,
                                      std::size_t count) noexcept {
    if (count == 0) {
        return;
    }
    if (count == 1) {
        schedule_node(ids[0]);
        return;
    }
    const std::size_t workers = std::max<std::size_t>(
        1, owner_.pool_->worker_count());
    std::size_t chunk = count / (workers * kBatchChunksPerWorker);
    if (chunk == 0) {
        chunk = 1;
    } else if (chunk > kMaxBatchChunk) {
        chunk = kMaxBatchChunk;
    }
    const std::size_t num_chunks = (count + chunk - 1) / chunk;
    try {
        thread_local std::vector<ThreadPoolAccess::Job> tasks;
        tasks.clear();
        if (tasks.capacity() < num_chunks) {
            tasks.reserve(num_chunks);
        }
        const std::size_t base = next_batch_offset_.fetch_add(
            count, std::memory_order_acq_rel);
        if (base + count > owner_.node_count_) {
            // Defensive fallback; every node is queued at most once, so this
            // path is unreachable with the scheduler invariants.
            for (std::size_t i = 0; i < count; ++i) {
                schedule_node(ids[i]);
            }
            return;
        }
        NodeId* slots = batch_ids_ + base;
        std::memcpy(slots, ids, count * sizeof(NodeId));

        for (std::size_t offset = 0; offset < count; offset += chunk) {
            const std::size_t take = std::min(chunk, count - offset);
            const NodeId* chunk_ids = slots + offset;
            std::weak_ptr<RunState> weak = owner_.self_weak_;
            tasks.emplace_back([weak, chunk_ids, take] {
                if (auto self = weak.lock()) {
                    self->scheduler_.execute_batch(chunk_ids, take);
                }
            });
        }
        ThreadPoolAccess::submit_batch(*owner_.pool_, std::move(tasks));
    } catch (...) {
        std::exception_ptr error = std::current_exception();
        for (std::size_t i = 0; i < count; ++i) {
            handle_submit_failure(ids[i], error);
        }
    }
}

NodeId RunScheduler::release_successors_and_pick_direct_continuation(
    NodeId id) {
    const NodeExecInfo& info = owner_.plan_->exec_info[id];
    if (info.successor_count == 0) {
        return kInvalidNode;
    }
    const NodeId* children = owner_.plan_->successors.data() +
                             info.successor_begin;
    if (info.successor_count == 1) {
        // Common chain case: no batch array/lambda overhead; return the child
        // for direct continuation if this was its final dependency.
        const NodeId child = children[0];
        NodeSlot& child_slot = owner_.slots_.slot(child);
        if (owner_.plan_->exec_info[child].upstream_count != 1 &&
            !child_slot.release_dependency_and_check_last()) {
            return kInvalidNode;
        }
        return child;
    }
    // Stream ready children to the pool in bounded batches so a wide fan-out
    // overlaps scheduling with execution instead of stalling every other
    // worker until the whole successor list has been scanned.
    std::array<NodeId, kReadyFanoutChunk> ready;
    std::size_t ready_count = 0;

    auto submit_pending = [&](std::size_t count) {
        // Ready nodes are still Pending; claim them as Queued only when they
        // are actually handed to the pool. This lets the single-child case
        // return directly to the continuation loop without an extra CAS.
        std::size_t kept = 0;
        for (std::size_t i = 0; i < count; ++i) {
            const NodeId child = ready[i];
            if (owner_.slots_.slot(child).try_mark_queued()) {
                ready[kept++] = child;
            }
        }
        if (kept != 0) {
            submit_ready_batch(ready.data(), kept);
        }
    };

    for (std::uint32_t i = 0; i < info.successor_count; ++i) {
        const NodeId child = children[i];
        NodeSlot& child_slot = owner_.slots_.slot(child);
        // A single-dependency child has no other outstanding upstream, so the
        // atomic dependency decrement is redundant.
        const bool ready_now = owner_.plan_->exec_info[child].upstream_count ==
                                       1
                                   ? true
                                   : child_slot
                                         .release_dependency_and_check_last();
        if (ready_now) {
            ready[ready_count++] = child;
            if (ready_count == ready.size()) {
                submit_pending(ready_count);
                ready_count = 0;
            }
        }
    }
    if (ready_count == 0) {
        return kInvalidNode;
    }
    if (ready_count == 1) {
        return ready[0];
    }
    submit_pending(ready_count);
    return kInvalidNode;
}

void RunScheduler::execute_node(NodeId id) { execute_batch(&id, 1); }

void RunScheduler::execute_batch(const NodeId* ids, std::size_t count) {
    // Direct continuation: when a node unlocks exactly one child, that child
    // is run on this worker immediately without a pool round-trip (tail call
    // trampolined as a loop, so arbitrarily long chains use O(1) stack and a
    // single Pending->Running state transition per node). Completions from
    // this batch are summed into one terminal-counter increment.
    std::uint32_t pending_completions = 0;
    auto flush = [&]() noexcept {
        if (pending_completions != 0) {
            owner_.record_terminal_count(pending_completions);
            pending_completions = 0;
        }
    };

    for (std::size_t index = 0; index < count; ++index) {
        NodeId current = ids[index];
        bool from_queue = true;
        for (;;) {
            NodeSlot& node = owner_.slots_.slot(current);
            const RunState::Clock::time_point
                now = owner_.options_.collect_timing
                          ? RunState::Clock::now()
                          : RunState::Clock::time_point{};
            const bool started = from_queue
                                     ? node.try_mark_running(
                                           now, owner_.options_.collect_timing)
                                     : node.try_mark_running_from_pending(
                                           now, owner_.options_.collect_timing);
            if (!started) {
                break;
            }

            const NodeExecInfo& info = owner_.plan_->exec_info[current];
            std::exception_ptr error;
            try {
                info.invoke_fn(info.model, owner_.runtime_view_, current);
            } catch (...) {
                error = std::current_exception();
            }

            if (error) {
                owner_.complete_failure(current, std::move(error));
                break;
            }
            const NodeId next = publish_success_and_continue(current);
            ++pending_completions;

            if (next == kInvalidNode) {
                break;
            }
            current = next;
            from_queue = false;
        }
    }
    flush();
}

NodeId RunScheduler::publish_success_and_continue(NodeId id) {
    NodeSlot& node = owner_.slots_.slot(id);
    const RunState::Clock::time_point now = owner_.options_.collect_timing
                                                ? RunState::Clock::now()
                                                : RunState::Clock::time_point{};

    if (owner_.has_nontrivial_outputs_) {
        owner_.storage_->mark_constructed(id);
    }
    node.commit_success(now, owner_.options_.collect_timing);
    owner_.waiters_.notify_node_waiters();

    NodeId next = kInvalidNode;
    if (!owner_.cancel_.cancelled()) {
        next = release_successors_and_pick_direct_continuation(id);
    }
    return next;
}

void RunScheduler::handle_submit_failure(NodeId id,
                                         std::exception_ptr error) noexcept {
    const bool fail_fast = owner_.options_.failure_policy ==
                           FailurePolicy::FailFast;
    const FailureCoordinator::FailureOutcome
        outcome = owner_.failures_.fail_before_start(id, std::move(error),
                                                     fail_fast);
    if (outcome.run_completed) {
        owner_.mark_run_finished();
    }
    if (outcome.failed) {
        owner_.waiters_.notify_node_waiters();
    }
}

} // namespace graph::detail
