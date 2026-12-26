/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once

/*
 * Lightweight zero-dependency C++17 unit test framework for nuddc-xmos-driver.
 * Designed for fast offline builds and direct CTest integration under MSVC /W4 /WX.
 */

#include <chrono>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <type_traits>
#include <vector>

namespace nuddc_test {

struct TestCase {
    const char* name;
    void (*fn)();
};

inline std::vector<TestCase>& Registry() {
    static std::vector<TestCase> tests;
    return tests;
}

inline int& CurrentTestFailures() {
    static int failures = 0;
    return failures;
}

struct Registrar {
    Registrar(const char* name, void (*fn)()) {
        Registry().push_back(TestCase{name, fn});
    }
};

template <typename T>
std::string FormatVal(const T& v) {
    std::ostringstream oss;
    if constexpr (std::is_same_v<T, uint8_t>) {
        oss << static_cast<unsigned int>(v);
    } else if constexpr (std::is_same_v<T, int8_t>) {
        oss << static_cast<int>(v);
    } else if constexpr (std::is_pointer_v<T>) {
        oss << static_cast<const void*>(v);
    } else if constexpr (std::is_enum_v<T>) {
        oss << static_cast<std::underlying_type_t<T>>(v);
    } else {
        oss << v;
    }
    return oss.str();
}

inline void RecordFailure(const char* file, int line, const std::string& msg) {
    ++CurrentTestFailures();
    std::cerr << "  [FAIL] " << file << ":" << line << ": " << msg << "\n";
}

inline bool CheckBool(bool cond, const char* expr, bool expected, const char* file, int line) {
    if (cond == expected) {
        return true;
    }
    std::ostringstream oss;
    oss << "Expected (" << expr << ") to be " << (expected ? "true" : "false");
    RecordFailure(file, line, oss.str());
    return false;
}

template <typename A, typename B>
bool CheckEq(const A& a, const B& b, const char* exprA, const char* exprB, const char* file, int line) {
    if (a == b) {
        return true;
    }
    std::ostringstream oss;
    oss << "Expected " << exprA << " == " << exprB
        << " (actual: " << FormatVal(a) << " vs " << FormatVal(b) << ")";
    RecordFailure(file, line, oss.str());
    return false;
}

template <typename A, typename B>
bool CheckNe(const A& a, const B& b, const char* exprA, const char* exprB, const char* file, int line) {
    if (a != b) {
        return true;
    }
    std::ostringstream oss;
    oss << "Expected " << exprA << " != " << exprB
        << " (both: " << FormatVal(a) << ")";
    RecordFailure(file, line, oss.str());
    return false;
}

template <typename A, typename B>
bool CheckLe(const A& a, const B& b, const char* exprA, const char* exprB, const char* file, int line) {
    if (a <= b) {
        return true;
    }
    std::ostringstream oss;
    oss << "Expected " << exprA << " <= " << exprB
        << " (actual: " << FormatVal(a) << " vs " << FormatVal(b) << ")";
    RecordFailure(file, line, oss.str());
    return false;
}

template <typename A, typename B>
bool CheckGe(const A& a, const B& b, const char* exprA, const char* exprB, const char* file, int line) {
    if (a >= b) {
        return true;
    }
    std::ostringstream oss;
    oss << "Expected " << exprA << " >= " << exprB
        << " (actual: " << FormatVal(a) << " vs " << FormatVal(b) << ")";
    RecordFailure(file, line, oss.str());
    return false;
}

template <typename A, typename B>
bool CheckLt(const A& a, const B& b, const char* exprA, const char* exprB, const char* file, int line) {
    if (a < b) {
        return true;
    }
    std::ostringstream oss;
    oss << "Expected " << exprA << " < " << exprB
        << " (actual: " << FormatVal(a) << " vs " << FormatVal(b) << ")";
    RecordFailure(file, line, oss.str());
    return false;
}

inline bool CheckNear(double a, double b, double tol,
                      const char* exprA, const char* exprB, const char* file, int line) {
    const double diff = std::fabs(a - b);
    if (diff <= tol) {
        return true;
    }
    std::ostringstream oss;
    oss << std::setprecision(12)
        << "Expected |" << exprA << " - " << exprB << "| <= " << tol
        << " (actual: " << a << " vs " << b << ", diff=" << diff << ")";
    RecordFailure(file, line, oss.str());
    return false;
}

inline int RunAllTests(const char* suiteName) {
    const auto& tests = Registry();
    int passed = 0;
    int failed = 0;

    std::cout << "=== Running Suite: " << suiteName << " (" << tests.size() << " tests) ===\n";
    for (const auto& tc : tests) {
        CurrentTestFailures() = 0;
        const auto t0 = std::chrono::steady_clock::now();
        tc.fn();
        const auto t1 = std::chrono::steady_clock::now();
        const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

        if (CurrentTestFailures() == 0) {
            ++passed;
            std::cout << "[PASS] " << tc.name << " ("
                      << std::fixed << std::setprecision(2) << ms << " ms)\n";
        } else {
            ++failed;
            std::cout << "[FAIL] " << tc.name << " ("
                      << CurrentTestFailures() << " assertion(s) failed)\n";
        }
    }

    std::cout << "=== Suite " << suiteName << ": " << passed << " passed, " << failed << " failed ===\n";
    return (failed == 0) ? 0 : 1;
}

}  // namespace nuddc_test

#define NUDDC_TEST(TestName)                                                    \
    static void NuddcTestFn_##TestName();                                       \
    static ::nuddc_test::Registrar NuddcTestReg_##TestName(                     \
        #TestName, &NuddcTestFn_##TestName);                                    \
    static void NuddcTestFn_##TestName()

#define NUDDC_EXPECT_TRUE(cond) \
    (::nuddc_test::CheckBool(static_cast<bool>(cond), #cond, true, __FILE__, __LINE__))

#define NUDDC_EXPECT_FALSE(cond) \
    (::nuddc_test::CheckBool(static_cast<bool>(cond), #cond, false, __FILE__, __LINE__))

#define NUDDC_ASSERT_TRUE(cond)                                                 \
    if (!::nuddc_test::CheckBool(static_cast<bool>(cond), #cond, true, __FILE__, __LINE__)) { \
        return;                                                                 \
    } else (void)0

#define NUDDC_EXPECT_EQ(a, b) \
    (::nuddc_test::CheckEq((a), (b), #a, #b, __FILE__, __LINE__))

#define NUDDC_EXPECT_NE(a, b) \
    (::nuddc_test::CheckNe((a), (b), #a, #b, __FILE__, __LINE__))

#define NUDDC_EXPECT_LE(a, b) \
    (::nuddc_test::CheckLe((a), (b), #a, #b, __FILE__, __LINE__))

#define NUDDC_EXPECT_GE(a, b) \
    (::nuddc_test::CheckGe((a), (b), #a, #b, __FILE__, __LINE__))

#define NUDDC_EXPECT_LT(a, b) \
    (::nuddc_test::CheckLt((a), (b), #a, #b, __FILE__, __LINE__))

#define NUDDC_EXPECT_NEAR(a, b, tol) \
    (::nuddc_test::CheckNear(static_cast<double>(a), static_cast<double>(b), static_cast<double>(tol), #a, #b, __FILE__, __LINE__))

#define NUDDC_TEST_MAIN(SuiteName) \
    int main() { return ::nuddc_test::RunAllTests(SuiteName); }
