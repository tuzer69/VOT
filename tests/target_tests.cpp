// Проверки выбора языка перевода: русский, английский или казахский на всём пути — запрос к сервису,
// метка и название дорожки, кэш озвучки, квитанция, папка результата. Исходный язык, совпадающий
// с языком перевода, останавливает запуск до начала работы.
#include <cstddef>

#include "../src/provider/vot_engine.h"
#include "fake_vot.hpp"
#include "support.hpp"

using namespace vot;
using namespace vot::testing;

namespace {

struct Outcome {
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

// Партия с языком перевода target; output пуст — папка по умолчанию внутри источника.
std::unique_ptr<Outcome> run_to(Stage& stage, Voice voice, const std::string& target, std::optional<fs::path> output = std::nullopt,
                                const std::string& language = "en") {
  auto outcome = std::make_unique<Outcome>();
  outcome->recorder->on_note = [raw = outcome.get()](size_t, const std::string& note) {
    std::lock_guard lock(raw->mutex);
    raw->notes.push_back(note);
  };
  provider::Dubbing dubbing(stage.options(), stage.service);
  BatchRequest request;
  request.input = stage.source_root;
  request.output = std::move(output);
  request.voice = voice;
  request.jobs = 2;
  request.language = language;
  request.target = target;
  if (voice == Voice::live) request.account = "1";
  Batch batch(stage.layout, request, *outcome->recorder, nullptr, &dubbing, voice == Voice::live ? &stage.accounts : nullptr);
  batch.start();
  batch.wait();
  return outcome;
}

std::string tag_of(const Json& stream, const char* name) {
  return stream.contains("tags") ? stream["tags"].value(name, std::string()) : std::string();
}

}  // namespace

TEST(same_source_and_target_language_stops_before_any_work) {
  BatchRequest request;
  request.input = "x";
  for (const char* language : {"ru", "en", "kk"}) {
    request.language = request.target = language;
    bool refused = false;
    try {
      jobs::validate(request);
    } catch (const Error& failure) {
      refused = contains(failure.what(), "Исходный язык и язык перевода совпадают") && contains(failure.what(), language);
    }
    CHECK(refused);
  }
  request.language = "en";
  request.target = "de";  // на немецкий сервис не озвучивает
  bool unsupported = false;
  try {
    jobs::validate(request);
  } catch (const Error& failure) {
    unsupported = contains(failure.what(), "Выберите язык перевода");
  }
  CHECK(unsupported);
  request.target = "kk";
  jobs::validate(request);

  // Партия не начинается: ни запросов, ни папки результата.
  Stage stage;
  stage.foreign("a.mp4", 6, "und");
  const auto stopped = run_to(stage, Voice::standard, "en");
  CHECK(contains(stopped->recorder->summary.error, "Исходный язык и язык перевода совпадают"));
  CHECK(!stopped->recorder->summary.planned);
  CHECK(stage.service.translations().empty());
  CHECK(!fs::exists(stage.source_root / "VOT"));
}

TEST(english_target_is_requested_marked_cached_and_confirmed_separately) {
  Stage stage;
  stage.foreign("clip.mkv", 6, "fra");
  stage.foreign("already.mp4", 6, "eng");  // дорожка уже на языке перевода

  const auto english = run_to(stage, Voice::standard, "en", std::nullopt, "de");
  CHECK_EQ(english->recorder->status_of("clip.mkv"), "done");
  CHECK_EQ(english->recorder->status_of("already.mp4"), "done");
  CHECK(english->noted("уже на языке перевода"));
  // В сервис ушла только французская дорожка, с языком озвучки en.
  CHECK_EQ(stage.service.urls().size(), 1u);
  for (const auto& call : stage.service.translations()) {
    CHECK_EQ(call.asked.source, "fr");
    CHECK_EQ(call.asked.target, "en");
  }
  // Папка по умолчанию — VOT внутри источника; дорожка помечена английской.
  const fs::path output = stage.source_root / "VOT";
  const Json info = stage.probe(output / "clip.mkv");
  for (const Json& stream : info["streams"])
    if (media::is_audio(stream)) {
      CHECK_EQ(tag_of(stream, "language"), "eng");
      CHECK(contains(tag_of(stream, "title"), "English voice-over"));  // MKV хранит название дорожки
    }
  // Кэш и квитанция называют язык перевода.
  const fs::path cache = stage.layout.state() / "cache" / "standard";
  int english_audio = 0;
  for (const auto& entry : fs::directory_iterator(cache)) {
    const std::string name = to_utf8(entry.path().filename());
    if (entry.path().extension() == ".audio") english_audio += contains(name, "-fr-to-en.") ? 1 : 0;
    if (entry.path().extension() == ".json") CHECK_EQ((*try_read_json(entry.path()))["target"].get<std::string>(), "en");
  }
  CHECK_EQ(english_audio, 1);
  bool receipt_found = false;
  for (const auto& entry : fs::directory_iterator(stage.layout.state() / "receipts" / "standard")) {
    const Json receipt = *try_read_json(entry.path());
    receipt_found = receipt_found || receipt["target"].get<std::string>() == "en";
  }
  CHECK(receipt_found);

  // Повторный запуск: результат подтверждён, сервис не тревожится; папка результата в обход не попала.
  const auto again = run_to(stage, Voice::standard, "en", std::nullopt, "de");
  CHECK_EQ(again->recorder->status_of("clip.mkv"), "verified");
  CHECK_EQ(again->recorder->plan.files.size(), 2u);
  CHECK_EQ(stage.service.urls().size(), 1u);

  // Папка по умолчанию одна на все языки: готовый английский перевод под тем же именем называется прямо
  // и не заменяется.
  const auto occupied = run_to(stage, Voice::standard, "ru", std::nullopt, "de");
  CHECK(contains(occupied->recorder->status_of("clip.mkv"), "с другой озвучкой или на другой язык"));
  CHECK_EQ(occupied->recorder->plan.files.size(), 2u);  // папка VOT не считается источником
  CHECK_EQ(stage.service.urls().size(), 1u);
  // Тот же исходник на русский в свою папку: свой запрос и своя озвучка. Английская дорожка теперь тоже переводится.
  const fs::path russian_output = stage.root / "ru";
  const auto russian = run_to(stage, Voice::standard, "ru", russian_output, "de");
  CHECK_EQ(russian->recorder->status_of("clip.mkv"), "done");
  CHECK_EQ(russian->recorder->status_of("already.mp4"), "done");
  CHECK_EQ(russian->recorder->plan.files.size(), 2u);
  CHECK_EQ(stage.service.urls().size(), 3u);
  int to_russian = 0;
  for (const auto& call : stage.service.translations()) to_russian += call.asked.target == "ru" ? 1 : 0;
  CHECK(to_russian >= 2);
  const Json russian_info = stage.probe(russian_output / "clip.mkv");
  for (const Json& stream : russian_info["streams"])
    if (media::is_audio(stream)) CHECK_EQ(tag_of(stream, "language"), "rus");

  // Английский результат под именем русского — чужой файл: он не подтверждается и не заменяется.
  const fs::path shared = stage.root / "shared";
  CHECK_EQ(run_to(stage, Voice::standard, "en", shared, "de")->recorder->status_of("clip.mkv"), "done");
  CHECK(contains(run_to(stage, Voice::standard, "ru", shared, "de")->recorder->status_of("clip.mkv"), "на другой язык"));
  CHECK_EQ(run_to(stage, Voice::standard, "en", shared, "de")->recorder->status_of("clip.mkv"), "verified");
}

TEST(kazakh_target_with_live_voice_needs_the_service_confirmation) {
  Stage stage;
  stage.foreign("lesson.mp4", 6);
  // Сервис подтверждает живой голос: перевод на казахский проходит так же, как на русский.
  const auto confirmed = run_to(stage, Voice::live, "kk");
  CHECK_EQ(confirmed->recorder->status_of("lesson.mp4"), "done");
  for (const auto& call : stage.service.translations()) CHECK_EQ(call.asked.target, "kk");
  const Json info = stage.probe(stage.source_root / "VOT" / "lesson.mp4");
  for (const Json& stream : info["streams"])
    if (media::is_audio(stream)) CHECK_EQ(tag_of(stream, "language"), "kaz");

  // Сервис вернул обычный голос: понятное сообщение с выходом, файл не публикуется.
  Stage plain;
  plain.foreign("lesson.mp4", 6);
  plain.service.answer = [](const Asked& asked, int, const std::string&) { return Answer::finished(loopback(asked.url), false); };
  const auto refused = run_to(plain, Voice::live, "kk");
  CHECK(contains(refused->recorder->status_of("lesson.mp4"), "не подтвердил Live Voice для языка перевода"));
  CHECK(contains(refused->recorder->status_of("lesson.mp4"), "Standard"));
  CHECK(!fs::exists(plain.source_root / "VOT" / "lesson.mp4"));
}

TEST(engine_interface_keeps_russian_for_callers_without_the_target_field) {
  // Модуль движка сообщает о поддержке выбора языка.
  Stage stage;
  provider::Dubbing dubbing(stage.options(), stage.service);
  CHECK(dubbing.engine().target_languages);
  CHECK_EQ(dubbing.engine().engine_version, "1.1.0");

  // Программа первой версии интерфейса передаёт запрос без поля target_language: перевод идёт на русский.
  const auto library = platform::load_library(platform::executable_dir() / platform::library_name("vot-engine"));
  const auto create = reinterpret_cast<vot_engine* (*)(const vot_host*)>(library->symbol("vot_engine_create"));
  const auto destroy = reinterpret_cast<void (*)(vot_engine*)>(library->symbol("vot_engine_destroy"));
  const auto translate = reinterpret_cast<int32_t (*)(vot_engine*, const vot_translate_request*, vot_translate_result*)>(
      library->symbol("vot_engine_translate"));
  CHECK(create && destroy && translate);
  static FakeVot service;
  vot_host host{};
  host.size = sizeof host;
  host.http_post = [](void*, const vot_http_request* request, vot_http_reply* reply) -> int32_t {
    network::Request sent;
    sent.url = request->url;
    sent.body.assign(reinterpret_cast<const char*>(request->body), request->body_size);
    const network::Response response = service.send(sent, nullptr);
    reply->status = response.status;
    reply->write(reply->sink, reinterpret_cast<const uint8_t*>(response.body.data()), uint32_t(response.body.size()));
    return VOT_HOST_OK;
  };
  host.now = [](void*) -> int64_t { return 1800000000; };
  host.random = [](void*, uint8_t* out, uint32_t count) -> int32_t {
    for (uint32_t i = 0; i < count; i++) out[i] = uint8_t(i + 1);
    return 0;
  };
  vot_engine* engine = create(&host);
  CHECK(engine != nullptr);
  vot_translate_request request{};
  request.url = "https://p1-1.trycloudflare.com/x.mp4";
  request.duration_seconds = 6;
  request.source_language = "en";
  const auto result = std::make_unique<vot_translate_result>();
  const auto ask = [&](uint32_t size, const char* target) {
    request.size = size;
    request.target_language = target;
    result->size = sizeof(vot_translate_result);
    CHECK_EQ(translate(engine, &request, result.get()), 0);
    return service.translations().back().asked.target;
  };
  CHECK_EQ(ask(uint32_t(offsetof(vot_translate_request, target_language)), "kk"), "ru");  // поля в запросе нет
  CHECK_EQ(ask(sizeof request, nullptr), "ru");
  CHECK_EQ(ask(sizeof request, "kk"), "kk");
  CHECK_EQ(ask(sizeof request, "en"), "en");
  destroy(engine);
}

TEST(console_takes_the_target_language_and_refuses_equal_languages) {
  const fs::path exe = helper("vot-cli");
  Fixture f;
  platform::set_environment("VOT_HOME", to_utf8(f.layout.home));
  platform::set_environment("VOT_BIN", real_bin.empty() ? std::string() : to_utf8(real_bin));
  platform::set_environment("VOT_YANDEX_TOKEN", "");
  struct Restore {
    ~Restore() {
      platform::set_environment("VOT_HOME", "");
      platform::set_environment("VOT_BIN", "");
    }
  } restore;
  const fs::path input = f.root / "in";
  f.video(input / "en.mp4", "eng");
  const std::string in = to_utf8(input);
  const auto same = platform::run(exe, {in, "--voice", "standard", "--lang", "en", "--to", "en"}, nullptr);
  CHECK_EQ(same.exit_code, 1);
  CHECK(contains(same.err, "Исходный язык и язык перевода совпадают"));
  const auto unknown = platform::run(exe, {in, "--voice", "standard", "--to", "de"}, nullptr);
  CHECK_EQ(unknown.exit_code, 1);
  CHECK(contains(unknown.err, "Выберите язык перевода"));
  // Английская дорожка при переводе на английский остаётся как есть: сеть и движок не нужны.
  const auto kept = platform::run(exe, {in, "--voice", "standard", "--lang", "fr", "--to=en"}, nullptr);
  if (kept.exit_code != 0) throw Failure("код " + std::to_string(kept.exit_code) + "\n" + kept.out + kept.err);
  CHECK(contains(kept.out, "1/1 en.mp4 | done"));
  CHECK(fs::exists(input / "VOT" / "en.mp4"));
  CHECK(contains(platform::run(exe, {"--help"}, nullptr).out, "--to"));
}
