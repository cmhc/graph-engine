#pragma once

#include "detail/builder_access.hpp"
#include "detail/builder_registration.hpp"
#include "detail/model.hpp"
#include "handles.hpp"

#include <memory>
#include <source_location>
#include <type_traits>
#include <utility>
#include <vector>

namespace graph {

class Graph;
class GraphBuilder;
template <class TOut>
class InputHandle;

template <class TOut>
class ComputeSpec;

template <class TOut, class... Ups>
class ComputeDraft;

namespace detail {
struct BuilderCore;
}

// Mutable graph builder. Not thread-safe: declare nodes and dependencies from
// one thread, then call build(). A successful build consumes the builder.
class GraphBuilder {
public:
    GraphBuilder();
    ~GraphBuilder();

    GraphBuilder(const GraphBuilder&) = delete;
    GraphBuilder& operator=(const GraphBuilder&) = delete;
    GraphBuilder(GraphBuilder&&) = delete;
    GraphBuilder& operator=(GraphBuilder&&) = delete;

    // Declares an external input port (a NodeKind::Input node) without a
    // default. RunInputs must bind it before each start().
    template <class T>
        requires InputValue<T>
    InputHandle<T> input(
        std::source_location location = std::source_location::current()) {
        auto core = detail::require_live_builder(core_);
        auto reg = detail::register_input_node(*core, nullptr, location);
        return InputHandle<T>(reg.graph, reg.node);
    }

    // Declares an external input port with a build-time default value. The
    // default is used when the port is not bound in RunInputs; binding it in
    // RunInputs overrides the default for that run.
    template <class T>
        requires InputValue<T>
    InputHandle<T> input(T value, std::source_location location =
                                      std::source_location::current()) {
        auto core = detail::require_live_builder(core_);
        auto shared = std::make_shared<const T>(std::move(value));
        auto reg = detail::register_input_node(*core, std::move(shared),
                                               location);
        return InputHandle<T>(reg.graph, reg.node);
    }

    // Declares a source node computed by a callback. The callback receives a
    // mutable TOut& output parameter and returns void; it may take a trailing
    // RunContext&. It is stored in the shared Plan and must be const-callable
    // (mutable lambdas are rejected); an empty std::function throws
    // std::invalid_argument.
    template <class TOut, class Fn>
        requires detail::SourceCallable<TOut, Fn>
    SourceHandle<TOut> source(Fn&& fn, std::source_location location =
                                           std::source_location::current()) {
        using FnT = std::decay_t<Fn>;
        auto core = detail::require_live_builder(core_);
        auto model = std::make_unique<detail::SourceModel<TOut, FnT>>(
            FnT(std::forward<Fn>(fn)));
        auto reg = detail::register_source_node(*core, std::move(model),
                                                location);
        return SourceHandle<TOut>(reg.graph, reg.node);
    }

    // Starts a compute node declaration; finish it with depends_on(...).
    template <class TOut>
        requires (detail::OutputValueType<TOut> || std::is_void_v<TOut>)
    ComputeSpec<TOut> compute(
        std::source_location location = std::source_location::current());

    // Validates dependencies and freezes the graph. On success consumes the
    // builder. On failure throws BuildError without consuming the builder;
    // invalid edges cannot be removed, so repeated build() calls still fail.
    Graph build();

private:
    std::shared_ptr<detail::BuilderCore> core_;
};

// Declaration proxy for a compute node with output type TOut.
// Use depends_on(upstream, fn) for a single dependency, or chain
// depends_on(...).depends_on(...).then(fn) for multiple dependencies.
// Proxies hold only a weak reference to the builder state. Using a proxy after
// the builder was destroyed or consumed by build() throws
// InvalidBuilderState.
template <class TOut>
class ComputeSpec {
public:
    template <class Up, class Fn>
        requires Producer<Up> &&
                 detail::ComputeCallable<TOut, Fn, output_type_t<Up>>
    ComputeHandle<TOut> depends_on(const Up& up, Fn&& fn) const {
        return depends_on(up).then(std::forward<Fn>(fn));
    }

    template <class Up1, class Up2, class Fn>
        requires Producer<Up1> && Producer<Up2> &&
                 detail::ComputeCallable<TOut, Fn, output_type_t<Up1>,
                                         output_type_t<Up2>>
    ComputeHandle<TOut> depends_on(const Up1& up1, const Up2& up2,
                                   Fn&& fn) const {
        return depends_on(up1, up2).then(std::forward<Fn>(fn));
    }

    template <class Up1, class Up2, class Up3, class Fn>
        requires Producer<Up1> && Producer<Up2> && Producer<Up3> &&
                 detail::ComputeCallable<TOut, Fn, output_type_t<Up1>,
                                         output_type_t<Up2>, output_type_t<Up3>>
    ComputeHandle<TOut> depends_on(const Up1& up1, const Up2& up2,
                                   const Up3& up3, Fn&& fn) const {
        return depends_on(up1, up2, up3).then(std::forward<Fn>(fn));
    }

    // Collect one dependency; keep chaining or finish with then(fn).
    template <class Up>
        requires Producer<Up>
    ComputeDraft<TOut, output_type_t<Up>> depends_on(const Up& up) const {
        (void)detail::require_live_builder(state_);
        return ComputeDraft<TOut, output_type_t<Up>>(
            state_, graph_id_, location_, {detail::handle_key(up)});
    }

    // Collect two or more dependencies; finish with then(fn).
    template <class Up1, class Up2, class... Ups>
        requires (Producer<Up1> && Producer<Up2> && (Producer<Ups> && ...))
    ComputeDraft<TOut, output_type_t<Up1>, output_type_t<Up2>,
                 output_type_t<Ups>...>
    depends_on(const Up1& up1, const Up2& up2, const Ups&... ups) const {
        (void)detail::require_live_builder(state_);
        return ComputeDraft<TOut, output_type_t<Up1>, output_type_t<Up2>,
                            output_type_t<Ups>...>(
            state_, graph_id_, location_,
            {detail::handle_key(up1), detail::handle_key(up2),
             detail::handle_key(ups)...});
    }

private:
    friend class GraphBuilder;

    ComputeSpec(std::weak_ptr<detail::BuilderCore> state, GraphId graph_id,
                std::source_location location) noexcept
        : state_(std::move(state)),
          graph_id_(graph_id),
          location_(location) {}

    std::weak_ptr<detail::BuilderCore> state_;
    GraphId graph_id_;
    std::source_location location_;
};

// A compute declaration with a compile-time list of dependency output types and
// a runtime list of upstream handles, in the same order.
template <class TOut, class... Ups>
class ComputeDraft {
public:
    // Appends one more dependency, preserving declaration order.
    template <class Up>
        requires Producer<Up>
    ComputeDraft<TOut, Ups..., output_type_t<Up>> depends_on(
        const Up& up) const& {
        (void)detail::require_live_builder(state_);
        auto next = upstreams_;
        next.push_back(detail::handle_key(up));
        return ComputeDraft<TOut, Ups..., output_type_t<Up>>(
            state_, graph_id_, location_, std::move(next));
    }

    // Rvalue overload for chained temporaries: append in place instead of
    // copying the accumulated dependency list on every depends_on() call.
    template <class Up>
        requires Producer<Up>
    ComputeDraft<TOut, Ups..., output_type_t<Up>> depends_on(const Up& up) && {
        (void)detail::require_live_builder(state_);
        upstreams_.push_back(detail::handle_key(up));
        return ComputeDraft<TOut, Ups..., output_type_t<Up>>(
            state_, graph_id_, location_, std::move(upstreams_));
    }

    // Finalizes the compute node. The callback returns void and receives one
    // const T& per dependency, in depends_on order, followed by a mutable
    // TOut& output parameter (omitted for void nodes), and optionally a
    // trailing RunContext&. The callback must be const-callable; an empty
    // std::function throws std::invalid_argument.
    template <class Fn>
        requires detail::ComputeCallable<TOut, Fn, Ups...>
    ComputeHandle<TOut> then(Fn&& fn) const {
        using FnT = std::decay_t<Fn>;
        auto core = detail::require_live_builder(state_);
        if (upstreams_.empty()) {
            throw InvalidBuilderState(
                "graph: compute draft has no dependencies (it was moved from)");
        }
        auto model = std::make_unique<detail::ComputeModel<TOut, FnT, Ups...>>(
            FnT(std::forward<Fn>(fn)));
        auto reg = detail::register_compute_node(*core, std::move(model),
                                                 location_, upstreams_);
        return ComputeHandle<TOut>(reg.graph, reg.node);
    }

private:
    friend class ComputeSpec<TOut>;
    template <class, class...>
    friend class ComputeDraft;

    ComputeDraft(std::weak_ptr<detail::BuilderCore> state, GraphId graph_id,
                 std::source_location location,
                 std::vector<std::pair<GraphId, NodeId>> upstreams)
        : state_(std::move(state)),
          graph_id_(graph_id),
          location_(location),
          upstreams_(std::move(upstreams)) {}

    std::weak_ptr<detail::BuilderCore> state_;
    GraphId graph_id_;
    std::source_location location_;
    std::vector<std::pair<GraphId, NodeId>> upstreams_;
};

template <class TOut>
    requires (detail::OutputValueType<TOut> || std::is_void_v<TOut>)
ComputeSpec<TOut> GraphBuilder::compute(std::source_location location) {
    auto core = detail::require_live_builder(core_);
    return ComputeSpec<TOut>(core_, detail::builder_graph_id(*core), location);
}

} // namespace graph
