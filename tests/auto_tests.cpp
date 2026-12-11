// Проверки определения языка исходника и настроек папок: язык дорожки берётся из её метки, дорожку без метки
// распознаёт сервис; результаты и озвучка, полученные раньше с явно заданным языком, остаются своими;
// папки кэша и журнала берутся из настроек, кэш измеряется и очищается без чужих файлов.
#include <set>

#include "../src/jobs/journal.hpp"
#include "../src/jobs/settings.hpp"
#include "fake_vot.hpp"
#include "support.hpp"

using namespace vot;
using namespace vot::testing;

namespace {

struct Seen {
  std::unique_ptr<Recorder> recorder = std::make_unique<Recorder>();
  std::vector<std::string> notes;
  std::mutex mutex;
  bool noted(const std::string& part) {
    std::lock_guard lock(mutex);
    for (const std::string& note : notes)
      if (contains(note, part)) return true;
    return false;
  }
};

// Партия обычной озвучки на русский. language — как его задаёт вызывающий: auto в окне, код в консоли.
std::unique_ptr<Seen> translate(Stage& stage, const std::string& language, provider::DubbingOptions options) {
  auto seen = std::make_unique<Seen>();
  seen->recorder->on_note = [raw = seen.get()](size_t, const std::string& note) {
    std::lock_guard lock(raw->mutex);
    raw->notes.push_back(note);
  };
  provider::Dubbing dubbing(std::move(options), stage.service);
  BatchRequest request;
  request.input = stage.source_root;
  request.output = stage.root / "out";
  request.voice = Voice::standard;
  request.jobs = 2;
  request.language = language;
  Batch batch(stage.layout, request, *seen->recorder, nullptr, &dubbing, nullptr);
  batch.start();
  batch.wait();
  return seen;
}

size_t files_in(const fs::path& directory, const std::string& ending) {
  size_t count = 0;
  std::error_code error;
  for (fs::directory_iterator it(directory, error), end; !error && it != end; it.increment(error)) {
    const std::string name = to_utf8(it->path().filename());
    if (name.size() >= ending.size() && name.compare(name.size() - ending.size(), ending.size(), ending) == 0) count++;
  }
  return count;
}

}  // namespace

TEST(source_language_comes_from_the_track_tag_and_an_untagged_track_is_left_to_the_service) {
  CHECK_EQ(BatchRequest().language, "auto");
  CHECK_EQ(jobs::Settings().language, "auto");
  Stage stage;
  stage.foreign("plain.mp4", 6, "und");    // язык дорожки не указан
  stage.foreign("german.mkv", 6, "deu");   // язык известен по метке
  stage.foreign("russian.mp4", 6, "rus");  // дорожка уже на языке перевода

  const auto seen = translate(stage, "auto", stage.options());
  CHECK_EQ(seen->recorder->status_of("plain.mp4"), "done");
  CHECK_EQ(seen->recorder->status_of("german.mkv"), "done");
  CHECK_EQ(seen->recorder->status_of("russian.mp4"), "done");
  CHECK(seen->noted("язык исходника — de"));
  CHECK(seen->noted("язык не указан, его распознает сервис перевода"));
  CHECK(seen->noted("уже на языке перевода"));
  // В сервис ушли две дорожки: немецкая со своим языком, неразмеченная — с подсказкой SDK по умолчанию,
  // без принуждения к ней: язык такой дорожки сервис определяет сам.
  CHECK_EQ(stage.service.urls().size(), 2u);
  std::set<std::string> sources;
  for (const auto& call : stage.service.translations()) {
    sources.insert(call.asked.source);
    CHECK_EQ(call.asked.target, "ru");
  }
  CHECK(sources == (std::set<std::string>{"de", "en"}));
  // Русская дорожка осталась единственной: к файлу ничего не добавлено.
  int audio = 0;
  const Json info = stage.probe(stage.root / "out" / "russian.mp4");
  for (const Json& stream : info["streams"])
    if (media::is_audio(stream)) audio++;
  CHECK_EQ(audio, 1);
}

TEST(results_and_voice_over_made_with_an_explicit_source_language_stay_valid) {
  Stage stage;
  stage.foreign("clip.mp4", 6, "und");
  // Прежний запуск: язык дорожек без метки был задан явно.
  const auto before = translate(stage, "en", stage.options());
  CHECK_EQ(before->recorder->status_of("clip.mp4"), "done");
  const size_t asked = stage.service.translations().size();
  CHECK(asked > 0);

  // Теперь язык определяет программа: готовый файл подтверждается прежней квитанцией, запросов нет.
  const auto again = translate(stage, "auto", stage.options());
  CHECK_EQ(again->recorder->status_of("clip.mp4"), "verified");
  CHECK_EQ(stage.service.translations().size(), asked);

  // Файл удалён: он собирается заново из сохранённой озвучки, сервис не запрашивается.
  fs::remove(stage.root / "out" / "clip.mp4");
  const auto rebuilt = translate(stage, "auto", stage.options());
  CHECK_EQ(rebuilt->recorder->status_of("clip.mp4"), "done");
  CHECK(rebuilt->noted("Озвучка взята из кэша"));
  CHECK_EQ(stage.service.translations().size(), asked);

  // Чужой результат на том же месте по-прежнему не принимается за свой.
  Stage other;
  other.foreign("clip.mp4", 6, "und");
  fs::create_directories(other.root / "out");
  fs::copy_file(stage.root / "out" / "clip.mp4", other.root / "out" / "clip.mp4");
  const auto foreign = translate(other, "auto", other.options());
  CHECK(contains(foreign->recorder->status_of("clip.mp4"), "не совпадает с записью о завершении"));
  CHECK(other.service.translations().empty());
}

TEST(cache_folder_from_settings_is_used_measured_and_cleared_without_touching_other_files) {
  Stage stage;
  stage.foreign("clip.mp4", 6, "eng");
  jobs::Settings settings;
  const fs::path custom = stage.root / from_utf8("свой кэш");
  settings.cache_dir = to_utf8(custom);
  CHECK(settings.cache_directory(stage.layout) == custom);
  CHECK(jobs::Settings().cache_directory(stage.layout) == stage.layout.state() / "cache");

  provider::DubbingOptions options = stage.options();
  options.cache_root = settings.cache_directory(stage.layout);
  const auto seen = translate(stage, "auto", options);
  CHECK_EQ(seen->recorder->status_of("clip.mp4"), "done");
  // Озвучка лежит в выбранной папке, а не в state\cache.
  CHECK_EQ(files_in(custom / "standard", ".audio"), 1u);
  CHECK_EQ(files_in(stage.layout.state() / "cache" / "standard", ".audio"), 0u);

  uint64_t bytes = 0;
  std::error_code error;
  for (fs::directory_iterator it(custom / "standard", error), end; !error && it != end; it.increment(error)) bytes += fs::file_size(it->path());
  provider::CacheUsage usage = provider::cache_usage(custom);
  CHECK_EQ(usage.files, 1u);
  CHECK_EQ(usage.bytes, bytes);
  CHECK(usage.bytes > 0);

  // Посторонние файлы в выбранной папке в размер не входят и при очистке остаются.
  write_file_atomic(custom / "standard" / "notes.txt", "моё");
  write_file_atomic(custom / "other.audio", "не кэш");
  fs::create_directories(custom / "live");
  write_file_atomic(custom / "live" / "x.audio", "12345");
  write_file_atomic(custom / "live" / "x.audio.json", "{}");
  usage = provider::cache_usage(custom);
  CHECK_EQ(usage.files, 2u);
  CHECK_EQ(usage.bytes, bytes + 5 + 2);
  CHECK_EQ(provider::clear_cache(custom), 2u);
  usage = provider::cache_usage(custom);
  CHECK_EQ(usage.files, 0u);
  CHECK_EQ(usage.bytes, 0u);
  CHECK(fs::exists(custom / "standard" / "notes.txt"));
  CHECK(fs::exists(custom / "other.audio"));
  // Папки, которой ещё нет, для подсчёта и очистки достаточно: кэш пуст.
  CHECK_EQ(provider::cache_usage(stage.root / "нет такой").files, 0u);
  CHECK_EQ(provider::clear_cache(stage.root / "нет такой"), 0u);

  // После очистки озвучка заказывается заново.
  const size_t asked = stage.service.translations().size();
  fs::remove(stage.root / "out" / "clip.mp4");
  const auto again = translate(stage, "auto", options);
  CHECK_EQ(again->recorder->status_of("clip.mp4"), "done");
  CHECK(stage.service.translations().size() > asked);
}

TEST(journal_and_cache_folders_are_kept_in_settings_and_the_journal_moves_at_once) {
  Fixture f;
  jobs::Settings s;
  CHECK(s.journal_directory(f.layout) == f.layout.state() / "logs");
  const fs::path logs = f.root / from_utf8("журнал"), cache = f.root / from_utf8("кэш");
  s.journal_dir = to_utf8(logs);
  s.cache_dir = to_utf8(cache);
  s.language = "fr";  // язык исходника в настройках больше не хранится
  s.save(f.layout);
  const jobs::Settings loaded = jobs::Settings::load(f.layout);
  CHECK(loaded.journal_directory(f.layout) == logs);
  CHECK(loaded.cache_directory(f.layout) == cache);
  CHECK_EQ(loaded.language, "auto");
  CHECK_EQ(loaded.request().language, "auto");

  // Журнал переходит в новую папку со следующей записи; прежние записи остаются на месте.
  const fs::path first = f.layout.state() / "logs";
  jobs::Journal journal(first);
  journal.set_enabled(true);
  journal.write("item", {{"file", "a.mp4"}});
  CHECK_EQ(files_in(first, ".jsonl") + files_in(first, ".log"), 1u);
  journal.set_directory(logs);
  journal.write("item", {{"file", "b.mp4"}});
  CHECK_EQ(files_in(first, ".jsonl") + files_in(first, ".log"), 1u);
  CHECK_EQ(files_in(logs, ".jsonl") + files_in(logs, ".log"), 1u);
}
