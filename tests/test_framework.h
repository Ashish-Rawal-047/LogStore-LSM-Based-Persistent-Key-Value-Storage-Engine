#pragma once

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace lsm::test {

struct TestCase {
    std::string name;
    std::function<void()> fn;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> cases;
    return cases;
}

inline int registerTest(const std::string& name, std::function<void()> fn) {
    registry().push_back(TestCase{name, std::move(fn)});
    return 0;
}

struct TempDir {
    std::filesystem::path path;

    explicit TempDir(const std::string& prefix) {
        const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               ("lsm_lite_" + prefix + "_" + std::to_string(now));
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
    }

    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

inline void fail(const char* file, int line, const std::string& msg) {
    std::ostringstream oss;
    oss << file << ":" << line << ": Assertion failed: " << msg;
    throw std::runtime_error(oss.str());
}

inline int runAllTests(const std::string& suite_name) {
    std::cout << "[SUITE] " << suite_name << " (" << registry().size() << " tests)\n";
    int passed = 0;
    int failed = 0;

    for (const auto& tc : registry()) {
        try {
            tc.fn();
            ++passed;
            std::cout << "  [PASS] " << tc.name << "\n";
        } catch (const std::exception& ex) {
            ++failed;
            std::cerr << "  [FAIL] " << tc.name << " -> " << ex.what() << "\n";
        } catch (...) {
            ++failed;
            std::cerr << "  [FAIL] " << tc.name << " -> unknown exception\n";
        }
    }

    std::cout << "[SUMMARY] " << suite_name << ": " << passed << " passed, "
              << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}

}  // namespace lsm::test

#define TEST_CASE(name)                                                       \
    static void test_##name();                                                \
    static int reg_##name = ::lsm::test::registerTest(#name, test_##name);   \
    static void test_##name()

#define ASSERT_TRUE(cond)                                                     \
    do {                                                                      \
        if (!(cond)) {                                                        \
            ::lsm::test::fail(__FILE__, __LINE__, #cond);                     \
        }                                                                     \
    } while (false)

#define ASSERT_FALSE(cond) ASSERT_TRUE(!(cond))

#define ASSERT_EQ(a, b)                                                       \
    do {                                                                      \
        if (!((a) == (b))) {                                                  \
            std::ostringstream _oss;                                          \
            _oss << #a << " == " << #b;                                       \
            ::lsm::test::fail(__FILE__, __LINE__, _oss.str());                \
        }                                                                     \
    } while (false)

#define ASSERT_NE(a, b)                                                       \
    do {                                                                      \
        if (!((a) != (b))) {                                                  \
            std::ostringstream _oss;                                          \
            _oss << #a << " != " << #b;                                       \
            ::lsm::test::fail(__FILE__, __LINE__, _oss.str());                \
        }                                                                     \
    } while (false)

#define ASSERT_THROWS(expr)                                                   \
    do {                                                                      \
        bool _threw = false;                                                  \
        try {                                                                 \
            expr;                                                             \
        } catch (...) {                                                       \
            _threw = true;                                                    \
        }                                                                     \
        if (!_threw) {                                                        \
            ::lsm::test::fail(__FILE__, __LINE__,                             \
                              std::string("Expected exception from: ") + #expr); \
        }                                                                     \
    } while (false)
