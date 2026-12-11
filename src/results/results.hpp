// Результаты: где лежит состояние, как подтверждается готовый файл, как публикация переживает сбой.
// Квитанции не зависят от аудиокэша и журнала: по ним программа узнаёт собственный результат.
#pragma once

#include <set>

#include "../core/core.hpp"
#include "../core/platform.hpp"
#include "../media/media.hpp"

namespace vot::results {

enum class Voice { live, standard };
std::string voice_name(Voice voice);
std::optional<Voice> parse_voice(std::string_view name);

// Расположение приложения: всё своё оно держит рядом с собой. В папке state — настройки, аккаунты, квитанции,
// отчёты, кэш озвучки и журнал; в папке bin — FFmpeg, FFprobe и cloudflared.
struct Layout {
  fs::path home;
  fs::path bin;

  fs::path state() const { return home / "state"; }
  media::Tools tools() const;
  // Папка программы. Переменные окружения VOT_HOME и VOT_BIN задают папку приложения и папку инструментов
  // явно: так проверки и разработчик запускают программу из каталога сборки.
  static Layout discover();
};

struct Receipt {
  std::string source_hash;
  std::string language;  // язык для неразмеченных дорожек, с которым получен результат
  std::string output_hash;
  Voice voice = Voice::live;
  double seconds = 0;
  int audio = 0;
  int confirmed_live_tracks = 0;
  std::string target = "ru";  // язык перевода
};

void write_receipt(const Layout& layout, const Receipt& receipt);

// Существующий файл с хешем output_hash — наш результат для этого исходника, языка и режима.
// Иначе бросает Error: чужой или изменённый файл остаётся на месте.
// target — язык перевода: результат на другом языке под тем же именем считается чужим файлом.
void confirm_existing(const Layout& layout, Voice voice, const std::string& source_hash, const std::string& language,
                      const std::string& output_hash, int expected_live_tracks, const std::string& target = "ru");

// Папка результата по умолчанию внутри источника: VOT. Обход источника её пропускает.
std::string default_output_name();

// Расширения, которые обход папки считает видео, и расширения, под которыми результат сохраняет имя.
bool is_video_file(const fs::path& file);
bool keeps_container(const fs::path& file);

// Ключ папки результата: SHA-256 пути в нижнем регистре.
std::string folder_key(const fs::path& output);

// Папки результата прежних запусков (path_key) по отчётам партий.
std::set<std::string> previous_destinations(const Layout& layout);

// Незаконченные публикации одной папки результата. Вызывающий держит блокировку этой папки.
class Staging {
 public:
  Staging(const Layout& layout, fs::path output);

  // Удаляет временные видео, оставшиеся после сбоя.
  void recover();

  struct Slot {
    fs::path temp;    // куда собирать видео: скрытое имя рядом с целевым
    fs::path record;  // запись о намерении в рабочем каталоге
  };
  Slot begin(const fs::path& target);
  void end(const Slot& slot) noexcept;
  // Удаляет рабочий каталог партии.
  void close() noexcept;

 private:
  void recover_directory(const fs::path& directory);
  fs::path output_;
  fs::path work_;
};

// Минимальный отчёт партии. Пишется всегда: по нему следующий запуск исключает папки результата из обхода.
class Report {
 public:
  Report(const Layout& layout, Json header);
  void add(Json item);
  // extra — дополнительные поля отчёта (трафик, версия движка).
  void finish(bool stopped, const Json& extra = Json::object());
  const fs::path& file() const { return file_; }

 private:
  void save();
  std::mutex mutex_;
  fs::path file_;
  Json data_;
};

}  // namespace vot::results
