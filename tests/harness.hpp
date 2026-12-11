// Небольшой каркас проверок: регистрация тестов и сравнения. Используется всеми файлами tests.
#pragma once

#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace vot::testing {

struct Failure : std::runtime_error {
  using std::runtime_error::runtime_error;
};
// Проверку нельзя выполнить в этой среде. Это не успех и не провал.
struct Skipped : std::runtime_error {
  using std::runtime_error::runtime_error;
};

#define CHECK(condition)                                                                              \
  do {                                                                                                \
    if (!(condition)) throw Failure(std::string(__FILE__) + ":" + std::to_string(__LINE__) + "  " #condition); \
  } while (0)

template <typename A, typename B>
inline void check_equal(const A& a, const B& b, const char* text, int line) {
  if (a == b) return;
  std::ostringstream message;
  message << "строка " << line << "  " << text << "  получено: " << a << "  ожидалось: " << b;
  throw Failure(message.str());
}
#define CHECK_EQ(a, b) check_equal((a), (b), #a " == " #b, __LINE__)

inline bool contains(const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; }

struct Test {
  const char* name;
  void (*body)();
};
inline std::vector<Test>& tests() {
  static std::vector<Test> all;
  return all;
}
struct Register {
  Register(const char* name, void (*body)()) { tests().push_back({name, body}); }
};
#define TEST(name)                         \
  void name();                             \
  Register register_##name(#name, name);   \
  void name()

}  // namespace vot::testing
