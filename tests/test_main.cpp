#include <cstdio>
#include <cstring>

#include "check.h"

// autoswap_tests [part-of-a-name] runs only the tests whose name contains it.
int main(int argc, char** argv) {
  const char* filter = argc > 1 ? argv[1] : nullptr;
  int failed_cases = 0;
  std::size_t ran = 0;
  for (const auto& c : check::cases()) {
    if (filter && !std::strstr(c.name, filter)) continue;
    ++ran;
    const int before = check::failures();
    c.fn();
    const bool passed = check::failures() == before;
    std::printf("%s %s\n", passed ? "PASS" : "FAIL", c.name);
    if (!passed) ++failed_cases;
  }
  if (ran == 0) {
    std::printf("no test name contains \"%s\"\n", filter ? filter : "");
    return 1;
  }
  std::printf("\n%zu tests, %d failed\n", ran, failed_cases);
  return failed_cases == 0 ? 0 : 1;
}
