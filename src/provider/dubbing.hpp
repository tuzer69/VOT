// Перевод звуковой дорожки через VOT: подготовка, публикация по временной ссылке, опрос движка, скачивание,
// проверка и склейка частей. Реализует контракт очереди jobs::DubProvider.
#pragma once

#include "../jobs/batch.hpp"
#include "engine_host.hpp"
#include "limiter.hpp"

namespace vot::provider {

// Счётчики трафика партии. Служебные запросы идут выбранным маршрутом (напрямую или через SOCKS5),
// подготовленный звук отдаётся через Cloudflare, готовая озвучка скачивается напрямую.
struct Traffic {
  uint64_t control_calls = 0, control_sent = 0, control_received = 0, served = 0, downloaded = 0;
};

struct DubbingOptions {
  results::Layout layout;
  fs::path engine_module;  // модуль движка рядом с программой
  fs::path cloudflared;
  int jobs = 4;             // сколько частей переводится одновременно
  bool audio_cache = true;  // false — озвучка живёт только в рабочей папке партии
  fs::path cache_root;      // папка кэша озвучки; пусто — state\cache рядом с программой
  // Часы и ожидание общей паузы. Проверки подменяют их, чтобы не ждать по-настоящему.
  RequestGate::Clock clock = RequestGate::system_clock();
  bool allow_plain_http = false;  // только для проверок с локальным сервером
};

// Кэш озвучки в папке root: только файлы озвучки и записи о них в подпапках live и standard.
struct CacheUsage {
  uint64_t bytes = 0;
  uint64_t files = 0;  // файлы озвучки, без записей
};
CacheUsage cache_usage(const fs::path& root);
// Удаляет озвучку и записи о ней. Другие файлы в папке не трогает. Возвращает число удалённых файлов озвучки.
uint64_t clear_cache(const fs::path& root);

class Dubbing : public jobs::DubProvider {
 public:
  // control — маршрут служебных запросов. Бросает Error, если движок не загрузился.
  Dubbing(DubbingOptions options, network::Transport& control);
  ~Dubbing() override;

  fs::path obtain(const jobs::DubRequest& request, CancelToken& cancel) override;
  Json usage() override;

  Traffic traffic() const;
  EngineInfo engine() const;
  // Время UTC в миллисекундах, до которого действует пауза Яндекса; 0 — паузы нет.
  int64_t paused_until_ms();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace vot::provider
