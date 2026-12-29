// SPDX-License-Identifier: AGPL-3.0-only
// Lightweight zero-dependency C++20 test harness for marmel-cpp unit and
// integration test suites.
#pragma once

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <exception>
#include <functional>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace marmel::test {

struct TestCase {
    std::string name;
    std::function<void()> fn;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> cases;
    return cases;
}

struct Registrar {
    Registrar(std::string name, std::function<void()> fn) {
        registry().push_back(TestCase{std::move(name), std::move(fn)});
    }
};

class AssertionFailure : public std::runtime_error {
public:
    explicit AssertionFailure(const std::string& msg) : std::runtime_error(msg) {}
};

template <typename T>
inline std::string to_debug_str(const T& v) {
    if constexpr (std::is_same_v<T, bool>) {
        return v ? "true" : "false";
    } else if constexpr (std::is_same_v<T, std::string>) {
        return "\"" + v + "\"";
    } else if constexpr (std::is_same_v<T, std::string_view>) {
        return "\"" + std::string(v) + "\"";
    } else if constexpr (std::is_convertible_v<T, std::string_view>) {
        return "\"" + std::string(std::string_view(v)) + "\"";
    } else if constexpr (std::is_arithmetic_v<T>) {
        return std::to_string(v);
    } else {
        std::ostringstream oss;
        oss << "<value>";
        return oss.str();
    }
}

inline int run_all(int argc, char** argv) {
    std::string filter;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--filter" && i + 1 < argc) {
            filter = argv[++i];
        } else if (!arg.empty() && arg[0] != '-') {
            filter = arg;
        }
    }

    int passed = 0;
    int failed = 0;
    int skipped = 0;
    auto t0 = std::chrono::steady_clock::now();

    for (const auto& tc : registry()) {
        if (!filter.empty() && tc.name.find(filter) == std::string::npos) {
            ++skipped;
            continue;
        }
        auto start = std::chrono::steady_clock::now();
        try {
            tc.fn();
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - start)
                          .count();
            std::cout << "[  PASS  ] " << tc.name << " (" << ms << "ms)\n";
            ++passed;
        } catch (const std::exception& e) {
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - start)
                          .count();
            std::cerr << "[  FAIL  ] " << tc.name << " (" << ms << "ms): " << e.what() << "\n";
            ++failed;
        } catch (...) {
            std::cerr << "[  FAIL  ] " << tc.name << ": unknown non-std exception\n";
            ++failed;
        }
    }

    auto total_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    std::cout << "\nSummary: " << passed << " passed, " << failed << " failed, "
              << skipped << " skipped (" << total_ms << "ms)\n";
    return failed == 0 ? 0 : 1;
}

} // namespace marmel::test

#define MARMEL_TEST(name)                                                               \
    static void marmel_test_fn_##name();                                                \
    static ::marmel::test::Registrar marmel_test_reg_##name(#name, marmel_test_fn_##name); \
    static void marmel_test_fn_##name()

#define MARMEL_TEST_MAIN()                     \
    int main(int argc, char** argv) {          \
        return ::marmel::test::run_all(argc, argv); \
    }

#define ASSERT_TRUE(cond)                                                               \
    do {                                                                                \
        if (!(cond)) {                                                                  \
            std::ostringstream _oss;                                                    \
            _oss << __FILE__ << ":" << __LINE__ << ": ASSERT_TRUE(" #cond ") failed";  \
            throw ::marmel::test::AssertionFailure(_oss.str());                         \
        }                                                                               \
    } while (0)

#define ASSERT_FALSE(cond) ASSERT_TRUE(!(cond))

#define ASSERT_EQ(a, b)                                                                 \
    do {                                                                                \
        const auto& _va = (a);                                                          \
        const auto& _vb = (b);                                                          \
        if (!(_va == _vb)) {                                                            \
            std::ostringstream _oss;                                                    \
            _oss << __FILE__ << ":" << __LINE__ << ": ASSERT_EQ(" #a ", " #b            \
                 << ") failed: got " << ::marmel::test::to_debug_str(_va)               \
                 << " vs " << ::marmel::test::to_debug_str(_vb);                        \
            throw ::marmel::test::AssertionFailure(_oss.str());                         \
        }                                                                               \
    } while (0)

#define ASSERT_NE(a, b)                                                                 \
    do {                                                                                \
        const auto& _va = (a);                                                          \
        const auto& _vb = (b);                                                          \
        if (_va == _vb) {                                                               \
            std::ostringstream _oss;                                                    \
            _oss << __FILE__ << ":" << __LINE__ << ": ASSERT_NE(" #a ", " #b            \
                 << ") failed: both equal " << ::marmel::test::to_debug_str(_va);       \
            throw ::marmel::test::AssertionFailure(_oss.str());                         \
        }                                                                               \
    } while (0)

#define ASSERT_CONTAINS(haystack, needle)                                               \
    do {                                                                                \
        std::string _h(haystack);                                                       \
        std::string _n(needle);                                                         \
        if (_h.find(_n) == std::string::npos) {                                         \
            std::ostringstream _oss;                                                    \
            _oss << __FILE__ << ":" << __LINE__ << ": expected \"" << _n                \
                 << "\" in \"" << _h << "\"";                                           \
            throw ::marmel::test::AssertionFailure(_oss.str());                         \
        }                                                                               \
    } while (0)

#define ASSERT_THROWS(expr, ex_type)                                                    \
    do {                                                                                \
        bool _caught = false;                                                           \
        try {                                                                           \
            (void)(expr);                                                               \
        } catch (const ex_type&) {                                                      \
            _caught = true;                                                             \
        }                                                                               \
        if (!_caught) {                                                                 \
            std::ostringstream _oss;                                                    \
            _oss << __FILE__ << ":" << __LINE__ << ": expected " #ex_type               \
                 << " from " #expr;                                                     \
            throw ::marmel::test::AssertionFailure(_oss.str());                         \
        }                                                                               \
    } while (0)
