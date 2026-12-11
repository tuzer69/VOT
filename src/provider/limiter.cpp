#include "limiter.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <regex>
#include <thread>

namespace vot::provider {

int64_t retry_delay_ms(std::string_view message) {
  const std::string text(message);
  static const std::regex limited("HTTP 429\\b|слишком много запросов|Слишком много запросов|too many requests", std::regex::icase);
  if (!std::regex_search(text, limited)) return 0;
  static const std::regex hint(
      "(?:через|retry-after\\s*:|retry\\s+(?:after|in)|again\\s+in)\\s*(\\d+(?:\\.\\d+)?)\\s*(сек|мин|час|дн|sec|min|hour|day)?",
      std::regex::icase);
  std::smatch match;
  if (!std::regex_search(text, match, hint)) return 300000;
  const std::string unit = match[2].matched ? match[2].str() : std::string();
  const auto has = [&](const char* a, const char* b) { return unit.find(a) != std::string::npos || unit.find(b) != std::string::npos; };
  const int64_t seconds = has("мин", "min") ? 60 : has("час", "hour") ? 3600 : has("дн", "day") ? 86400 : 1;
  return std::max<int64_t>(1000, int64_t(std::ceil(std::stod(match[1].str()) * double(seconds) * 1000)));
}

RequestGate::Clock RequestGate::system_clock() {
  return {[] {
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
          },
          [](int64_t ms, CancelToken* cancel) {
            // Короткие отрезки, чтобы «Остановить» не ждала конца паузы.
            for (int64_t left = ms; left > 0; left -= 200) {
              if (cancel) cancel->check();
              std::this_thread::sleep_for(std::chrono::milliseconds(std::min<int64_t>(left, 200)));
            }
          }};
}

RequestGate::RequestGate(fs::path state_file, Clock clock) : state_file_(std::move(state_file)), clock_(std::move(clock)) {}

void RequestGate::restore() {
  if (restored_) return;
  restored_ = true;
  const auto saved = try_read_json(state_file_);
  if (!saved || !saved->is_object()) return;
  const auto until = saved->find("until");
  if (until != saved->end() && until->is_number()) blocked_until_ = std::max(blocked_until_, int64_t(until->get<double>()));
}

void RequestGate::wait(CancelToken* cancel) {
  for (;;) {
    int64_t remaining;
    {
      std::lock_guard lock(mutex_);
      restore();
      const int64_t now = clock_.now_ms();
      remaining = std::max(blocked_until_, next_request_) - now;
      if (remaining <= 0) {
        next_request_ = now + 1500;  // интервал между запросами всех работников
        return;
      }
    }
    if (cancel) cancel->check();
    clock_.sleep(std::min<int64_t>(remaining, 60000), cancel);
  }
}

bool RequestGate::block(int64_t delay_ms) {
  std::lock_guard lock(mutex_);
  restore();
  const int64_t now = clock_.now_ms();
  const bool started = blocked_until_ <= now;
  blocked_until_ = std::max(blocked_until_, now + delay_ms + 1000);
  try {
    fs::create_directories(state_file_.parent_path());
    write_json_atomic(state_file_, Json{{"until", blocked_until_}});
  } catch (const std::exception&) {
    // Пауза действует и без записи; после перезапуска её напомнит сам сервис.
  }
  return started;
}

int64_t RequestGate::blocked_until_ms() {
  std::lock_guard lock(mutex_);
  restore();
  return blocked_until_;
}

}  // namespace vot::provider
