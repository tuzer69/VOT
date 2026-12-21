// Проверки файлов, состояния и публикации результатов.
#include <algorithm>
#include <fstream>

#include "../src/jobs/settings.hpp"
#include "batch_test_support.hpp"

using namespace vot;
using namespace vot::testing;
using jobs::Batch;
using jobs::BatchRequest;
using jobs::BatchState;
using results::Layout;
using results::Voice;

namespace {

std::string rel(const char* a, const char* b) { return to_utf8(from_utf8(a) / from_utf8(b)); }

// ---------------------------------------------------------------------------------------------

TEST(sha256_matches_known_vectors) {
  CHECK_EQ(sha256_hex(""), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  CHECK_EQ(sha256_hex("abc"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  CHECK_EQ(sha256_hex(std::string(1000000, 'a')), "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
  Fixture f;
  const fs::path file = f.root / from_utf8("данные.bin");
  std::ofstream(file, std::ios::binary) << std::string(3000000, 'a');
  CHECK_EQ(platform::sha256_file(file, nullptr), sha256_hex(std::string(3000000, 'a')));
}

TEST(folder_key_is_shared_with_the_previous_client) {
  // createHash('sha256').update('D:\\Курсы\\Перевод Live'.toLowerCase()).digest('hex') в Node.js
  // Значение получено в Node.js 22 этим выражением.
  CHECK_EQ(results::folder_key(from_utf8("D:\\Курсы\\Перевод Live")),
           "d32d61a45bb19e8ddd4ad64a407964972ecbdb0b881928c4eb94ef42c998b563");
  CHECK_EQ(platform::lower("Готово & ПРОВЕРЕНО Ёж"), "готово & проверено ёж");
}

TEST(paths_inside_and_identifiers) {
  const fs::path base = fs::temp_directory_path() / "a";
  CHECK(is_inside(base, base));
  CHECK(is_inside(base, base / "b" / "c"));
  CHECK(is_inside(base / "", base / "b"));
  CHECK(!is_inside(base / "b", base));
  CHECK(!is_inside(base, fs::temp_directory_path() / "ab"));
  CHECK(is_inside(base, base / "..b"));
  CHECK(is_uuid(new_uuid()));
  CHECK(!is_uuid("../../windows/system32/abcdefghijklmnopqrs"));
  CHECK(new_uuid() != new_uuid());
  CHECK_EQ(mask_secrets("сбой https://x.trycloudflare.com/a.mp4 и socks5://u:p@h:1 конец"),
           "сбой [адрес скрыт] и [адрес скрыт] конец");
}

TEST(request_validation_explains_the_problem) {
  BatchRequest r = request("x");
  r.jobs = 13;
  try { jobs::validate(r); CHECK(false); } catch (const Error& e) { CHECK(contains(e.what(), "от 1 до 12")); }
  r.jobs = 4;
  r.language = "eng";
  try { jobs::validate(r); CHECK(false); } catch (const Error& e) { CHECK(contains(e.what(), "двухбуквенный")); }
  r.language = "fr";
  r.limit = 0;
  try { jobs::validate(r); CHECK(false); } catch (const Error& e) { CHECK(contains(e.what(), "Лимит")); }
  r.limit = 5;
  jobs::validate(r);
}

TEST(settings_survive_reopening_and_bad_values_fall_back) {
  Fixture f;
  jobs::Settings defaults = jobs::Settings::load(f.layout);
  CHECK(defaults.voice == Voice::live);
  CHECK(!defaults.journal);
  CHECK(defaults.audio_cache);
  CHECK(defaults.check_updates);
  CHECK_EQ(defaults.update_interval, 1);
  CHECK_EQ(defaults.jobs, 4);
  jobs::Settings s;
  s.input = "D:\\Курсы";
  s.output = "E:\\Перевод";
  s.voice = Voice::standard;
  s.jobs = 7;
  s.limit = 5;
  s.journal = true;
  s.audio_cache = false;
  s.check_updates = false;
  s.update_interval = 7;
  s.save(f.layout);
  const jobs::Settings loaded = jobs::Settings::load(f.layout);
  CHECK_EQ(loaded.input, s.input);
  CHECK_EQ(loaded.output, s.output);
  CHECK(loaded.voice == Voice::standard);
  CHECK_EQ(loaded.jobs, 7);
  CHECK_EQ(loaded.limit, 5u);
  CHECK(loaded.journal && !loaded.audio_cache && !loaded.check_updates);
  CHECK_EQ(loaded.update_interval, 7);
  CHECK(loaded.request().limit.value() == 5);
  write_json_atomic(f.layout.state() / "settings.json",
                    Json{{"jobs", 99}, {"language", 5}, {"voice", "other"}, {"updateInterval", 2}, {"connection", "saved"}});
  const jobs::Settings repaired = jobs::Settings::load(f.layout);
  CHECK_EQ(repaired.jobs, 4);
  CHECK_EQ(repaired.language, "auto");
  CHECK_EQ(repaired.update_interval, 1);
  CHECK_EQ(repaired.connection, "direct");  // сохранённого прокси прежней версии больше нет
  CHECK(repaired.voice == Voice::live);
}

TEST(journal_is_silent_when_off_and_drops_secrets_when_on) {
  Fixture f;
  const fs::path logs = f.layout.state() / "logs";
  jobs::Journal journal(logs);
  journal.write("item", {{"file", "a.mp4"}});
  CHECK(!fs::exists(logs));
  journal.set_enabled(true);
  journal.write("item", {{"file", "a.mp4"},
                         {"error", "сбой https://abc.trycloudflare.com/x.mp4"},
                         {"token", "y0_secret"},
                         {"authorization", "OAuth y0_secret"},
                         {"proxy", "socks5://user:password@host:1"}});
  journal.set_enabled(false);
  journal.write("item", {{"file", "b.mp4"}});
  std::string text;
  for (const auto& entry : fs::directory_iterator(logs)) text += read_text(entry.path());
  CHECK(contains(text, "a.mp4"));
  CHECK(contains(text, "[адрес скрыт]"));
  CHECK(!contains(text, "trycloudflare"));
  CHECK(!contains(text, "y0_secret"));
  CHECK(!contains(text, "password"));
  CHECK(!contains(text, "b.mp4"));
}

// Основной сценарий: дерево сохраняется, готовое проверяется,
// исходники и чужие файлы защищены.
TEST(named_output_preserves_tree_verifies_results_and_protects_files) {
  Fixture f;
  const fs::path input = f.root / from_utf8("Курс");
  const fs::path source = input / from_utf8("Глава 1") / from_utf8("Урок.mp4");
  f.video(source);
  const fs::path target = input / from_utf8("Готово & проверено");
  fs::create_directories(target);
  std::ofstream(target / from_utf8("заметки.txt")) << "keep";
  const std::string lesson = rel("Глава 1", "Урок.mp4");

  auto first = run(f.layout, request(input, target));
  CHECK_EQ(first->summary.error, "");
  CHECK_EQ(first->plan.files.size(), 1u);
  CHECK_EQ(first->status_of(lesson), "done");
  const fs::path out = target / from_utf8("Глава 1") / from_utf8("Урок.mp4");
  CHECK(fs::exists(out));
  const auto published = fs::last_write_time(out);

  // Незаконченная публикация убирается при следующем запуске.
  const std::string key = results::folder_key(target);
  for (const fs::path& runs : {f.layout.state() / "runs" / key}) {
    const std::string id = new_uuid();
    const fs::path unfinished = target / from_utf8("Глава 1") / ("." + id + ".tmp.mp4");
    fs::create_directories(runs);
    std::ofstream(runs / (id + ".stage"), std::ios::binary) << to_utf8(unfinished.lexically_relative(target));
    std::ofstream(unfinished) << "unfinished mux";
  }
  // Запись, указывающая за пределы папки результата, ничего не удаляет.
  const std::string outside_id = new_uuid();
  const fs::path outside = f.root / ("." + outside_id + ".tmp.mp4");
  std::ofstream(outside) << "not ours";
  fs::create_directories(f.layout.state() / "runs" / key);
  std::ofstream(f.layout.state() / "runs" / key / (outside_id + ".stage"), std::ios::binary)
      << to_utf8(outside.lexically_relative(target));

  auto second = run(f.layout, request(input, target));
  CHECK_EQ(second->plan.files.size(), 1u);  // папка результата не попала в обход
  CHECK_EQ(second->status_of(lesson), "verified");
  CHECK(!has_temporary_video(target));
  CHECK(fs::exists(outside));
  CHECK(fs::last_write_time(out) == published);
  CHECK_EQ(read_text(target / from_utf8("заметки.txt")), "keep");

  // Папка результата, содержащая исходники, разрешена; прежняя папка результата в обход не попадает.
  auto containing = run(f.layout, request(input, f.root));
  CHECK_EQ(containing->plan.files.size(), 1u);
  CHECK_EQ(containing->status_of(lesson), "done");

  // Standard получает собственную папку и собственные квитанции.
  auto standard = run(f.layout, request(source, f.root / from_utf8("Обычные"), Voice::standard));
  CHECK_EQ(standard->status_of("Урок.mp4"), "done");
  CHECK(!names_in(f.layout.state() / "receipts" / "standard").empty());

  // Другие контейнеры получают суффикс .mkv.
  const fs::path webm = f.root / from_utf8("Копия.webm");
  f.ffmpeg({"-i", to_utf8(source), "-c:v", "libvpx", "-c:a", "libvorbis", "-metadata:s:a:0", "language=rus", to_utf8(webm)});
  auto other = run(f.layout, request(webm, f.root / from_utf8("Другой результат")));
  CHECK_EQ(other->status_of("Копия.webm"), "done");
  CHECK(fs::exists(f.root / from_utf8("Другой результат") / from_utf8("Копия.webm.mkv")));

  CHECK_EQ(run(f.layout, request(input, target))->status_of(lesson), "verified");

  auto same = run(f.layout, request(input, input));
  CHECK(contains(same->summary.error, "папку вывода"));
  auto reserved = run(f.layout, request(input, f.layout.home / "state" / "out"));
  CHECK(contains(reserved->summary.error, "папку вывода"));

  // Чужой файл под именем результата — конфликт, файл остаётся.
  std::ofstream(out, std::ios::binary | std::ios::trunc) << "existing content";
  auto conflict = run(f.layout, request(input, target));
  CHECK(contains(conflict->status_of(lesson), "не совпадает"));
  CHECK_EQ(conflict->summary.failed, 1);
  CHECK_EQ(read_text(out), "existing content");

  // Отчёты лежат в папке state рядом с программой.
  CHECK(fs::exists(f.layout.state() / "reports"));
  CHECK(f.layout.state() == f.layout.home / "state");
  CHECK(!fs::exists(f.layout.state() / "runs" / key));
}

TEST(state_file_names_leave_room_within_max_path) {
  Fixture f;
  const std::string source(64, 'a'), output(64, 'b');
  results::write_receipt(f.layout, {source, "en", output, Voice::standard, 1.0, 1, 0});
  size_t longest = 0;
  for (const auto& entry : fs::recursive_directory_iterator(f.layout.state()))
    if (entry.is_regular_file())
      longest = std::max(longest, to_utf8(entry.path().lexically_relative(f.layout.home)).size());
  const size_t temporary_suffix = std::string(".12345678.tmp").size();
  CHECK(longest > 0);
  CHECK(longest + temporary_suffix <= 120);
  CHECK(!has_temporary_video(f.layout.state()));
}

// Прежний клиент пишет квитанции с полными хешами в имени, и в глубоком каталоге их путь длиннее 260 знаков.
TEST(state_files_beyond_max_path_are_written_and_read) {
  Fixture f;
  fs::path directory = f.root;
  while (directory.native().size() < 200) directory /= std::string(30, 'd');
  fs::create_directories(directory);
  const fs::path file = directory / (std::string(64, 'a') + "-en-" + std::string(64, 'b') + ".json");
  CHECK(file.native().size() > 300);
  write_json_atomic(file, Json{{"outputHash", "x"}});
  write_json_atomic(file, Json{{"outputHash", "y"}});  // замена существующего
  const auto loaded = try_read_json(file);
  CHECK(loaded.has_value());
  CHECK_EQ(loaded->at("outputHash").get<std::string>(), "y");
  CHECK(contains(read_text(file), "outputHash"));
  size_t files = 0;
  for (const auto& entry : fs::directory_iterator(directory)) files += entry.path().empty() ? 0 : 1;
  CHECK_EQ(files, 1u);  // временный файл не остался
  // Уборка каталога с таким файлом завершается и ничего не оставляет.
  platform::remove_tree(f.root / std::string(30, 'd'));
  CHECK(!fs::exists(f.root / std::string(30, 'd')));
}

TEST(missing_ffmpeg_is_named_before_any_file_is_touched) {
  if (!platform::case_insensitive_paths()) throw Skipped("вне Windows инструменты берутся из PATH");
  Fixture f;
  f.video(f.root / "in" / "a.mp4");
  const Layout broken{f.layout.home, f.layout.home / "bin"};
  const auto result = run(broken, request(f.root / "in", f.root / "out"));
  CHECK(contains(result->summary.error, "Не найден"));
  CHECK(contains(result->summary.error, "ffmpeg.exe"));
  CHECK(!fs::exists(f.root / "out"));
}

TEST(interruption_between_receipt_and_publication_is_safe_to_repeat) {
  Fixture f;
  const fs::path input = f.root / "in", output = f.root / "out";
  f.video(input / "a.mp4");
  {
    Recorder recorder;
    Batch batch(f.layout, request(input, output), recorder);
    batch.fault = [](std::string_view point) {
      if (point == "before_publish") throw Error("сбой перед публикацией");
    };
    batch.start();
    batch.wait();
    CHECK(contains(recorder.status_of("a.mp4"), "сбой перед публикацией"));
  }
  CHECK(!fs::exists(output / "a.mp4"));
  CHECK(!has_temporary_video(output));
  CHECK(!names_in(f.layout.state() / "receipts").empty());  // квитанция уже записана
  CHECK_EQ(run(f.layout, request(input, output))->status_of("a.mp4"), "done");
  CHECK_EQ(run(f.layout, request(input, output))->status_of("a.mp4"), "verified");
}

TEST(output_folder_in_use_is_reported) {
  Fixture f;
  const fs::path input = f.root / "in", output = f.root / "out";
  f.video(input / "a.mp4");
  fs::create_directories(output);
  {
    const auto held = platform::lock_output(results::folder_key(platform::physical_path(output)));
    CHECK(held != nullptr);
    auto busy = run(f.layout, request(input, output));
    CHECK_EQ(busy->summary.error, "Эта папка уже обрабатывается.");
    CHECK(!busy->summary.planned);
  }
  CHECK_EQ(run(f.layout, request(input, output))->status_of("a.mp4"), "done");
}

TEST(file_that_needs_translation_reports_missing_engine_and_publishes_nothing) {
  Fixture f;
  const fs::path input = f.root / "in", output = f.root / "out";
  f.video(input / "en.mp4", "eng");
  f.video(input / "ru.mp4", "rus");
  auto result = run(f.layout, request(input, output));
  CHECK(contains(result->status_of("en.mp4"), "vot-engine рядом с программой"));
  CHECK_EQ(result->status_of("ru.mp4"), "done");
  CHECK(!fs::exists(output / "en.mp4"));
  CHECK_EQ(result->summary.failed, 1);
  CHECK_EQ(result->summary.done, 1);
}

// Контракт перевода дорожки: поставщик отдаёт русскую озвучку, сборка заменяет ею иностранную дорожку.
// Настоящий движок появится на этапе 3; здесь поставщик подменён.
TEST(foreign_track_is_replaced_through_the_dub_contract) {
  Fixture f;
  const fs::path input = f.root / "in", output = f.root / "out";
  fs::create_directories(input);
  f.ffmpeg({"-f", "lavfi", "-i", "color=s=64x64:d=2", "-f", "lavfi", "-i", "sine=duration=2", "-f", "lavfi", "-i",
            "sine=frequency=880:duration=2", "-map", "0:v", "-map", "1:a", "-map", "2:a", "-metadata:s:a:0", "language=rus",
            "-metadata:s:a:1", "language=ger", "-metadata:s:a:1", "title=Deutsch", "-c:a", "aac", "-c:v", "libx264",
            to_utf8(input / "two.mkv")});
  struct FakeProvider : jobs::DubProvider {
    const Fixture& fixture;
    std::vector<jobs::DubRequest> requests;
    explicit FakeProvider(const Fixture& fx) : fixture(fx) {}
    fs::path obtain(const jobs::DubRequest& request, CancelToken&) override {
      requests.push_back(request);
      const fs::path dub = fixture.root / "dub.flac";
      fixture.ffmpeg({"-f", "lavfi", "-i", "sine=frequency=220:duration=2", "-ar", "48000", "-ac", "1", "-c:a", "flac",
                      to_utf8(dub)});
      media::check_dub(fixture.layout.tools(), dub, 2, nullptr);
      return dub;
    }
  } provider(f);
  Recorder recorder;
  {
    Batch batch(f.layout, request(input, output), recorder, nullptr, &provider);
    batch.start();
    batch.wait();
  }
  CHECK_EQ(recorder.status_of("two.mkv"), "done");
  CHECK_EQ(provider.requests.size(), 1u);
  CHECK_EQ(provider.requests[0].language, "de");
  CHECK_EQ(provider.requests[0].stream.at("index").get<int>(), 2);
  CHECK_EQ(recorder.items[0].confirmed_live_tracks, 1);
  const Json out = media::probe(f.layout.tools(), output / "two.mkv", nullptr);
  CHECK_EQ(out["streams"].size(), 3u);
  CHECK(media::is_russian(out["streams"][1]));
  CHECK(media::is_russian(out["streams"][2]));
  CHECK_EQ(out["streams"][2]["tags"]["title"].get<std::string>(), "Русская озвучка — Deutsch");
  CHECK_EQ(out["streams"][0]["codec_name"].get<std::string>(), "h264");
  // Повторный запуск без движка: готовый файл подтверждается квитанцией с числом Live-дорожек.
  CHECK_EQ(run(f.layout, request(input, output))->status_of("two.mkv"), "verified");
  CHECK(contains(run(f.layout, request(input, output, Voice::standard))->status_of("two.mkv"), "с другой озвучкой или на другой язык"));
}

TEST(output_reached_through_a_link_to_the_sources_is_rejected) {
  Fixture f;
  const fs::path input = f.root / "in", link = f.root / "link";
  f.video(input / "a.mp4");
  std::error_code error;
  fs::create_directory_symlink(input, link, error);
  if (error) throw Skipped("не удалось создать ссылку на каталог (нужны права или режим разработчика)");
  // Папка результата, которая на деле является папкой исходников, отклоняется по реальному пути.
  CHECK(contains(run(f.layout, request(input, link))->summary.error, "папку вывода"));
  CHECK(contains(run(f.layout, request(link, input))->summary.error, "папку вывода"));
  CHECK_EQ(names_in(input).size(), 1u);
}

}  // namespace
