#include "graph/executor.hpp"

#include "runtime.hpp"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace graph {
namespace {

constexpr int kSpinIterations = 8192;
constexpr std::size_t kMaxSpinners = 1;

} // namespace

struct ThreadPool::Impl {
    using Job = ThreadPool::Job;

    struct Worker {
        Impl* pool = nullptr;
        std::size_t index = 0;
        alignas(64) std::mutex mutex;
        std::deque<Job> queue;
        std::atomic<std::uint32_t> count{0};
        // Only touched by this worker's own thread while stealing.
        std::size_t steal_cursor = 0;
    };

    struct Injection {
        alignas(64) std::mutex mutex;
        std::deque<Job> queue;
        std::atomic<std::size_t> count{0};
    };

    Injection injected;
    std::vector<std::unique_ptr<Worker>> workers;

    // Only sleeping workers touch wait_mutex; submitters take it only when a
    // worker is actually asleep.
    alignas(64) std::atomic<std::size_t> waiting{0};
    alignas(64) std::atomic<std::size_t> spinning{0};
    alignas(64) std::mutex wait_mutex;
    std::condition_variable cv;

    std::mutex shutdown_mutex;
    std::condition_variable shutdown_cv;
    std::size_t active_threads = 0;

    std::atomic<bool> stopping{false};
    ThreadPool::UncaughtExceptionHandler on_uncaught_exception;

    bool has_work() const noexcept {
        if (injected.count.load(std::memory_order_acquire) != 0) {
            return true;
        }
        for (const auto& worker : workers) {
            if (worker->count.load(std::memory_order_acquire) != 0) {
                return true;
            }
        }
        return false;
    }

    bool pop_local(Worker& worker, Job& job) {
        std::lock_guard<std::mutex> lock(worker.mutex);
        if (worker.queue.empty()) {
            return false;
        }
        job = std::move(worker.queue.front());
        worker.queue.pop_front();
        worker.count.fetch_sub(1, std::memory_order_relaxed);
        return true;
    }

    bool pop_injected(Job& job) {
        std::lock_guard<std::mutex> lock(injected.mutex);
        if (injected.queue.empty()) {
            return false;
        }
        job = std::move(injected.queue.front());
        injected.queue.pop_front();
        injected.count.fetch_sub(1, std::memory_order_relaxed);
        return true;
    }

    bool steal(Worker& self, Job& job) {
        const std::size_t n = workers.size();
        if (n <= 1) {
            return false;
        }
        for (std::size_t k = 0; k < n; ++k) {
            const std::size_t index = (self.steal_cursor + k) % n;
            if (index == self.index) {
                continue;
            }
            Worker& victim = *workers[index];
            std::unique_lock<std::mutex> lock(victim.mutex, std::try_to_lock);
            if (!lock.owns_lock() || victim.queue.empty()) {
                continue;
            }
            // Move exactly one job so stealing performs no allocation and
            // cannot fail halfway through a partially updated batch. The
            // victim's count is updated under its mutex together with the pop.
            job = std::move(victim.queue.back());
            victim.queue.pop_back();
            victim.count.fetch_sub(1, std::memory_order_relaxed);
            self.steal_cursor = (index + 1) % n;
            return true;
        }
        return false;
    }

    bool find_work(Worker& self, Job& job) {
        if (pop_local(self, job)) {
            return true;
        }
        if (pop_injected(job)) {
            return true;
        }
        return steal(self, job);
    }

    void notify_many_if_waiting(std::size_t count) {
        if (count == 0) {
            return;
        }
        // Order the published work before reading waiting below (Dekker
        // store-load handshake with workers leaving a spin/park).
        std::atomic_thread_fence(std::memory_order_seq_cst);
        // Do not discount spinning workers here: a spinner that has already
        // observed some other job is committed to that job but still counts as
        // spinning until it clears the flag, so subtracting spinners could
        // leave a second newly published job with no awake worker. `waiting`
        // also covers workers woken by an earlier notify that have not yet
        // reacquired wait_mutex; that may overestimate truly parked workers,
        // which only costs an extra notify and never under-wakes: every
        // blocked worker incremented before parking, and the signal count is
        // capped by the number of newly published jobs.
        const std::size_t sleeping = waiting.load(std::memory_order_acquire);
        if (sleeping == 0) {
            return;
        }
        const std::size_t wake = count < sleeping ? count : sleeping;
        std::lock_guard<std::mutex> lock(wait_mutex);
        for (std::size_t i = 0; i < wake; ++i) {
            cv.notify_one();
        }
    }

    void notify_one_if_waiting() { notify_many_if_waiting(1); }

    void report_uncaught_exception(std::exception_ptr error) noexcept {
        if (!on_uncaught_exception) {
            return;
        }
        try {
            on_uncaught_exception(std::move(error));
        } catch (...) {
            // The handler itself failed; never let it escape the worker thread.
        }
    }

    void worker_loop(Worker* self) {
        for (;;) {
            if (stopping.load(std::memory_order_acquire)) {
                break;
            }

            Job job;
            if (find_work(*self, job)) {
                // A job claimed concurrently with the start of destruction is
                // discarded before it runs. Only jobs that pass this check are
                // considered started; the destructor waits for them to finish.
                if (stopping.load(std::memory_order_acquire)) {
                    break;
                }
                try {
                    job();
                } catch (...) {
                    report_uncaught_exception(std::current_exception());
                }
                continue;
            }

            // Short spin before parking so back-to-back small runs and bursts
            // do not pay a futex sleep/wake round-trip per job.
            bool spun_found = false;
            bool can_spin = false;
            std::size_t active = spinning.load(std::memory_order_relaxed);
            while (active < kMaxSpinners) {
                if (spinning.compare_exchange_weak(active, active + 1,
                                                   std::memory_order_acq_rel,
                                                   std::memory_order_relaxed)) {
                    can_spin = true;
                    break;
                }
            }
            if (can_spin) {
                // Pair with the submitter's fence: the spinner slot write must
                // be ordered before the work checks that rely on it.
                std::atomic_thread_fence(std::memory_order_seq_cst);
                for (int spin = 0; spin < kSpinIterations; ++spin) {
                    if (stopping.load(std::memory_order_acquire)) {
                        break;
                    }
                    if (has_work()) {
                        spun_found = true;
                        break;
                    }
                    detail::cpu_relax();
                }
                spinning.fetch_sub(1, std::memory_order_release);
                std::atomic_thread_fence(std::memory_order_seq_cst);
            }
            if (stopping.load(std::memory_order_acquire)) {
                break;
            }
            if (spun_found) {
                continue;
            }

            std::unique_lock<std::mutex> lock(wait_mutex);
            waiting.fetch_add(1, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (stopping.load(std::memory_order_acquire)) {
                waiting.fetch_sub(1, std::memory_order_relaxed);
                break;
            }
            if (has_work()) {
                waiting.fetch_sub(1, std::memory_order_relaxed);
                continue;
            }
            cv.wait(lock, [this] {
                return stopping.load(std::memory_order_relaxed) || has_work();
            });
            waiting.fetch_sub(1, std::memory_order_relaxed);
            if (stopping.load(std::memory_order_acquire)) {
                break;
            }
        }

        {
            std::lock_guard<std::mutex> lock(shutdown_mutex);
            --active_threads;
        }
        shutdown_cv.notify_all();
    }
};

namespace {

thread_local void* current_worker = nullptr;

} // namespace

ThreadPool::ThreadPool(std::size_t workers,
                       UncaughtExceptionHandler on_uncaught_exception)
    : impl_(std::make_shared<Impl>()) {
    impl_->on_uncaught_exception = std::move(on_uncaught_exception);
    std::size_t count = workers;
    if (count == 0) {
        count = static_cast<std::size_t>(std::thread::hardware_concurrency());
        if (count == 0) {
            count = 1;
        }
    }

    impl_->workers.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        auto worker = std::make_unique<Impl::Worker>();
        worker->pool = impl_.get();
        worker->index = i;
        impl_->workers.push_back(std::move(worker));
    }

    {
        std::lock_guard<std::mutex> lock(impl_->shutdown_mutex);
        impl_->active_threads = count;
    }

    std::size_t started = 0;
    try {
        for (auto& worker : impl_->workers) {
            Impl::Worker* ptr = worker.get();
            std::shared_ptr<Impl> state = impl_;
            std::thread([state = std::move(state), ptr] {
                current_worker = ptr;
                state->worker_loop(ptr);
                current_worker = nullptr;
            }).detach();
            ++started;
        }
    } catch (...) {
        impl_->stopping.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(impl_->wait_mutex);
            impl_->cv.notify_all();
        }
        {
            std::lock_guard<std::mutex> lock(impl_->shutdown_mutex);
            impl_->active_threads -= (count - started);
        }
        std::unique_lock<std::mutex> lock(impl_->shutdown_mutex);
        impl_->shutdown_cv.wait(lock,
                                [this] { return impl_->active_threads == 0; });
        throw;
    }
}

ThreadPool::~ThreadPool() {
    Impl* pool = impl_.get();
    auto* worker = static_cast<Impl::Worker*>(current_worker);
    const bool from_this_pool_worker = worker != nullptr &&
                                       worker->pool == pool;

    pool->stopping.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(pool->wait_mutex);
        pool->cv.notify_all();
    }

    const std::size_t target = from_this_pool_worker ? 1 : 0;
    std::unique_lock<std::mutex> lock(pool->shutdown_mutex);
    pool->shutdown_cv.wait(lock,
                           [&] { return pool->active_threads <= target; });
}

void ThreadPool::submit(std::function<void()> job) {
    submit_std_function(std::move(job));
}

void ThreadPool::submit_std_function(std::function<void()> job) {
    if (!job) {
        throw std::invalid_argument("graph: ThreadPool job is empty");
    }
    submit_job(Job(std::move(job)));
}

void ThreadPool::submit_job(Job job) {
    if (!job) {
        throw std::invalid_argument("graph: ThreadPool job is empty");
    }

    Impl* pool = impl_.get();
    auto* worker = static_cast<Impl::Worker*>(current_worker);
    const bool from_worker = worker != nullptr && worker->pool == pool;

    if (from_worker) {
        {
            std::lock_guard<std::mutex> lock(worker->mutex);
            if (pool->stopping.load(std::memory_order_acquire)) {
                throw std::runtime_error("graph: ThreadPool is stopping");
            }
            worker->queue.push_front(std::move(job));
            worker->count.fetch_add(1, std::memory_order_release);
        }
    } else {
        {
            std::lock_guard<std::mutex> lock(pool->injected.mutex);
            if (pool->stopping.load(std::memory_order_acquire)) {
                throw std::runtime_error("graph: ThreadPool is stopping");
            }
            pool->injected.queue.push_back(std::move(job));
            pool->injected.count.fetch_add(1, std::memory_order_release);
        }
    }
    // Unlike the scheduler's private batch path, a public submit() may come
    // from a job that then waits for the submitted work, so always wake a
    // parked worker when one exists.
    pool->notify_one_if_waiting();
}

void ThreadPool::submit_batch(std::vector<Job>&& jobs) {
    if (jobs.empty()) {
        return;
    }
    for (const Job& job : jobs) {
        if (!job) {
            throw std::invalid_argument("graph: ThreadPool job is empty");
        }
    }

    Impl* pool = impl_.get();
    auto* worker = static_cast<Impl::Worker*>(current_worker);
    const bool from_worker = worker != nullptr && worker->pool == pool;
    const std::size_t added = jobs.size();
    std::size_t to_wake = 0;

    if (from_worker) {
        std::uint32_t before = 0;
        {
            std::lock_guard<std::mutex> lock(worker->mutex);
            if (pool->stopping.load(std::memory_order_acquire)) {
                throw std::runtime_error("graph: ThreadPool is stopping");
            }
            before = worker->count.load(std::memory_order_relaxed);
            // Update the count alongside every push so a failed allocation
            // halfway through the batch leaves the queue/count pair consistent.
            for (Job& job : jobs) {
                worker->queue.push_front(std::move(job));
                worker->count.fetch_add(1, std::memory_order_release);
            }
        }
        // The finishing worker immediately takes the newest job itself
        // (LIFO). Only wake sleepers when there is more queued work than that
        // owner will consume, avoiding wake/steal ping-pong on chains.
        const std::size_t total = static_cast<std::size_t>(before) + added;
        to_wake = total > 1 ? total - 1 : 0;
    } else {
        {
            std::lock_guard<std::mutex> lock(pool->injected.mutex);
            if (pool->stopping.load(std::memory_order_acquire)) {
                throw std::runtime_error("graph: ThreadPool is stopping");
            }
            for (Job& job : jobs) {
                pool->injected.queue.push_back(std::move(job));
                pool->injected.count.fetch_add(1, std::memory_order_release);
            }
        }
        to_wake = added;
    }
    pool->notify_many_if_waiting(to_wake);
}

std::size_t ThreadPool::worker_count() const noexcept {
    return impl_->workers.size();
}

} // namespace graph
