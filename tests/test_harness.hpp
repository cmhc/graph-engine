#pragma once

#include "graph/graph.hpp"

#include <array>
#include <chrono>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace test_support {

using namespace graph;

struct TestFailure : std::runtime_error {
    using std::runtime_error::runtime_error;
};

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                    \
            throw TestFailure(std::string("CHECK failed: ") + #condition +     \
                              " at " + __FILE__ + ":" +                        \
                              std::to_string(__LINE__));                       \
        }                                                                      \
    } while (false)

#define CHECK_THROWS_AS(expression, ExceptionType)                             \
    do {                                                                       \
        bool caught_expected_ = false;                                         \
        try {                                                                  \
            (void)(expression);                                                \
        } catch (const ExceptionType&) {                                       \
            caught_expected_ = true;                                           \
        } catch (const std::exception& other_) {                               \
            throw TestFailure(std::string("wrong exception for ") +            \
                              #expression + ": " + other_.what());             \
        }                                                                      \
        if (!caught_expected_) {                                               \
            throw TestFailure(std::string("expected ") + #ExceptionType +      \
                              " from " + #expression);                         \
        }                                                                      \
    } while (false)

using TestFn = void (*)();

struct TestCase {
    const char* name;
    TestFn fn;
};

std::vector<TestCase>& test_registry();

struct TestRegistrar {
    TestRegistrar(const char* name, TestFn fn);
};

#define TEST(name)                                                             \
    void test_##name();                                                        \
    const TestRegistrar registrar_##name(#name, &test_##name);                 \
    void test_##name()

struct CustomError : std::runtime_error {
    explicit CustomError(int c) : std::runtime_error("custom error"), code(c) {}
    int code;
};

struct MoveOnly {
    MoveOnly() : value(std::make_unique<int>(0)) {}
    explicit MoveOnly(int v) : value(std::make_unique<int>(v)) {}
    MoveOnly(MoveOnly&&) noexcept = default;
    MoveOnly& operator=(MoveOnly&&) noexcept = default;
    MoveOnly(const MoveOnly&) = delete;
    MoveOnly& operator=(const MoveOnly&) = delete;

    std::unique_ptr<int> value;
};

struct InputNode {
    std::array<double, 5> id{1, 2, 3, 4, 5};
    bool operator==(const InputNode& other) const = default;
};

inline void expect_original_error(const std::function<void()>& fn,
                                  int expected_code) {
    bool caught = false;
    try {
        fn();
    } catch (const CustomError& error) {
        caught = true;
        CHECK(error.code == expected_code);
    }
    CHECK(caught);
}

inline const Diagnostic* find_diagnostic(
    const BuildError& error, const std::string& code,
    std::optional<NodeId> node = std::nullopt) {
    for (const Diagnostic& diagnostic : error.diagnostics()) {
        if (diagnostic.code == code &&
            (!node.has_value() || diagnostic.node == *node)) {
            return &diagnostic;
        }
    }
    return nullptr;
}

// Generous upper bound for test synchronization so slow sanitizer/CI runs do
// not flake. Real regressions still fail, just after this timeout.
inline constexpr std::chrono::milliseconds kTestTimeout{10000};

// Polls `predicate` until it returns true or `timeout` elapses. Intended for
// observing states that have no condition variable of their own (for example
// Run::report() snapshots); prefer real notifications where available.
template <class Predicate>
bool wait_until(Predicate&& predicate,
                std::chrono::milliseconds timeout = kTestTimeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

} // namespace test_support
