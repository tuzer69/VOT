// Проверки переводов интерфейса: полнота файлов языков, подстановки и перевод сообщений,
// которые очередь и перевод присылают по-русски.
#include <cctype>
#include <set>

#include "../src/accounts/accounts.hpp"
#include "../src/i18n/catalog.hpp"
#include "fake_vot.hpp"
#include "support.hpp"

using namespace vot;
using namespace vot::testing;

namespace {

fs::path languages_directory() {
  std::vector<fs::path> places;
  // Исходники ищутся от каталога программы вверх: так проверки находят их и из каталога сборки, и из dist\tests.
  fs::path up = platform::executable_dir();
  for (int depth = 0; depth < 5 && up.has_relative_path(); depth++, up = up.parent_path())
    places.push_back(up / "src" / "desktop" / "lang");
  places.emplace_back(from_utf8(VOT_LANGUAGES));
  for (const fs::path& place : places) {
    std::error_code error;
    if (fs::exists(place / "ru.txt", error)) return place;
  }
  throw Skipped("нет файлов языков src/desktop/lang");
}

i18n::Catalog catalog_for(const char* code) {
  const fs::path directory = languages_directory();
  i18n::Catalog catalog;
  catalog.set_master(read_text(directory / "ru.txt"));
  catalog.set_language(read_text(directory / (std::string(code) + ".txt")));
  return catalog;
}

}  // namespace

TEST(every_interface_language_translates_every_string_with_the_same_placeholders) {
  const fs::path directory = languages_directory();
  const auto master = i18n::parse(read_text(directory / "ru.txt"));
  CHECK(master.size() > 150);
  CHECK(i18n::languages().size() >= 20u);
  CHECK_EQ(std::string(i18n::languages().front().code), "ru");
  std::string problems;
  for (const i18n::LanguageInfo& language : i18n::languages()) {
    const fs::path file = directory / (std::string(language.code) + ".txt");
    if (!fs::exists(file)) {
      problems += "\n       · нет файла " + to_utf8(file.filename());
      continue;
    }
    const auto entries = i18n::parse(read_text(file));
    for (const auto& [key, russian] : master) {
      const auto found = entries.find(key);
      if (found == entries.end() || found->second.empty()) {
        problems += "\n       · " + std::string(language.code) + ": нет перевода " + key;
      } else if (i18n::placeholders(found->second) != i18n::placeholders(russian)) {
        problems += "\n       · " + std::string(language.code) + ": другие подстановки в " + key;
      }
    }
    for (const auto& [key, text] : entries)
      if (!master.count(key)) problems += "\n       · " + std::string(language.code) + ": лишний ключ " + key;
  }
  if (!problems.empty()) throw Failure("файлы языков расходятся с ru.txt:" + problems);
}

TEST(catalog_translates_exact_strings_templates_and_nested_values) {
  i18n::Catalog catalog;
  catalog.set_master("a=Готово\nb=Часть {0} из {1} отправлена в VOT\nc=Часть {0} из {1} не переведена: {2}\n"
                     "d=Истёк срок ожидания перевода.\ne=Дорожка {0}: {1}\nf=Первая строка\\nвторая\n# заметка\n\nbad\n");
  // Без выбранного языка строки остаются русскими.
  CHECK_EQ(catalog.translate("Готово"), "Готово");
  catalog.set_language("a=Done\r\nb=Part {0} of {1} sent to VOT\nc=Part {0}/{1} failed: {2}\nd=Timed out.\ne=Track {0}: {1}\n"
                       "f=First line\\nsecond\n");
  CHECK_EQ(catalog.translate("Готово"), "Done");
  CHECK_EQ(catalog.translate("Часть 2 из 5 отправлена в VOT"), "Part 2 of 5 sent to VOT");
  // Подставленное значение переводится тем же каталогом, вложенность — тоже.
  CHECK_EQ(catalog.translate("Часть 1 из 3 не переведена: Истёк срок ожидания перевода."), "Part 1/3 failed: Timed out.");
  CHECK_EQ(catalog.translate("Дорожка 2: Часть 1 из 3 отправлена в VOT"), "Track 2: Part 1 of 3 sent to VOT");
  CHECK_EQ(catalog.translate("Первая строка\nвторая"), "First line\nsecond");
  // Неизвестная строка и строка, похожая на шаблон лишь началом, остаются как есть.
  CHECK_EQ(catalog.translate("Неизвестное сообщение сервиса"), "Неизвестное сообщение сервиса");
  CHECK_EQ(catalog.translate("Часть 2 из 5 потеряна"), "Часть 2 из 5 потеряна");
  CHECK_EQ(catalog.translate(""), "");
  CHECK_EQ(i18n::format("{1} и {0}, {2}", {"а", "б"}), "б и а, {2}");
  CHECK(i18n::placeholders("{2} {0} {2} {x} {") == std::vector<int>({0, 2}));
  // Возврат к русскому.
  catalog.set_language("");
  CHECK_EQ(catalog.translate("Готово"), "Готово");
}

TEST(messages_of_the_queue_translation_and_accounts_are_covered_by_the_catalog) {
  const i18n::Catalog english = catalog_for("en");
  const auto translated = [&](const std::string& russian) {
    const std::string result = english.translate(russian);
    if (result == russian) throw Failure("нет перевода для сообщения: " + russian);
    // В переводе не должно остаться русских букв (кроме подставленных значений, которых здесь нет).
    for (size_t i = 0; i + 1 < result.size(); i++)
      if (static_cast<unsigned char>(result[i]) == 0xD0 || static_cast<unsigned char>(result[i]) == 0xD1)
        throw Failure("перевод не полный: " + russian + " → " + result);
    return result;
  };
  // Проверка запуска: совпадение исходного языка и языка перевода.
  jobs::BatchRequest request;
  request.input = "x";
  request.language = request.target = "en";
  try {
    jobs::validate(request);
    throw Failure("запуск с одинаковыми языками не остановлен");
  } catch (const Error& failure) {
    CHECK(contains(translated(failure.what()), "the same (en)"));
  }
  // Состояния аккаунта.
  accounts::Account account;
  account.expires_at = 1800000000;
  translated(accounts::describe_state(account, 1790000000));
  account.renewable = true;
  account.next_renewal_at = 1795000000;
  CHECK(contains(translated(accounts::describe_state(account, 1790000000)), "next renewal"));
  account.renewable = false;
  account.state = accounts::State::expiring_soon;
  translated(accounts::describe_state(account, 1799000000));
  account.state = accounts::State::needs_login;
  translated(accounts::describe_state(account, 1790000000));
  account = {};
  translated(accounts::describe_state(account, 1790000000));
  translated("Яндекс ID вернул некорректный профиль. Повторите проверку позже.");
  translated("Вход изменился во время проверки. Повторите проверку.");
  CHECK(contains(translated("Не удалось проверить вход в Яндекс: HTTP 503."), "503"));

  // Все события настоящего перевода: целая дорожка, вторая дорожка в файле, кэш, готовый файл, ошибка сервиса.
  Stage stage;
  const fs::path source = stage.source_root / "two.mkv";
  fs::create_directories(stage.source_root);
  stage.ffmpeg({"-f", "lavfi", "-i", "color=s=64x64:r=5:d=6", "-f", "lavfi", "-i", "sine=f=330:d=6", "-f", "lavfi", "-i",
                "sine=f=550:d=6", "-map", "0:v", "-map", "1:a", "-map", "2:a", "-metadata:s:a:0", "language=eng",
                "-metadata:s:a:1", "language=fra", "-c:a", "aac", "-b:a", "32k", "-c:v", "libx264", "-preset", "ultrafast",
                to_utf8(source)});
  stage.video(stage.source_root / "ru.mp4");
  stage.foreign("plain.mp4", 6, "und");  // дорожка без метки языка: его распознаёт сервис
  std::vector<std::string> notes;
  const auto collect = [&](const std::unique_ptr<Stage::Run>& run) {
    std::lock_guard lock(run->mutex);
    notes.insert(notes.end(), run->notes.begin(), run->notes.end());
  };
  collect(stage.run(Voice::live));
  collect(stage.run(Voice::live));
  fs::remove(stage.root / "out" / "two.mkv");
  collect(stage.run(Voice::live));
  CHECK(notes.size() > 12);
  for (const std::string& note : notes) translated(note);
  bool tagged = false, untagged = false;
  for (const std::string& note : notes) {
    tagged = tagged || contains(translated(note), "source language — fr");
    untagged = untagged || contains(translated(note), "the translation service will recognize it");
  }
  CHECK(tagged && untagged);
  Stage failing;
  failing.foreign("a.mp4", 6);
  failing.service.answer = [](const Asked&, int, const std::string&) { return Answer::failed(""); };
  const auto failed = failing.run(Voice::live);
  CHECK(contains(translated(failed->recorder->status_of("a.mp4").substr(7)), "Yandex could not translate"));
}

namespace {

// Строковые литералы исходного текста: широкие (L"…") или обычные; стоящие подряд склеены, как их склеивает компилятор.
std::vector<std::string> literals(const std::string& code, bool wide) {
  std::vector<std::string> found;
  std::string current;
  bool pending = false;  // после литерала были только пробелы: следующий литерал продолжает его
  for (size_t i = 0; i < code.size();) {
    const char c = code[i];
    if (c == '/' && i + 1 < code.size() && code[i + 1] == '/') {
      while (i < code.size() && code[i] != '\n') i++;
      continue;
    }
    if (c == '/' && i + 1 < code.size() && code[i + 1] == '*') {
      const size_t end = code.find("*/", i + 2);
      i = end == std::string::npos ? code.size() : end + 2;
      continue;
    }
    const bool wide_start = c == 'L' && i + 1 < code.size() && code[i + 1] == '"' &&
                            (i == 0 || !(std::isalnum(static_cast<unsigned char>(code[i - 1])) || code[i - 1] == '_'));
    if (wide_start || c == '"' || c == '\'') {
      const char quote = wide_start ? '"' : c;
      std::string text;
      size_t j = i + (wide_start ? 2 : 1);
      for (; j < code.size() && code[j] != quote; j++) {
        if (code[j] != '\\' || j + 1 >= code.size()) {
          text += code[j];
          continue;
        }
        j++;
        text += code[j] == 'n' ? '\n' : code[j];
      }
      i = j + 1;
      if (c != '\'' && wide_start == wide) {
        current += text;
        pending = true;
      } else if (pending) {
        found.push_back(current);
        current.clear();
        pending = false;
      }
      continue;
    }
    if (pending && !std::isspace(static_cast<unsigned char>(c))) {
      found.push_back(current);
      current.clear();
      pending = false;
    }
    i++;
  }
  if (pending) found.push_back(current);
  return found;
}

bool has_russian_letters(const std::string& text) {
  for (size_t i = 0; i + 1 < text.size(); i++)
    if (static_cast<unsigned char>(text[i]) == 0xD0 || static_cast<unsigned char>(text[i]) == 0xD1) return true;
  return false;
}

}  // namespace

// Новая строка окна без записи в ru.txt осталась бы русской на всех языках приложения: каждая русская строка
// в исходном тексте окна должна быть в каталоге, а значит, по предыдущей проверке, и во всех языках.
TEST(every_russian_string_of_the_window_is_in_the_catalog) {
  const fs::path directory = languages_directory();
  const fs::path source = directory.parent_path() / "main.cpp";
  if (!fs::exists(source)) throw Skipped("нет исходного текста окна рядом с файлами языков");
  std::set<std::string> known;
  for (const auto& [key, russian] : i18n::parse(read_text(directory / "ru.txt"))) known.insert(russian);
  // Не подписи, а части русских событий партии, по которым окно узнаёт этап работы.
  const std::set<std::string> markers{"Контрольная сумма", "Перевод дорожки", "из кэша", "Готово частей: ", " из ", "отправлен",
                                      "Яндекс обрабатывает"};
  std::string problems;
  size_t checked = 0;
  for (const std::string& literal : literals(read_text(source), true)) {
    if (!has_russian_letters(literal) || markers.count(literal)) continue;
    checked++;
    if (!known.count(literal)) problems += "\n       · " + literal;
  }
  CHECK(checked > 100);
  if (!problems.empty()) throw Failure("строки окна без записи в ru.txt:" + problems);
}

// Строки состояния проверки обновлений составляет src/updates/updates.cpp, а окно переводит их каталогом.
// Каждая русская часть этих строк должна входить в запись ru.txt, иначе на других языках она осталась бы русской.
TEST(every_update_status_sentence_is_in_the_catalog) {
  const fs::path directory = languages_directory();
  const fs::path source = directory.parent_path().parent_path() / "updates" / "updates.cpp";
  if (!fs::exists(source)) throw Skipped("нет исходного текста проверки обновлений рядом с файлами языков");
  std::vector<std::string> known;
  for (const auto& [key, russian] : i18n::parse(read_text(directory / "ru.txt"))) known.push_back(russian);
  std::string problems;
  size_t checked = 0;
  for (const std::string& literal : literals(read_text(source), false)) {
    if (!has_russian_letters(literal)) continue;
    checked++;
    bool found = false;
    for (const std::string& russian : known) found = found || contains(russian, literal);
    if (!found) problems += "\n       · " + literal;
  }
  CHECK(checked >= 8);
  if (!problems.empty()) throw Failure("строки проверки обновлений без записи в ru.txt:" + problems);
  // Образцы целых строк переводятся полностью.
  const i18n::Catalog english = catalog_for("en");
  for (const char* sample : {"Установлена версия 0.1.0.", "Доступна новая версия: v0.2.0.", "Это последняя версия.",
                             "GitHub ответил не так, как ожидалось (код 500).", "У приложения пока нет опубликованных версий.",
                             "Адрес репозитория в этой сборке не задан."}) {
    const std::string translated = english.translate(sample);
    if (translated == sample || has_russian_letters(translated)) throw Failure(std::string("нет перевода строки состояния: ") + sample);
  }
}
