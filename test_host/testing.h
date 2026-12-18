// A minimal test framework for the host tests: no downloads, no exceptions.
//
//   TEST(crc_of_known_frame) {
//     CHECK_EQ(rdc::modbus::crc16(data, 6), 0x0A84);
//     REQUIRE(ptr != nullptr);   // stops this test on failure
//   }
//
// Every test runs; a failed check prints file, line and the values, and the program exits
// with 1. Run one test or a group with a name filter: `test_guard power`.
#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <type_traits>

namespace rdtest {

struct TestCase {
  const char* name;
  void (*fn)();
  TestCase* next;
};

inline TestCase*& head() {
  static TestCase* h = nullptr;
  return h;
}

inline int& failures() {
  static int f = 0;
  return f;
}

struct Registrar {
  explicit Registrar(TestCase* tc) {
    TestCase** p = &head();
    while (*p) p = &(*p)->next;  // keep the order of definition
    *p = tc;
  }
};

inline void fail(const char* file, int line, const char* expr) {
  ++failures();
  std::printf("  FAIL %s:%d: %s\n", file, line, expr);
}

// Printing of values for CHECK_EQ.
inline void show(long long v) { std::printf("%lld", v); }
inline void show(unsigned long long v) { std::printf("%llu", v); }
inline void show(double v) { std::printf("%.9g", v); }
inline void show(const char* v) { std::printf("\"%s\"", v ? v : "(null)"); }
inline void show(bool v) { std::printf("%s", v ? "true" : "false"); }

template <typename T>
void show_any(const T& v) {
  if constexpr (std::is_same<T, bool>::value) {
    show(v);
  } else if constexpr (std::is_enum<T>::value) {
    show(static_cast<long long>(v));
  } else if constexpr (std::is_floating_point<T>::value) {
    show(static_cast<double>(v));
  } else if constexpr (std::is_integral<T>::value && std::is_signed<T>::value) {
    show(static_cast<long long>(v));
  } else if constexpr (std::is_integral<T>::value) {
    show(static_cast<unsigned long long>(v));
  } else if constexpr (std::is_convertible<T, const char*>::value) {
    show(static_cast<const char*>(v));
  } else {
    std::printf("(value)");
  }
}

template <typename A, typename B>
bool equal(const A& a, const B& b) {
  if constexpr (std::is_convertible<A, const char*>::value && std::is_convertible<B, const char*>::value &&
                !std::is_arithmetic<A>::value) {
    const char* x = a;
    const char* y = b;
    return (x == nullptr || y == nullptr) ? x == y : std::strcmp(x, y) == 0;
  } else if constexpr (std::is_enum<A>::value || std::is_enum<B>::value) {
    return a == b;
  } else if constexpr (std::is_integral<A>::value && std::is_integral<B>::value) {
    return static_cast<long long>(a) == static_cast<long long>(b);
  } else {
    return a == b;
  }
}

template <typename A, typename B>
bool check_eq(const A& a, const B& b, const char* file, int line, const char* ea, const char* eb) {
  if (equal(a, b)) return true;
  ++failures();
  std::printf("  FAIL %s:%d: %s == %s\n        got ", file, line, ea, eb);
  show_any(a);
  std::printf(" vs ");
  show_any(b);
  std::printf("\n");
  return false;
}

inline bool check_near(double a, double b, double tol, const char* file, int line, const char* ea,
                       const char* eb) {
  if (std::fabs(a - b) <= tol) return true;
  ++failures();
  std::printf("  FAIL %s:%d: %s ~= %s (tolerance %g)\n        got %.9g vs %.9g\n", file, line, ea,
              eb, tol, a, b);
  return false;
}

inline int run_all(int argc, char** argv) {
  const char* filter = argc > 1 ? argv[1] : nullptr;
  int ran = 0;
  int failed_tests = 0;
  for (TestCase* tc = head(); tc; tc = tc->next) {
    if (filter && std::strstr(tc->name, filter) == nullptr) continue;
    const int before = failures();
    tc->fn();
    ++ran;
    const bool ok = failures() == before;
    if (!ok) ++failed_tests;
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", tc->name);
  }
  std::printf("%d tests, %d failed\n", ran, failed_tests);
  return failed_tests == 0 && ran > 0 ? 0 : 1;
}

}  // namespace rdtest

#define RDTEST_CAT2(a, b) a##b
#define RDTEST_CAT(a, b) RDTEST_CAT2(a, b)

#define TEST(name)                                                         \
  static void name();                                                      \
  static rdtest::TestCase RDTEST_CAT(name, _case){#name, name, nullptr};   \
  static rdtest::Registrar RDTEST_CAT(name, _reg)(&RDTEST_CAT(name, _case)); \
  static void name()

#define CHECK(cond) \
  ((cond) ? true : (rdtest::fail(__FILE__, __LINE__, #cond), false))
#define CHECK_EQ(a, b) rdtest::check_eq((a), (b), __FILE__, __LINE__, #a, #b)
#define CHECK_NEAR(a, b, tol) \
  rdtest::check_near(static_cast<double>(a), static_cast<double>(b), (tol), __FILE__, __LINE__, #a, #b)
#define REQUIRE(cond)                              \
  do {                                             \
    if (!(cond)) {                                 \
      rdtest::fail(__FILE__, __LINE__, #cond);     \
      return;                                      \
    }                                              \
  } while (0)
