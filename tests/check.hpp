// A very small test harness: no dependencies, one executable, one line per failure.
#pragma once

#include <cmath>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace check {

struct Case {
    const char* name;
    std::function<void()> fn;
};

inline std::vector<Case>& cases() {
    static std::vector<Case> all;
    return all;
}
inline int& failures() {
    static int n = 0;
    return n;
}

struct Registrar {
    Registrar(const char* name, std::function<void()> fn) { cases().push_back({name, std::move(fn)}); }
};

inline void fail(const char* file, int line, const std::string& what) {
    ++failures();
    std::printf("    FAILED %s:%d: %s\n", file, line, what.c_str());
}

}  // namespace check

#define TEST(name)                                              \
    static void test_##name();                                  \
    static check::Registrar registrar_##name(#name, test_##name); \
    static void test_##name()

#define CHECK(cond)                                           \
    do {                                                      \
        if (!(cond)) check::fail(__FILE__, __LINE__, #cond);  \
    } while (0)

// |a - b| <= tol, reporting both values on failure.
#define CHECK_NEAR(a, b, tol)                                                                          \
    do {                                                                                               \
        const double va_ = double(a), vb_ = double(b);                                                 \
        if (!(std::abs(va_ - vb_) <= double(tol)))                                                     \
            check::fail(__FILE__, __LINE__,                                                            \
                        std::string(#a " ~= " #b ": ") + std::to_string(va_) + " vs " + std::to_string(vb_)); \
    } while (0)
