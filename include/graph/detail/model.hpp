#pragma once

#include "../context.hpp"
#include "node.hpp"
#include "node_runtime.hpp"

#include <array>
#include <concepts>
#include <cstddef>
#include <functional>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace graph::detail {

// ---- Callback constraints ------------------------------------------------

template <class T>
concept UnqualifiedObject = std::same_as<T, std::remove_cvref_t<T>> &&
                            std::is_object_v<T> && !std::is_array_v<T>;

// Non-void node outputs are default-constructed before the callback writes
// into the output parameter, so they must be default-initializable objects.
// The destroy function pointer used for cleanup is noexcept, so the destructor
// must not throw.
template <class T>
concept OutputValueType = UnqualifiedObject<T> &&
                          std::default_initializable<T> &&
                          std::is_nothrow_destructible_v<T>;

template <class Fn, class... Args>
consteval bool returns_void() {
    using F = const std::decay_t<Fn>&;
    using R = std::invoke_result_t<F, Args...>;
    return std::is_void_v<R>;
}

// Callbacks are stored in the immutable Plan and shared by concurrent Runs, so
// they must be invocable through const Fn& (mutable lambdas are rejected).
template <class Fn, class... Args>
concept InvocableWith = std::invocable<const std::decay_t<Fn>&, Args...>;

template <class Fn>
inline constexpr bool kIsStdFunction = false;

template <class R, class... Args>
inline constexpr bool kIsStdFunction<std::function<R(Args...)>> = true;

// std::function is the one type-erased callback with an observable empty
// state; reject it at declaration time instead of failing the node at run time.
template <class Fn>
void require_nonempty_callback(const Fn& fn) {
    if constexpr (kIsStdFunction<std::decay_t<Fn>>) {
        if (!fn) {
            throw std::invalid_argument("graph: callback must not be empty");
        }
    }
}

// Callbacks write through an output parameter and return void. Returning a
// value is rejected.
template <class Fn, class... Args>
concept NoNonVoidReturn = !InvocableWith<Fn, Args...> ||
                          returns_void<Fn, Args...>();

// Source callbacks receive a mutable T& output parameter first, and may take
// a trailing RunContext&.
template <class T, class Fn>
concept SourceCallable = OutputValueType<T> &&
                         std::constructible_from<std::decay_t<Fn>, Fn&&> &&
                         (InvocableWith<Fn, T&> ||
                          InvocableWith<Fn, T&, RunContext&>) &&
                         NoNonVoidReturn<Fn, T&> &&
                         NoNonVoidReturn<Fn, T&, RunContext&>;

// Compute callbacks receive one const Ups& argument per dependency, in
// depends_on order, followed by a TOut& output parameter and optionally a
// trailing RunContext&. Terminal (void) compute callbacks take only the
// dependency arguments and optional RunContext&.
template <class TOut, class Fn, class... Ups>
concept ValueComputeCallable =
    OutputValueType<TOut> &&
    (InvocableWith<Fn, const Ups&..., TOut&> ||
     InvocableWith<Fn, const Ups&..., TOut&, RunContext&>) &&
    NoNonVoidReturn<Fn, const Ups&..., TOut&> &&
    NoNonVoidReturn<Fn, const Ups&..., TOut&, RunContext&>;

template <class Fn, class... Ups>
concept TerminalComputeCallable =
    (InvocableWith<Fn, const Ups&...> ||
     InvocableWith<Fn, const Ups&..., RunContext&>) &&
    NoNonVoidReturn<Fn, const Ups&...> &&
    NoNonVoidReturn<Fn, const Ups&..., RunContext&>;

template <class TOut, class Fn, class... Ups>
concept ComputeCallable = (UnqualifiedObject<Ups> && ...) &&
                          (std::is_void_v<TOut> || OutputValueType<TOut>) &&
                          std::constructible_from<std::decay_t<Fn>, Fn&&> &&
                          ((std::is_void_v<TOut> &&
                            TerminalComputeCallable<Fn, Ups...>) ||
                           (!std::is_void_v<TOut> &&
                            ValueComputeCallable<TOut, Fn, Ups...>));

template <class T>
OutputDestroyFn output_destroy_for() noexcept {
    if constexpr (std::is_trivially_destructible_v<T>) {
        return nullptr;
    } else {
        return [](void* raw) noexcept { static_cast<T*>(raw)->~T(); };
    }
}

template <class T>
void* construct_output(NodeRuntimeView& run, NodeId self) {
    return ::new (run.output_buffer(self)) T();
}

// ---- Source model --------------------------------------------------------

template <class T, class Fn>
class SourceModel final : public NodeModelBase {
public:
    explicit SourceModel(Fn fn)
        : NodeModelBase(&SourceModel::invoke_thunk),
          fn_(std::move(fn)) {
        require_nonempty_callback(fn_);
    }

    static void invoke_thunk(const NodeModelBase* model, NodeRuntimeView& run,
                             NodeId self) {
        static_cast<const SourceModel*>(model)->invoke(run, self);
    }

    void invoke(NodeRuntimeView& run, NodeId self) const {
        if constexpr (std::invocable<const Fn&, T&, RunContext&>) {
            RunContext ctx = run.context(self);
            invoke_and_construct(run, self, ctx);
        } else {
            invoke_and_construct(run, self);
        }
    }

    bool has_readable_output() const noexcept override { return true; }
    std::size_t output_size() const noexcept override { return sizeof(T); }
    std::size_t output_alignment() const noexcept override {
        return alignof(T);
    }
    OutputDestroyFn output_destroy() const noexcept override {
        return output_destroy_for<T>();
    }

private:
    template <class... Args>
    void invoke_and_construct(NodeRuntimeView& run, NodeId self,
                              Args&... args) const {
        T* out = static_cast<T*>(construct_output<T>(run, self));
        try {
            std::invoke(fn_, *out, args...);
        } catch (...) {
            out->~T();
            throw;
        }
    }

    Fn fn_;
};

// ---- Compute model (one or more const T& arguments) ----------------------

template <class TOut, class Fn, class... Ups>
class ComputeModel final : public NodeModelBase {
public:
    explicit ComputeModel(Fn fn)
        : NodeModelBase(&ComputeModel::invoke_thunk),
          fn_(std::move(fn)) {
        require_nonempty_callback(fn_);
    }

    static void invoke_thunk(const NodeModelBase* model, NodeRuntimeView& run,
                             NodeId self) {
        static_cast<const ComputeModel*>(model)->invoke(run, self);
    }

    void invoke(NodeRuntimeView& run, NodeId self) const {
        invoke_arguments(run, self, std::index_sequence_for<Ups...>{});
    }

    bool has_readable_output() const noexcept override {
        return !std::is_void_v<TOut>;
    }
    std::size_t output_size() const noexcept override {
        if constexpr (std::is_void_v<TOut>) {
            return 0;
        } else {
            return sizeof(TOut);
        }
    }
    std::size_t output_alignment() const noexcept override {
        if constexpr (std::is_void_v<TOut>) {
            return 1;
        } else {
            return alignof(TOut);
        }
    }
    OutputDestroyFn output_destroy() const noexcept override {
        if constexpr (std::is_void_v<TOut>) {
            return nullptr;
        } else {
            return output_destroy_for<TOut>();
        }
    }

private:
    template <class U>
    static const U& input_as(const void* raw) {
        return *static_cast<const U*>(raw);
    }

    template <std::size_t... I>
    void invoke_arguments(NodeRuntimeView& run, NodeId self,
                          std::index_sequence<I...>) const {
        std::array<const void*, sizeof...(Ups)> raw;
        run.collect_inputs(self, raw.data());

        if constexpr (std::is_void_v<TOut>) {
            if constexpr (InvocableWith<Fn, const Ups&..., RunContext&>) {
                RunContext ctx = run.context(self);
                std::invoke(fn_, input_as<Ups>(raw[I])..., ctx);
            } else {
                std::invoke(fn_, input_as<Ups>(raw[I])...);
            }
        } else {
            TOut* out = static_cast<TOut*>(construct_output<TOut>(run, self));
            try {
                if constexpr (InvocableWith<Fn, const Ups&..., TOut&,
                                            RunContext&>) {
                    RunContext ctx = run.context(self);
                    std::invoke(fn_, input_as<Ups>(raw[I])..., *out, ctx);
                } else {
                    std::invoke(fn_, input_as<Ups>(raw[I])..., *out);
                }
            } catch (...) {
                out->~TOut();
                throw;
            }
        }
    }

    Fn fn_;
};

} // namespace graph::detail
