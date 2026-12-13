/*
 * @file    test_main.cpp
 * @brief   测试入口。
 */
#include <string>

#include "test_harness.h"

int main(int argc, char** argv)
{
    // 可选参数：按名字子串过滤测试，例如 ./mediafilter2_tests graph_runtime
    const std::string filter = argc > 1 ? argv[1] : std::string();
    return testfw::runAll(filter);
}
