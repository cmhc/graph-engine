#pragma once

#include "types.hpp"

#include <concepts>
#include <type_traits>

namespace graph {

class GraphBuilder;
template <class TOut>
class InputHandle;
template <class TOut>
class ComputeSpec;
template <class TOut, class... Ups>
class ComputeDraft;

namespace detail {

struct InputHandleTag {};
struct SourceHandleTag {};
struct ComputeHandleTag {};

// Shared storage and accessors for the public handle types. The tag keeps
// InputHandle, SourceHandle and ComputeHandle distinct.
template <class TOut, class Tag>
class BasicHandle {
public:
    using output_type = TOut;

    constexpr GraphId graph() const noexcept { return graph_; }
    constexpr NodeId node() const noexcept { return node_; }

    friend constexpr bool operator==(const BasicHandle&,
                                     const BasicHandle&) = default;

protected:
    constexpr BasicHandle() noexcept = default;

    constexpr BasicHandle(GraphId graph, NodeId node) noexcept
        : graph_(graph),
          node_(node) {}

private:
    GraphId graph_ = 0;
    NodeId node_ = kInvalidNode;
};

} // namespace detail

// A typed reference to an external input port created by GraphBuilder::input<T>().
template <class TOut>
class InputHandle : public detail::BasicHandle<TOut, detail::InputHandleTag> {
public:
    using output_type = TOut;

    constexpr InputHandle() noexcept = default;

    friend constexpr bool operator==(const InputHandle&,
                                     const InputHandle&) = default;

private:
    friend class GraphBuilder;

    constexpr InputHandle(GraphId graph, NodeId node) noexcept
        : detail::BasicHandle<TOut, detail::InputHandleTag>(graph, node) {}
};

// A typed reference to a source node created by GraphBuilder::source<T>().
template <class TOut>
class SourceHandle : public detail::BasicHandle<TOut, detail::SourceHandleTag> {
public:
    using output_type = TOut;

    constexpr SourceHandle() noexcept = default;

    friend constexpr bool operator==(const SourceHandle&,
                                     const SourceHandle&) = default;

private:
    friend class GraphBuilder;

    constexpr SourceHandle(GraphId graph, NodeId node) noexcept
        : detail::BasicHandle<TOut, detail::SourceHandleTag>(graph, node) {}
};

// A typed reference to a compute node. TOut may be void, which denotes a
// terminal compute node without output data.
template <class TOut>
class ComputeHandle
    : public detail::BasicHandle<TOut, detail::ComputeHandleTag> {
public:
    using output_type = TOut;

    constexpr ComputeHandle() noexcept = default;

    friend constexpr bool operator==(const ComputeHandle&,
                                     const ComputeHandle&) = default;

private:
    template <class, class...>
    friend class ComputeDraft;

    constexpr ComputeHandle(GraphId graph, NodeId node) noexcept
        : detail::BasicHandle<TOut, detail::ComputeHandleTag>(graph, node) {}
};

template <class H>
using output_type_t = typename std::remove_cvref_t<H>::output_type;

// Types that can be stored in an external input port: plain object types that
// can actually be passed by value to input<T>(value) and RunInputs::bind().
template <class T>
concept InputValue = std::same_as<T, std::remove_cvref_t<T>> &&
                     std::is_object_v<T> && !std::is_array_v<T> &&
                     std::move_constructible<T>;

template <class H>
struct is_compute_handle : std::false_type {};

template <class T>
struct is_compute_handle<ComputeHandle<T>> : std::true_type {};

template <class H>
inline constexpr bool
    is_compute_handle_v = is_compute_handle<std::remove_cvref_t<H>>::value;

template <class H>
concept ComputeNodeHandle = is_compute_handle_v<H>;

template <class H>
struct is_output_handle : std::false_type {};

template <class T>
struct is_output_handle<InputHandle<T>>
    : std::bool_constant<!std::is_void_v<T>> {};

template <class T>
struct is_output_handle<SourceHandle<T>>
    : std::bool_constant<!std::is_void_v<T>> {};

template <class T>
struct is_output_handle<ComputeHandle<T>>
    : std::bool_constant<!std::is_void_v<T>> {};

template <class H>
inline constexpr bool
    is_output_handle_v = is_output_handle<std::remove_cvref_t<H>>::value;

// A node handle whose output can be read and depended upon by downstream nodes.
template <class H>
concept Producer = is_output_handle_v<H>;

} // namespace graph
