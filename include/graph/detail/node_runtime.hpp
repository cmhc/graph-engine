#pragma once

#include "../context.hpp"
#include "../types.hpp"

#include <cstddef>
#include <cstdint>

namespace graph::detail {

struct NodeExecInfo;
class RunState;

// Non-owning runtime view handed to node models. It exposes only the narrow
// operations node callbacks need; the plan layout behind those operations is
// private to the implementation.
class NodeRuntimeView {
public:
    NodeRuntimeView() noexcept = default;

    // Resolves all upstream output pointers for `self` in one step. `out`
    // receives one pointer per dependency in declaration order; callers know
    // the dependency count at compile time (sizeof...(Ups)).
    void collect_inputs(NodeId self, const void** out) const;

    // Returns the preallocated, uninitialized output storage for `self`.
    // Value-producing callback nodes are guaranteed an arena slot by Plan
    // construction; input and void nodes never call this.
    void* output_buffer(NodeId self) const {
        return arena_ + output_offsets_[self];
    }

    RunContext context(NodeId self) const noexcept;

private:
    friend class RunState;

    const NodeExecInfo* exec_info_ = nullptr;
    const NodeId* upstreams_ = nullptr;
    const void* const* outputs_ = nullptr;
    std::byte* arena_ = nullptr;
    const std::uint64_t* output_offsets_ = nullptr;
    const RunState* state_ = nullptr;
};

} // namespace graph::detail
