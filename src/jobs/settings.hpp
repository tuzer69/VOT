// Настройки окна, которые сохраняются между открытиями (state\settings.json рядом с программой).
// Секретов здесь нет: адрес прокси и данные входа хранятся отдельно.
#pragma once

#include "batch.hpp"

namespace vot::jobs {

struct Settings {
  std::string input;             // последний выбранный файл или папка
  std::string output;            // пусто — папка по умолчанию внутри источника
  std::string language = "auto"; // язык исходной дорожки: auto — по метке дорожки, без метки его распознаёт сервис
  std::string journal_dir;       // папка журнала диагностики; пусто — state\logs рядом с программой
  std::string cache_dir;         // папка кэша озвучки; пусто — state\cache рядом с программой. Действует со следующей партии
  std::string target = "ru";     // язык перевода; окно при каждом открытии начинает с русского
  std::string ui_language = "ru";  // язык интерфейса окна
  Voice voice = Voice::live;
  int jobs = 4;
  uint64_t limit = 0;            // 0 — все файлы
  bool journal = false;          // журнал диагностики
  bool audio_cache = true;       // кэш озвучки; действует со следующей партии
  bool check_updates = true;     // проверка новой версии приложения на GitHub
  int update_interval = 1;       // срок между проверками в днях: 1, 3, 7 или 30
  std::string account;           // аккаунт по умолчанию; действует со следующей партии
  std::string connection = "direct";  // direct — напрямую, custom — свой SOCKS5
  // Запасной аккаунт: если выбранный требует входа посреди партии, продолжить с другим действительным.
  // Паузу Яндекса это не обходит: она общая для всех аккаунтов.
  bool fallback_account = false;
  std::string theme = "light";   // оформление окна: light или dark
  std::vector<int> window;       // положение окна: x, y, ширина, высота, развёрнуто (0 или 1); пусто — по умолчанию

  // Отсутствующий или повреждённый файл и недопустимые значения дают значения по умолчанию.
  static Settings load(const results::Layout& layout);
  void save(const results::Layout& layout) const;
  BatchRequest request() const;
  // Папки журнала и кэша с учётом настроек.
  fs::path journal_directory(const results::Layout& layout) const;
  fs::path cache_directory(const results::Layout& layout) const;
};

}  // namespace vot::jobs
