// Общая пауза провайдера. Все запросы перевода и создания сессии, от любого аккаунта и любого работника,
// проходят через один RequestGate: он выдерживает интервал между запросами и ждёт, когда Яндекс ограничил
// частоту. Срок паузы хранится на диске и переживает перезапуск.
#pragma once

#include <functional>
#include <optional>

#include "../core/core.hpp"

namespace vot::provider {

inline constexpr int64_t kRateLimitFallbackMs = 5 * 60 * 1000;

// Сколько миллисекунд ждать по тексту ответа сервиса. 0 — это не ограничение частоты.
// Правила: «через 5 минут», «Retry-After: 45», «again in 1 hour», иначе 5 минут.
int64_t retry_delay_ms(std::string_view message);

class RequestGate {
 public:
  struct Clock {
    std::function<int64_t()> now_ms;                    // время UTC в миллисекундах
    std::function<void(int64_t, CancelToken*)> sleep;   // ожидание; при отмене бросает Cancelled
  };
  // state_file — куда записывается срок паузы: она действует и после перезапуска программы.
  explicit RequestGate(fs::path state_file, Clock clock = system_clock());

  // Ждёт конца паузы и интервала между запросами, затем резервирует место следующему запросу.
  void wait(CancelToken* cancel);
  // Яндекс ограничил частоту: пауза на delay_ms. Более длинная действующая пауза не сокращается.
  // Возвращает принятую длительность, если началась новая пауза.
  std::optional<int64_t> block(int64_t delay_ms);
  int64_t blocked_until_ms();

  static Clock system_clock();

 private:
  void restore();
  fs::path state_file_;
  Clock clock_;
  std::mutex mutex_;
  bool restored_ = false;
  int64_t blocked_until_ = 0, next_request_ = 0;
};

}  // namespace vot::provider
