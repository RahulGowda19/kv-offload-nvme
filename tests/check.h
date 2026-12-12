#pragma once

// Minimal test harness so the tests build with nothing but a C++17 compiler.

#include <cstdio>
#include <sstream>
#include <string>
#include <vector>

namespace check {

struct Case {
  const char* name;
  void (*fn)();
};

inline std::vector<Case>& cases() {
  static std::vector<Case> all;
  return all;
}

inline int& failures() {
  static int count = 0;
  return count;
}

struct Register {
  Register(const char* name, void (*fn)()) { cases().push_back({name, fn}); }
};

template <class A, class B>
void expect_eq(const A& a, const B& b, const char* ea, const char* eb,
               const char* file, int line) {
  if (a == b) return;
  std::ostringstream os;
  os << "  FAIL " << file << ":" << line << ": CHECK_EQ(" << ea << ", " << eb
     << ")\n       got " << a << " vs " << b << "\n";
  std::fputs(os.str().c_str(), stderr);
  ++failures();
}

}  // namespace check

#define TEST(name)                                         \
  static void name();                                      \
  static ::check::Register name##_registration(#name, name); \
  static void name()

#define CHECK(cond)                                                      \
  do {                                                                   \
    if (!(cond)) {                                                       \
      std::fprintf(stderr, "  FAIL %s:%d: CHECK(%s)\n", __FILE__, __LINE__, \
                   #cond);                                               \
      ++::check::failures();                                             \
    }                                                                    \
  } while (0)

#define CHECK_EQ(a, b) ::check::expect_eq((a), (b), #a, #b, __FILE__, __LINE__)
