// Проверка новой версии приложения: последний опубликованный релиз репозитория на GitHub сравнивается
// с версией этой сборки. Программа ничего не скачивает и не устанавливает: она сообщает о новой версии
// и открывает страницу релиза. Запрос идёт отдельным сетевым клиентом, без прокси и без доступа Яндекса.
#pragma once

#include <functional>
#include <mutex>

#include "../network/transport.hpp"
#include "../results/results.hpp"

namespace vot::updates {

// Репозиторий приложения (владелец/имя) и версия сборки. Задаются при сборке: VOT_REPOSITORY и версия проекта
// в CMakeLists.txt. Пустой репозиторий — проверять негде.
std::string repository();
std::string version();

// Новее ли версия latest, чем current. Сравниваются числа через точку; буква «v» в начале не учитывается.
bool newer(std::string_view latest, std::string_view current);

// Допустимые сроки между проверками, в днях: день, 3 дня, 7 дней, месяц. Другое значение заменяется на день.
int normal_interval(int days);

struct Status {
  std::string current;             // версия этой сборки
  std::string latest;              // последний релиз; пусто — ещё не известен
  bool available = false;          // вышла версия новее установленной
  std::string page;                // страница релиза на GitHub
  std::vector<std::string> lines;  // состояние по предложениям; русские строки, окно переводит их каталогом
  int64_t checked_at = 0;
};

struct Options {
  results::Layout layout;
  std::string repository;  // владелец/имя
  std::string version;
  std::string github = "https://api.github.com";
  std::function<int64_t()> now;  // секунды UTC; по умолчанию системные часы
};

class Checker {
 public:
  Checker(Options options, network::Transport& transport);
  // Пора ли проверять: с последней проверки прошёл выбранный срок, а после сбоя — отложенный час.
  bool due(int interval_days);
  // Спрашивает последний релиз. Сбой сети и лимит GitHub откладывают повтор; не бросает, кроме Cancelled.
  void check(CancelToken* cancel = nullptr);
  Status status();

 private:
  Options options_;
  network::Transport& transport_;
  std::mutex mutex_;
};

}  // namespace vot::updates
