#pragma once

#include <concepts>
#include <cstddef>
#include <exception>
#include <functional>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

namespace graph {

namespace detail {
struct ThreadPoolAccess;
}

// Fixed-size worker pool with per-worker deques and work stealing.
// Jobs submitted from one of the pool's workers are pushed to that worker's
// local deque; external submissions go to an injection queue.
// Jobs must not throw: an exception escaping a job is passed to the
// UncaughtExceptionHandler (or discarded if none is installed) so it cannot
// unwind out of a worker thread. Destroying the pool marks it stopping and
// waits for worker loops to finish any job they have already started;
// submitted jobs that have not started when a worker observes stopping,
// including a job claimed concurrently with the start of destruction, are
// discarded rather than executed. Captures of discarded jobs may be destroyed
// inside the destructor (when the destructing thread holds the last reference)
// or asynchronously after it returns (when destruction happens on a pool
// worker); do not rely on their destruction timing. Destroying the pool from
// one of its own jobs is supported: the destructor waits for the other workers
// and returns before the calling job unwinds, so the ThreadPool object is
// already destroyed when the destructor returns and must not be accessed
// afterwards; the internal shared state stays alive until the calling worker
// finishes.
class ThreadPool {
private:
    // Type-erased callable with small-buffer storage. Keeping this private
    // lets public submit() support move-only and large callables without
    // allocating for small jobs while keeping the internal scheduler batch
    // protocol out of the public interface. This layout is an implementation
    // detail, not a stable ABI.
    struct JobOps {
        void (*invoke)(void*);
        void (*destroy)(void*);
        void (*relocate)(void*, void*);
    };

    template <class Fn>
    struct InlineJobOps {
        static void invoke(void* storage) { (*static_cast<Fn*>(storage))(); }
        static void destroy(void* storage) { static_cast<Fn*>(storage)->~Fn(); }
        static void relocate(void* dst, void* src) {
            Fn* from = static_cast<Fn*>(src);
            ::new (dst) Fn(std::move(*from));
            from->~Fn();
        }
        inline static constexpr JobOps table{&invoke, &destroy, &relocate};
    };

    template <class Fn>
    struct HeapJobOps {
        static void invoke(void* storage) { (**static_cast<Fn**>(storage))(); }
        static void destroy(void* storage) {
            delete *static_cast<Fn**>(storage);
        }
        static void relocate(void* dst, void* src) {
            Fn** from = static_cast<Fn**>(src);
            *static_cast<Fn**>(dst) = *from;
            *from = nullptr;
        }
        inline static constexpr JobOps table{&invoke, &destroy, &relocate};
    };

    class Job {
    public:
        Job() noexcept = default;

        template <class Fn>
            requires (!std::same_as<std::decay_t<Fn>, Job>) &&
                     std::constructible_from<std::decay_t<Fn>, Fn> &&
                     std::invocable<std::decay_t<Fn>&>
        Job(Fn&& fn) {
            using F = std::decay_t<Fn>;
            if constexpr (kFitsInline<F>) {
                ::new (static_cast<void*>(storage_)) F(std::forward<Fn>(fn));
                ops_ = &InlineJobOps<F>::table;
            } else {
                F* object = new F(std::forward<Fn>(fn));
                ::new (static_cast<void*>(storage_)) F*(object);
                ops_ = &HeapJobOps<F>::table;
            }
        }

        Job(Job&& other) noexcept { take(other); }

        Job& operator=(Job&& other) noexcept {
            if (this != &other) {
                reset();
                take(other);
            }
            return *this;
        }

        Job(const Job&) = delete;
        Job& operator=(const Job&) = delete;

        ~Job() { reset(); }

        explicit operator bool() const noexcept { return ops_ != nullptr; }

        void operator()() {
            if (ops_ == nullptr) {
                throw std::bad_function_call{};
            }
            ops_->invoke(storage_);
        }

    private:
        static constexpr std::size_t kInlineSize = 32;
        static constexpr std::size_t kInlineAlign = alignof(std::max_align_t);

        template <class F>
        static constexpr bool
            kFitsInline = sizeof(F) <= kInlineSize &&
                          alignof(F) <= kInlineAlign &&
                          std::is_nothrow_move_constructible_v<F> &&
                          std::is_nothrow_destructible_v<F>;

        void take(Job& other) noexcept {
            if (other.ops_ == nullptr) {
                ops_ = nullptr;
                return;
            }
            other.ops_->relocate(storage_, other.storage_);
            ops_ = other.ops_;
            other.ops_ = nullptr;
        }

        void reset() noexcept {
            if (ops_ != nullptr) {
                ops_->destroy(storage_);
                ops_ = nullptr;
            }
        }

        alignas(kInlineAlign) std::byte storage_[kInlineSize]{};
        const JobOps* ops_ = nullptr;
    };

public:
    // Called on a worker thread when a submitted job escapes with an exception.
    // Must be thread-safe; exceptions thrown by the handler itself are ignored.
    using UncaughtExceptionHandler = std::function<void(std::exception_ptr)>;

    explicit ThreadPool(std::size_t workers = 0,
                        UncaughtExceptionHandler on_uncaught_exception = {});
    ~ThreadPool();

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;
    ThreadPool(ThreadPool&&) = delete;
    ThreadPool& operator=(ThreadPool&&) = delete;

    // May be called from external threads or from jobs running on this pool.
    // Small callables are stored inline; larger or move-only callables are
    // supported too. Throws std::invalid_argument if job is empty (an empty
    // std::function), or std::runtime_error if the pool is stopping.
    template <class Fn>
        requires std::constructible_from<std::decay_t<Fn>, Fn> &&
                 std::invocable<std::decay_t<Fn>&>
    void submit(Fn&& job) {
        using F = std::decay_t<Fn>;
        if constexpr (std::same_as<F, std::function<void()>>) {
            // Keep the empty-callable check even when this template is chosen
            // explicitly as submit<std::function<void()>>(fn).
            submit_std_function(std::function<void()>(std::forward<Fn>(job)));
        } else {
            submit_job(Job(std::forward<Fn>(job)));
        }
    }

    // Overload that preserves the invalid_argument check for empty callables.
    void submit(std::function<void()> job);

    std::size_t worker_count() const noexcept;

private:
    friend struct detail::ThreadPoolAccess;

    void submit_std_function(std::function<void()> job);
    void submit_job(Job job);

    // Internal scheduler-only batch path. A worker-origin caller must consume
    // at least one submitted job itself before blocking; public callers use
    // submit() instead.
    void submit_batch(std::vector<Job>&& jobs);

    struct Impl;
    // Shared with worker threads so a pool whose last owner is a RunState
    // released on a worker thread can shut down without self-joining.
    std::shared_ptr<Impl> impl_;
};

} // namespace graph
