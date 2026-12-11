// Граница с операционной системой. Остальной код не знает о Win32 и POSIX.
#pragma once

#include <memory>

#include "core.hpp"

namespace vot::platform {

// Каталог исполняемого файла.
fs::path executable_dir();

// Реальный путь с раскрытием ссылок и junction. Несуществующий хвост пути добавляется как есть.
fs::path physical_path(const fs::path& path);

// Нижний регистр строки UTF-8, совместимый с String.prototype.toLowerCase прежнего клиента
// (от него зависит общий ключ блокировки папки результата).
std::string lower(std::string_view utf8);

// true на Windows: имена файлов сравниваются без учёта регистра.
bool case_insensitive_paths();

struct ProcessResult {
  int exit_code = -1;
  std::string out;  // stdout, не длиннее max_out
  std::string err;  // хвост stderr, не длиннее 2000 байт
};
// Запускает программу без окна и ждёт её. При отмене процесс завершается и бросается Cancelled.
// Аргументы — UTF-8. Если программа не запустилась, бросается Error.
ProcessResult run(const fs::path& exe, const std::vector<std::string>& args, CancelToken* cancel,
                  size_t max_out = 8 * 1024 * 1024, size_t max_err = 2000);

// Долго работающий дочерний процесс без окна (cloudflared). Вывод stdout и stderr приходит в on_output
// из служебного потока. Уничтожение объекта завершает процесс.
class Process {
 public:
  virtual ~Process() = default;
  virtual bool running() = 0;
};
std::unique_ptr<Process> spawn(const fs::path& exe, const std::vector<std::string>& args,
                               std::function<void(std::string_view)> on_output);

// Исключительное право на папку результата: два запуска программы не пишут в одну папку одновременно.
// На Windows это именованный канал \\.\pipe\vot-<key>.
class OutputLock {
 public:
  virtual ~OutputLock() = default;
};
// nullptr — папка уже обрабатывается другим процессом.
std::unique_ptr<OutputLock> lock_output(const std::string& key);

// Публикует готовый файл под именем target, только если имя свободно.
// Возвращает false, когда имя занято. temp и target лежат в одном каталоге.
// После успешной публикации temp может остаться второй ссылкой на файл — вызывающий его удаляет.
bool publish_new(const fs::path& temp, const fs::path& target);

// Путь, по которому файл открывается и при длине больше MAX_PATH (260 знаков).
// На Windows длинный путь получает префикс \\?\, в остальных случаях возвращается как есть.
fs::path long_path(const fs::path& path);

// Удаляет каталог со всем содержимым и не бросает исключений. Ссылки и junction внутри не раскрываются.
// Заменяет fs::remove_all: в libstdc++ для Windows тот зацикливается на файле с путём длиннее MAX_PATH.
void remove_tree(const fs::path& directory) noexcept;

// Атомарная замена файла (для служебных JSON).
void replace_file(const fs::path& temp, const fs::path& target);

std::string sha256_file(const fs::path& file, CancelToken* cancel);

// Шифрование для текущего пользователя Windows (DPAPI): расшифровать может только он и только на этом компьютере.
// unprotect бросает Error, если данные зашифрованы другим пользователем или повреждены.
std::string protect(std::string_view data);
std::string unprotect(std::string_view blob);

// Криптографически стойкие случайные байты.
std::string random_bytes(size_t count);

// Межпроцессная блокировка по имени. Ждёт, пока её освободит другой поток или процесс.
std::unique_ptr<OutputLock> lock_named(const std::string& name);

// Загруженный модуль (DLL). Выгружается при уничтожении объекта.
class Library {
 public:
  virtual ~Library() = default;
  virtual void* symbol(const char* name) = 0;  // nullptr, если такого имени нет
};
// Загружает модуль по полному пути. Бросает Error, если файла нет или он не загружается.
std::unique_ptr<Library> load_library(const fs::path& file);
// Имя файла модуля: vot-engine → vot-engine.dll на Windows.
std::string library_name(std::string_view base);

// Открывает адрес https:// в системном браузере.
void open_url(const std::string& url);

// Имя исполняемого файла инструмента: ffmpeg → ffmpeg.exe на Windows.
std::string tool_name(std::string_view name);

// Переменная окружения в UTF-8. Пустая строка — переменной нет или она пуста.
// На Windows читается в Юникоде: std::getenv вернул бы путь в кодировке системы.
std::string environment(const char* name);
// Задаёт переменную окружения этого процесса и его будущих дочерних процессов; пустое значение удаляет её.
void set_environment(const char* name, std::string_view value);

}  // namespace vot::platform
