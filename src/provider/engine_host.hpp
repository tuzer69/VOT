// Загрузка движка перевода и работа с ним из программы. Движок — отдельный модуль с C ABI (vot_engine.h);
// здесь проверяется его версия интерфейса и шаги перевода получают привычный для C++ вид.
#pragma once

#include <memory>

#include "../core/platform.hpp"
#include "../network/transport.hpp"

namespace vot::provider {

struct Step {
  enum class Kind { waiting, finished, login_required, rate_limited, transient, failed, live_not_confirmed };
  Kind kind = Kind::transient;
  int remaining_seconds = 0;  // для waiting: через сколько повторить, по оценке сервиса
  int64_t retry_delay_ms = 0;  // для rate_limited
  bool retry_later = false;    // для failed: сервис просит повторить позже
  bool live_confirmed = false;
  std::string audio_url, translation_id;
};

// То, что движок получает от программы. Исключения из этих вызовов прерывают шаг и доходят до вызывающего.
class Host {
 public:
  virtual ~Host() = default;
  // with_account: добавить к запросу доступ аккаунта партии. NetworkError — запрос не выполнен.
  virtual network::Response post(const std::string& url, const network::Fields& headers, const std::string& body,
                                 bool with_account) = 0;
  virtual int64_t now() = 0;
  virtual std::string random_bytes(size_t count) { return platform::random_bytes(count); }
};

struct EngineInfo {
  std::string engine_version, sdk_version;
  unsigned abi_version = 0;
  bool target_languages = false;  // движок умеет озвучивать не только на русском
};

class Engine {
 public:
  // Загружает модуль и проверяет версию интерфейса. Бросает Error, если модуль не найден или несовместим.
  static std::unique_ptr<Engine> load(const fs::path& module, Host& host);
  virtual ~Engine() = default;
  virtual EngineInfo info() const = 0;
  // Один шаг перевода части. Потокобезопасен. target — язык озвучки; движок без поддержки выбора языка
  // переводит только на русский, для другого языка бросает Error.
  virtual Step translate(const std::string& url, double seconds, const std::string& language, bool live_voice,
                         const std::string& target = "ru") = 0;
};

}  // namespace vot::provider
