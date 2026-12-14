#pragma once

#include <chrono>
#include <functional>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace kestreldb::test {

struct TestCase {
  std::string name;
  std::function<void()> fn;
};

inline std::vector<TestCase>& Registry() {
  static std::vector<TestCase> cases;
  return cases;
}

struct Registrar {
  Registrar(const char* name, std::function<void()> fn) {
    Registry().push_back(TestCase{name, std::move(fn)});
  }
};

inline int RunAllTests(const char* suite_name) {
  std::cout << "\n[==========] Running " << Registry().size()
            << " tests from " << suite_name << "\n";
  int passed = 0;
  int failed = 0;
  auto suite_start = std::chrono::steady_clock::now();

  for (const auto& tc : Registry()) {
    auto t0 = std::chrono::steady_clock::now();
    try {
      tc.fn();
      auto t1 = std::chrono::steady_clock::now();
      double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
      std::cout << "[   PASS   ] " << tc.name << " (" << std::fixed
                << std::setprecision(2) << ms << " ms)\n";
      ++passed;
    } catch (const std::exception& ex) {
      std::cerr << "[   FAIL   ] " << tc.name << "\n"
                << "             " << ex.what() << "\n";
      ++failed;
    }
  }

  auto suite_end = std::chrono::steady_clock::now();
  double total_ms =
      std::chrono::duration<double, std::milli>(suite_end - suite_start).count();
  std::cout << "[==========] " << passed << " passed, " << failed << " failed ("
            << std::fixed << std::setprecision(2) << total_ms << " ms total)\n";
  return failed == 0 ? 0 : 1;
}

}  // namespace kestreldb::test

#define TEST(Name)                                                      \
  static void TestFn_##Name();                                          \
  static ::kestreldb::test::Registrar kReg_##Name(#Name, TestFn_##Name); \
  static void TestFn_##Name()

#define ASSERT_TRUE(cond)                                                 \
  do {                                                                    \
    if (!(cond)) {                                                        \
      std::ostringstream oss;                                             \
      oss << __FILE__ << ":" << __LINE__ << ": ASSERT_TRUE failed: "      \
          << #cond;                                                       \
      throw std::runtime_error(oss.str());                                \
    }                                                                     \
  } while (0)

#define ASSERT_EQ(a, b)                                                   \
  do {                                                                    \
    auto _va = (a);                                                       \
    auto _vb = (b);                                                       \
    if (!(_va == _vb)) {                                                  \
      std::ostringstream oss;                                             \
      oss << __FILE__ << ":" << __LINE__ << ": ASSERT_EQ failed: "        \
          << #a << " (" << _va << ") != " << #b << " (" << _vb << ")";    \
      throw std::runtime_error(oss.str());                                \
    }                                                                     \
  } while (0)

#define ASSERT_OK(status_expr)                                            \
  do {                                                                    \
    auto _st = (status_expr);                                             \
    if (!_st.ok()) {                                                      \
      std::ostringstream oss;                                             \
      oss << __FILE__ << ":" << __LINE__ << ": ASSERT_OK failed: "        \
          << _st.ToString();                                              \
      throw std::runtime_error(oss.str());                                \
    }                                                                     \
  } while (0)
