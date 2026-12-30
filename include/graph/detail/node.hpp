#pragma once

#include "node_runtime.hpp"

#include <cstddef>

namespace graph::detail {

struct NodeModelBase;

// Invocation entry point stored in the type-erased node model and copied into
// the implementation's execution metadata at build time.
using NodeInvokeFn = void (*)(const NodeModelBase* model, NodeRuntimeView& run,
                              NodeId self);

using OutputDestroyFn = void (*)(void*) noexcept;

// Type-erased node invocation model stored in Plan. The hot invocation entry
// point is stored as a plain function pointer (copied into NodeExecInfo) so
// the per-node path avoids a vtable load from the model object.
struct NodeModelBase {
    explicit NodeModelBase(NodeInvokeFn fn = nullptr) noexcept
        : invoke_fn(fn) {}

    virtual ~NodeModelBase() = default;

    NodeInvokeFn invoke_fn = nullptr;
    // True for nodes that publish a readable value through their output
    // buffer; false for terminal void compute nodes.
    virtual bool has_readable_output() const noexcept = 0;
    // Storage required for this node's output in the per-run output arena.
    virtual std::size_t output_size() const noexcept = 0;
    virtual std::size_t output_alignment() const noexcept = 0;
    // Destroys an output constructed in the arena; null for trivial types.
    virtual OutputDestroyFn output_destroy() const noexcept = 0;
};

} // namespace graph::detail
