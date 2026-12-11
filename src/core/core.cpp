#include "core.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <random>
#include <regex>
#include <sstream>

#include "platform.hpp"

namespace vot {

void CancelToken::cancel() {
  // Обработчики вызываются под блокировкой: unsubscribe дожидается их завершения,
  // поэтому обработчик никогда не работает с уже закрытым процессом.
  std::lock_guard lock(mutex_);
  if (cancelled_.exchange(true)) return;
  for (auto& [id, handler] : handlers_) handler();
}

int CancelToken::subscribe(std::function<void()> handler) {
  std::unique_lock lock(mutex_);
  if (cancelled_.load()) {
    lock.unlock();
    handler();
    return 0;
  }
  handlers_[next_] = std::move(handler);
  return next_++;
}

void CancelToken::unsubscribe(int id) {
  std::lock_guard lock(mutex_);
  handlers_.erase(id);
}

std::string to_utf8(const fs::path& path) {
  auto text = path.u8string();
  return std::string(text.begin(), text.end());
}

fs::path from_utf8(std::string_view text) { return fs::path(std::u8string(text.begin(), text.end())); }

static fs::path trimmed(const fs::path& path) {
  fs::path normal = path.lexically_normal();
  // lexically_normal оставляет завершающий разделитель («a/b/» → «a/b/»), для сравнения он лишний.
  if (!normal.has_filename() && normal.has_relative_path()) normal = normal.parent_path();
  return normal;
}

std::string path_key(const fs::path& path) {
  std::string key = to_utf8(trimmed(path));
  return platform::case_insensitive_paths() ? platform::lower(key) : key;
}

bool is_inside(const fs::path& parent, const fs::path& child) {
  const fs::path a = from_utf8(path_key(parent)), b = from_utf8(path_key(child));
  const fs::path rel = b.lexically_relative(a);
  if (rel.empty() || rel.is_absolute()) return false;  // разные корни
  return *rel.begin() != fs::path("..");
}

// ---- SHA-256 (FIPS 180-4) ----

static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

static inline uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

Sha256::Sha256()
    : h_{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19} {}

void Sha256::block(const uint8_t* p) {
  uint32_t w[64];
  for (int i = 0; i < 16; i++)
    w[i] = uint32_t(p[4 * i]) << 24 | uint32_t(p[4 * i + 1]) << 16 | uint32_t(p[4 * i + 2]) << 8 | p[4 * i + 3];
  for (int i = 16; i < 64; i++) {
    const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
    const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], h = h_[7];
  for (int i = 0; i < 64; i++) {
    const uint32_t t1 = h + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
    const uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
    h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
  }
  h_[0] += a; h_[1] += b; h_[2] += c; h_[3] += d; h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += h;
}

void Sha256::update(const void* data, size_t size) {
  const uint8_t* p = static_cast<const uint8_t*>(data);
  total_ += size;
  if (used_) {
    const size_t take = std::min(size, sizeof buffer_ - used_);
    std::memcpy(buffer_ + used_, p, take);
    used_ += take; p += take; size -= take;
    if (used_ < sizeof buffer_) return;
    block(buffer_);
    used_ = 0;
  }
  for (; size >= 64; p += 64, size -= 64) block(p);
  std::memcpy(buffer_, p, size);
  used_ = size;
}

std::string Sha256::hex() {
  const uint64_t bits = total_ * 8;
  const uint8_t one = 0x80, zero = 0;
  update(&one, 1);
  while (used_ != 56) update(&zero, 1);
  uint8_t length[8];
  for (int i = 0; i < 8; i++) length[i] = uint8_t(bits >> (56 - 8 * i));
  update(length, 8);
  static const char digits[] = "0123456789abcdef";
  std::string out;
  for (uint32_t v : h_)
    for (int shift = 28; shift >= 0; shift -= 4) out += digits[(v >> shift) & 15];
  return out;
}

std::string sha256_hex(std::string_view data) {
  Sha256 h;
  h.update(data.data(), data.size());
  return h.hex();
}

std::string new_uuid() {
  static std::mutex mutex;
  static std::random_device device;
  uint8_t b[16];
  {
    std::lock_guard lock(mutex);
    for (int i = 0; i < 16; i += 4) {
      const uint32_t v = device();
      std::memcpy(b + i, &v, 4);
    }
  }
  b[6] = (b[6] & 0x0f) | 0x40;
  b[8] = (b[8] & 0x3f) | 0x80;
  static const char digits[] = "0123456789abcdef";
  std::string out;
  for (int i = 0; i < 16; i++) {
    if (i == 4 || i == 6 || i == 8 || i == 10) out += '-';
    out += digits[b[i] >> 4];
    out += digits[b[i] & 15];
  }
  return out;
}

bool is_uuid(std::string_view text) {
  if (text.size() != 36) return false;
  for (size_t i = 0; i < 36; i++) {
    const char c = text[i];
    const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
    if (dash ? c != '-' : !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return true;
}

std::string iso_now() {
  using namespace std::chrono;
  const auto now = system_clock::now();
  const std::time_t seconds = system_clock::to_time_t(now);
  const auto ms = duration_cast<milliseconds>(now.time_since_epoch()).count() % 1000;
  std::tm utc{};
#ifdef _WIN32
  gmtime_s(&utc, &seconds);
#else
  gmtime_r(&seconds, &utc);
#endif
  char text[64];
  std::snprintf(text, sizeof text, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", utc.tm_year + 1900, utc.tm_mon + 1,
                utc.tm_mday, utc.tm_hour, utc.tm_min, utc.tm_sec, int(ms));
  return text;
}

std::string mask_secrets(std::string text) {
  static const std::regex address("(?:https?|socks5h?)://\\S+", std::regex::icase | std::regex::optimize);
  return std::regex_replace(text, address, "[адрес скрыт]");
}

std::string read_text(const fs::path& file) {
  std::ifstream in(platform::long_path(file), std::ios::binary);
  if (!in) throw Error("Не удалось прочитать файл " + to_utf8(file.filename()) + ".");
  std::ostringstream text;
  text << in.rdbuf();
  return text.str();
}

std::optional<Json> try_read_json(const fs::path& file) {
  std::ifstream in(platform::long_path(file), std::ios::binary);
  if (!in) return std::nullopt;
  Json value = Json::parse(in, nullptr, false);
  if (value.is_discarded()) return std::nullopt;
  return value;
}

void write_json_atomic(const fs::path& file, const Json& value) { write_file_atomic(file, value.dump(2)); }

void write_file_atomic(const fs::path& file, std::string_view bytes) {
  fs::path temp = file;
  // Суффикс короткий: полный путь временного файла должен укладываться в MAX_PATH (260) там же, где и основной.
  temp += from_utf8("." + new_uuid().substr(0, 8) + ".tmp");
  {
    std::ofstream out(platform::long_path(temp), std::ios::binary);
    out.write(bytes.data(), std::streamsize(bytes.size()));
    out.flush();
    if (!out) {
      std::error_code ignored;
      fs::remove(platform::long_path(temp), ignored);
      throw Error("Не удалось записать " + to_utf8(file.filename()) + " (длина пути " +
                  std::to_string(fs::absolute(temp).native().size()) + " знаков).");
    }
  }
  try {
    platform::replace_file(temp, file);
  } catch (...) {
    std::error_code ignored;
    fs::remove(platform::long_path(temp), ignored);
    throw;
  }
}

void write_text_new(const fs::path& file, std::string_view text) {
  if (fs::exists(file)) throw Error("Файл уже существует: " + to_utf8(file.filename()) + ".");
  std::ofstream out(file, std::ios::binary);
  out.write(text.data(), std::streamsize(text.size()));
  out.flush();
  if (!out) throw Error("Не удалось записать " + to_utf8(file.filename()) + ".");
}

}  // namespace vot
