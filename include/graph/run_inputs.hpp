#pragma once

#include "handles.hpp"

#include <array>
#include <cstddef>
#include <memory>
#include <utility>

namespace graph {

namespace detail {
class InputBinder;
class RunState;
}

// Per-run bindings for external input nodes created by GraphBuilder::input<T>().
// Binding a port overrides any build-time default for that run. Validation and
// application happen inside Graph::start(), before any node is scheduled.
class RunInputs {
public:
    // Explicit so start(pool, {}) unambiguously selects RunOptions rather than
    // RunInputs.
    explicit RunInputs() noexcept = default;

    RunInputs(const RunInputs& other) {
        if (other.heap_ != nullptr) {
            heap_ = std::make_unique<Binding[]>(other.size_);
            capacity_ = other.size_;
            for (std::size_t i = 0; i < other.size_; ++i) {
                heap_[i] = Binding{other.heap_[i]};
            }
            size_ = other.size_;
            return;
        }
        for (std::size_t i = 0; i < other.size_; ++i) {
            inline_[i] = Binding{other.inline_[i]};
        }
        size_ = other.size_;
    }

    RunInputs& operator=(const RunInputs& other) {
        if (this != &other) {
            // Copy and swap so allocation failure leaves *this unchanged.
            RunInputs copy(other);
            swap(copy);
        }
        return *this;
    }

    RunInputs(RunInputs&& other) noexcept { move_from(other); }

    RunInputs& operator=(RunInputs&& other) noexcept {
        if (this != &other) {
            clear();
            move_from(other);
        }
        return *this;
    }

    ~RunInputs() { clear(); }

    template <class T>
        requires InputValue<T>
    void bind(const InputHandle<T>& handle, T value) {
        push_back(Binding{handle.graph(), handle.node(),
                          std::make_shared<const T>(std::move(value))});
    }

    bool empty() const noexcept { return size_ == 0; }
    std::size_t size() const noexcept { return size_; }

private:
    friend class detail::InputBinder;

    struct Binding {
        GraphId graph_id = 0;
        NodeId node_id = kInvalidNode;
        std::shared_ptr<const void> value;
    };

    static constexpr std::size_t kInlineCapacity = 4;

    Binding* data() noexcept { return heap_ ? heap_.get() : inline_.data(); }
    const Binding* data() const noexcept {
        return heap_ ? heap_.get() : inline_.data();
    }

    void push_back(Binding&& binding) {
        if (heap_ == nullptr && size_ < kInlineCapacity) {
            inline_[size_++] = std::move(binding);
            return;
        }
        if (heap_ == nullptr || size_ == capacity_) {
            const std::size_t next_capacity = capacity_ == 0
                                                  ? kInlineCapacity * 2
                                                  : capacity_ * 2;
            std::unique_ptr<Binding[]> next(new Binding[next_capacity]);
            for (std::size_t i = 0; i < size_; ++i) {
                next[i] = std::move(data()[i]);
            }
            heap_ = std::move(next);
            capacity_ = next_capacity;
        }
        heap_[size_++] = std::move(binding);
    }

    void clear() noexcept {
        heap_.reset();
        size_ = 0;
        capacity_ = 0;
        for (auto& binding : inline_) {
            binding = Binding{};
        }
    }

    void swap(RunInputs& other) noexcept {
        using std::swap;
        swap(inline_, other.inline_);
        swap(heap_, other.heap_);
        swap(size_, other.size_);
        swap(capacity_, other.capacity_);
    }

    void move_from(RunInputs& other) noexcept {
        size_ = other.size_;
        capacity_ = other.capacity_;
        if (other.heap_) {
            heap_ = std::move(other.heap_);
            other.size_ = 0;
            other.capacity_ = 0;
        } else {
            for (std::size_t i = 0; i < other.size_; ++i) {
                inline_[i] = std::move(other.inline_[i]);
            }
            other.size_ = 0;
        }
    }

    std::array<Binding, kInlineCapacity> inline_{};
    std::unique_ptr<Binding[]> heap_;
    std::size_t size_ = 0;
    std::size_t capacity_ = 0;
};

} // namespace graph
