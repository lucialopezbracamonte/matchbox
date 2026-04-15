#pragma once
// Minimal test harness. Zero dependencies on purpose: invariants, differential
// fuzzing, and unit tests should all be simple enough to read in one sitting.

#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace harness {

struct Registry {
    std::vector<std::pair<std::string, std::function<void()>>> tests;
    int failures = 0;
    const char* current = nullptr;

    static Registry& get() { static Registry r; return r; }
};

struct Registrar {
    Registrar(const char* name, std::function<void()> fn) {
        Registry::get().tests.emplace_back(name, std::move(fn));
    }
};

#define TEST(name)                                                        \
    static void test_##name();                                            \
    static ::harness::Registrar reg_##name(#name, test_##name);           \
    static void test_##name()

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d in %s: %s\n", __FILE__, __LINE__,   \
                        ::harness::Registry::get().current, #cond);       \
            ++::harness::Registry::get().failures;                        \
        }                                                                 \
    } while (0)

#define CHECK_EQ(a, b)                                                    \
    do {                                                                  \
        auto va = (a); auto vb = (b);                                     \
        if (!(va == vb)) {                                                \
            std::printf("  FAIL %s:%d in %s: %s == %s (%lld vs %lld)\n",  \
                        __FILE__, __LINE__,                               \
                        ::harness::Registry::get().current, #a, #b,       \
                        (long long)va, (long long)vb);                    \
            ++::harness::Registry::get().failures;                        \
        }                                                                 \
    } while (0)

inline int run_all() {
    auto& r = Registry::get();
    for (auto& [name, fn] : r.tests) {
        r.current = name.c_str();
        fn();
    }
    if (r.failures == 0) {
        std::printf("OK: %zu tests passed\n", r.tests.size());
        return 0;
    }
    std::printf("FAILED: %d check(s) across %zu tests\n", r.failures, r.tests.size());
    return 1;
}

} // namespace harness
