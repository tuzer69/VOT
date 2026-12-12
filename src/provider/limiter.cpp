#include "limiter.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <limits>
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
  if (!std::regex_search(text, match, hint)) return kRateLimitFallbackMs;
  std::string unit = match[2].str();
  for (char& c : unit)
    if (c >= 'A' && c <= 'Z') c = char(c + 32);
  const int64_t unit_ms = unit == "мин" || unit == "min" ? 60000 :
                          unit == "час" || unit == "hour" ? 3600000 :
                          unit == "дн" || unit == "day" ? 86400000 : 1000;

  const std::string number = match[1].str();
  const size_t point = number.find('.');
  int64_t units = 0;
  const auto whole = std::from_chars(number.data(), number.data() + std::min(point, number.size()), units);
  if (whole.ec != std::errc{}) return kRateLimitFallbackMs;
  int64_t fraction_ms = 0;
  if (point != std::string::npos) {
    // Умножаем десятичную дробь с конца, чтобы сохранить точность до округления вверх.
    bool round_up = false;
    for (size_t i = number.size(); i > point + 1; --i) {
      const int64_t product = (number[i - 1] - '0') * unit_ms + fraction_ms;
      fraction_ms = product / 10;
      round_up |= product % 10 != 0;
    }
    fraction_ms += round_up;
  }
  if (units > (std::numeric_limits<int64_t>::max() - fraction_ms) / unit_ms) return kRateLimitFallbackMs;
  return std::max<int64_t>(1000, units * unit_ms + fraction_ms);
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
  if (until == saved->end() || !until->is_number_integer()) return;
  if (until->is_number_unsigned() && until->get<uint64_t>() > uint64_t(std::numeric_limits<int64_t>::max())) return;
  blocked_until_ = std::max(blocked_until_, until->get<int64_t>());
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

std::optional<int64_t> RequestGate::block(int64_t delay_ms) {
  std::lock_guard lock(mutex_);
  restore();
  const int64_t now = clock_.now_ms();
  const bool started = blocked_until_ <= now;
  constexpr int64_t margin = 1000;
  const int64_t available = std::numeric_limits<int64_t>::max() - std::max<int64_t>(now, 0);
  if (delay_ms > available - margin) delay_ms = kRateLimitFallbackMs;
  blocked_until_ = std::max(blocked_until_, now + std::min(delay_ms + margin, available));
  try {
    fs::create_directories(state_file_.parent_path());
    write_json_atomic(state_file_, Json{{"until", blocked_until_}});
  } catch (const std::exception&) {
    // Пауза действует и без записи; после перезапуска её напомнит сам сервис.
  }
  if (!started) return std::nullopt;
  return delay_ms;
}

int64_t RequestGate::blocked_until_ms() {
  std::lock_guard lock(mutex_);
  restore();
  return blocked_until_;
}

}  // namespace vot::provider
