#include "test_harness.hpp"

#include <iostream>

namespace test_support {

std::vector<TestCase>& test_registry() {
    static std::vector<TestCase> tests;
    return tests;
}

TestRegistrar::TestRegistrar(const char* name, TestFn fn) {
    test_registry().push_back({name, fn});
}

} // namespace test_support

int main() {
    using namespace test_support;

    int failures = 0;
    for (const TestCase& test : test_registry()) {
        try {
            test.fn();
            std::cout << "[PASS] " << test.name << '\n';
        } catch (const std::exception& error) {
            ++failures;
            std::cout << "[FAIL] " << test.name << ": " << error.what() << '\n';
        } catch (...) {
            ++failures;
            std::cout << "[FAIL] " << test.name << ": unknown exception\n";
        }
    }

    std::cout << '\n'
              << (test_registry().size() - static_cast<std::size_t>(failures))
              << '/' << test_registry().size() << " tests passed\n";
    return failures == 0 ? 0 : 1;
}
