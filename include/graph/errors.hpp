#pragma once

#include "types.hpp"

#include <exception>
#include <source_location>
#include <stdexcept>
#include <string>
#include <vector>

namespace graph {

struct Diagnostic {
    std::string code;
    NodeId node = kInvalidNode;
    std::source_location location{};
    std::string message;
};

class BuildError : public std::runtime_error {
public:
    explicit BuildError(std::vector<Diagnostic> diagnostics);

    const std::vector<Diagnostic>& diagnostics() const noexcept {
        return diagnostics_;
    }

private:
    std::vector<Diagnostic> diagnostics_;
};

class WrongGraphError : public std::logic_error {
public:
    using std::logic_error::logic_error;
};

class InvalidBuilderState : public std::logic_error {
public:
    using std::logic_error::logic_error;
};

// Thrown when a required external input node has no value at start(), when
// RunInputs binds the same port more than once, or when a binding is applied
// to a node that is not an external input port.
class InputError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class UpstreamFailed : public std::runtime_error {
public:
    UpstreamFailed(NodeId root, std::exception_ptr error);

    NodeId root() const noexcept { return root_; }
    std::exception_ptr root_error() const noexcept { return error_; }

private:
    NodeId root_;
    std::exception_ptr error_;
};

class RunCancelled : public std::runtime_error {
public:
    explicit RunCancelled(NodeId node);

    NodeId node() const noexcept { return node_; }

private:
    NodeId node_;
};

} // namespace graph
