#pragma once

#include <cmath>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace proscenia::test {

struct TestCase {
    std::string name;
    std::function<void()> fn;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> cases;
    return cases;
}

inline int& failures() {
    static int count = 0;
    return count;
}

inline void register_test(const char* name, std::function<void()> fn) {
    registry().push_back(TestCase{name, std::move(fn)});
}

inline void check(bool cond, const char* expr, const char* file, int line) {
    if (!cond) {
        std::fprintf(stderr, "[FAIL] %s:%d: assertion failed: %s\n", file, line, expr);
        ++failures();
    }
}

inline void check_near(float a, float b, float eps, const char* file, int line) {
    if (std::fabs(a - b) > eps) {
        std::fprintf(stderr, "[FAIL] %s:%d: expected %f ~= %f (eps=%f)\n", file, line,
                     static_cast<double>(a), static_cast<double>(b), static_cast<double>(eps));
        ++failures();
    }
}

#define PROSCENIA_EXPECT(expr) ::proscenia::test::check((expr), #expr, __FILE__, __LINE__)
#define PROSCENIA_EXPECT_NEAR(a, b, eps) ::proscenia::test::check_near((a), (b), (eps), __FILE__, __LINE__)

} // namespace proscenia::test

void register_asset_tests();
void register_engine_tests();
void register_script_abi_tests();
#ifdef PROSCENIA_HAS_METAL
void register_metal_tests();
#endif
#ifdef PROSCENIA_HAS_AVAUDIO
void register_audio_tests();
#endif
#ifdef PROSCENIA_HAS_TYRANOR_COMPAT
void register_tyranor_compat_tests();
#endif
