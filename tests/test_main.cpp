#include <cstdio>

#include "check.h"

int main() {
  int failed_cases = 0;
  for (const auto& c : check::cases()) {
    const int before = check::failures();
    c.fn();
    const bool passed = check::failures() == before;
    std::printf("%s %s\n", passed ? "PASS" : "FAIL", c.name);
    if (!passed) ++failed_cases;
  }
  std::printf("\n%zu tests, %d failed\n", check::cases().size(), failed_cases);
  return failed_cases == 0 ? 0 : 1;
}
