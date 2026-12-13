/*
 * @file    test_harness.h
 * @brief   极简测试框架（不依赖 gtest）。
 */
#pragma once
#ifndef MEDIAFILTER2_TEST_HARNESS_H_
#define MEDIAFILTER2_TEST_HARNESS_H_

#include <cstdio>
#include <functional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace testfw
{

struct TestCase
{
    std::string name;
    std::function<void()> fn;
};

inline std::vector<TestCase>& registry()
{
    static std::vector<TestCase> cases;
    return cases;
}

inline int& failureCount()
{
    static int count = 0;
    return count;
}

struct Registrar
{
    Registrar(const char* name, std::function<void()> fn)
    {
        registry().push_back(TestCase{name, std::move(fn)});
    }
};

inline void reportFailure(const char* file, int line, const std::string& message)
{
    ++failureCount();
    std::fprintf(stderr, "    FAILED %s:%d  %s\n", file, line, message.c_str());
}

inline int runAll(const std::string& filter = std::string())
{
    size_t passed = 0;
    size_t executed = 0;
    for (const auto& testCase : registry())
    {
        if (!filter.empty() && testCase.name.find(filter) == std::string::npos)
            continue;
        ++executed;
        std::printf("[ RUN      ] %s\n", testCase.name.c_str());
        std::fflush(stdout);
        const int before = failureCount();
        try
        {
            testCase.fn();
        }
        catch (const std::exception& e)
        {
            reportFailure("<exception>", 0, e.what());
        }
        catch (...)
        {
            reportFailure("<exception>", 0, "unknown exception");
        }

        if (failureCount() == before)
        {
            ++passed;
            std::printf("[       OK ] %s\n", testCase.name.c_str());
        }
        else
        {
            std::printf("[  FAILED  ] %s\n", testCase.name.c_str());
        }
    }

    std::printf("\n%zu/%zu test case(s) passed, %d check(s) failed\n",
                passed, executed, failureCount());
    return failureCount() == 0 ? 0 : 1;
}

} // namespace testfw

#define TEST_CASE(name)                                          \
    static void name();                                          \
    static ::testfw::Registrar registrar_##name(#name, name);     \
    static void name()

#define CHECK(cond)                                              \
    do                                                           \
    {                                                            \
        if (!(cond))                                             \
        {                                                        \
            ::testfw::reportFailure(__FILE__, __LINE__,           \
                std::string("CHECK failed: ") + #cond);           \
        }                                                        \
    } while (0)

#define CHECK_EQ(actual, expected)                               \
    do                                                           \
    {                                                            \
        const auto& a_ = (actual);                               \
        const auto& e_ = (expected);                             \
        if (!(a_ == e_))                                         \
        {                                                        \
            std::ostringstream oss_;                             \
            oss_ << "CHECK_EQ failed: " #actual " == " #expected \
                 << " (" << a_ << " vs " << e_ << ")";           \
            ::testfw::reportFailure(__FILE__, __LINE__, oss_.str()); \
        }                                                        \
    } while (0)

#define CHECK_NEAR(actual, expected, eps)                        \
    do                                                           \
    {                                                            \
        const double a_ = static_cast<double>(actual);           \
        const double e_ = static_cast<double>(expected);         \
        if (!(a_ - e_ <= (eps) && e_ - a_ <= (eps)))             \
        {                                                        \
            std::ostringstream oss_;                             \
            oss_ << "CHECK_NEAR failed: " #actual " ~= " #expected \
                 << " (" << a_ << " vs " << e_ << ")";           \
            ::testfw::reportFailure(__FILE__, __LINE__, oss_.str()); \
        }                                                        \
    } while (0)

#endif // MEDIAFILTER2_TEST_HARNESS_H_
