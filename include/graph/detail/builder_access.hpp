#pragma once

#include "../errors.hpp"

#include <memory>

namespace graph::detail {

struct BuilderCore;

// Declaration proxies keep only a weak reference to the builder state so using
// a proxy after the builder was consumed or destroyed throws
// InvalidBuilderState instead of touching freed state.
inline constexpr char kBuilderUnavailable[] =
    "graph: builder has already been built or destroyed";

inline std::shared_ptr<BuilderCore> require_live_builder(
    const std::weak_ptr<BuilderCore>& state) {
    std::shared_ptr<BuilderCore> core = state.lock();
    if (!core) {
        throw InvalidBuilderState(kBuilderUnavailable);
    }
    return core;
}

} // namespace graph::detail
