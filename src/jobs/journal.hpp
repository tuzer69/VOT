// Необязательный журнал диагностики. Выключен по умолчанию; включается и выключается сразу.
// Пишет только разрешённые поля; адреса в текстах скрываются. Отчёт партии и квитанции
// от журнала не зависят.
#pragma once

#include "../core/core.hpp"

namespace vot::jobs {

class Journal {
 public:
  explicit Journal(fs::path directory);
  void set_enabled(bool enabled);
  // Новая папка действует со следующей записи; прежние файлы остаются на месте.
  void set_directory(fs::path directory);
  bool enabled() const { return enabled_.load(); }
  // Ничего не делает и не создаёт файлов, пока журнал выключен.
  void write(std::string_view event, const Json& fields = Json::object());

 private:
  fs::path directory_;
  std::atomic<bool> enabled_{false};
  std::mutex mutex_;
};

}  // namespace vot::jobs
