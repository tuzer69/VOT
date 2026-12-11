// Общие примитивы VOT: ошибки, отмена, текст, пути, SHA-256, JSON на диске.
// Всё, что зависит от ОС, объявлено в platform.hpp и реализовано в platform_*.cpp.
#pragma once

#include <atomic>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "../../third_party/nlohmann/json.hpp"

namespace vot {

namespace fs = std::filesystem;
using Json = nlohmann::ordered_json;

// Ошибка с текстом для пользователя (UTF-8, по-русски).
struct Error : std::runtime_error {
  using std::runtime_error::runtime_error;
};

// Работа прервана командой «Остановить». Это не ошибка файла.
struct Cancelled : std::exception {
  const char* what() const noexcept override { return "Остановлено."; }
};

// Отмена партии. cancel() один раз вызывает зарегистрированные обработчики
// (например, завершение дочернего процесса) и остаётся взведённым.
// Обработчик должен быть коротким и не обращаться к этому же токену.
class CancelToken {
 public:
  void cancel();
  bool cancelled() const { return cancelled_.load(); }
  void check() const {
    if (cancelled()) throw Cancelled();
  }
  // Обработчик, зарегистрированный после отмены, вызывается сразу.
  int subscribe(std::function<void()> handler);
  void unsubscribe(int id);

 private:
  std::atomic<bool> cancelled_{false};
  std::mutex mutex_;
  std::map<int, std::function<void()>> handlers_;
  int next_ = 1;
};

// Пути и текст. Внутри программы пути — fs::path, наружу (JSON, окно, аргументы) — UTF-8.
std::string to_utf8(const fs::path& path);
fs::path from_utf8(std::string_view text);

// Ключ сравнения путей: нормализованный путь, на Windows без учёта регистра.
std::string path_key(const fs::path& path);
// child совпадает с parent или лежит внутри него (лексически, по правилам ОС).
bool is_inside(const fs::path& parent, const fs::path& child);

std::string sha256_hex(std::string_view data);
class Sha256 {
 public:
  Sha256();
  void update(const void* data, size_t size);
  std::string hex();

 private:
  void block(const uint8_t* p);
  uint32_t h_[8];
  uint8_t buffer_[64];
  uint64_t total_ = 0;
  size_t used_ = 0;
};

std::string new_uuid();              // случайный UUID v4 в нижнем регистре
bool is_uuid(std::string_view text);
std::string iso_now();               // 2026-12-10T06:40:00.123Z
std::string mask_secrets(std::string text);  // прячет адреса http(s)/socks5 в сообщениях

// JSON на диске. Запись атомарна: временный файл рядом и замена.
std::optional<Json> try_read_json(const fs::path& file);  // нет файла или он повреждён → nullopt
void write_json_atomic(const fs::path& file, const Json& value);
void write_file_atomic(const fs::path& file, std::string_view bytes);
std::string read_text(const fs::path& file);
void write_text_new(const fs::path& file, std::string_view text);  // отказ, если файл уже есть

}  // namespace vot
