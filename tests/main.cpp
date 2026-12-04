#include <cstring>

#include "check.hpp"

// Runs every test, or only those whose name contains argv[1].
int main(int argc, char** argv) {
    const char* filter = argc > 1 ? argv[1] : "";
    int ran = 0;
    for (const check::Case& c : check::cases()) {
        if (!std::strstr(c.name, filter)) continue;
        const int before = check::failures();
        std::printf("%s\n", c.name);
        c.fn();
        if (check::failures() != before) std::printf("  ^ %s failed\n", c.name);
        ++ran;
    }
    std::printf("\n%d test(s), %d failure(s)\n", ran, check::failures());
    return check::failures() == 0 && ran > 0 ? 0 : 1;
}
