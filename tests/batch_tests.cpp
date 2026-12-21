// Проверки выполнения партии с настоящими FFmpeg и FFprobe.
#include <atomic>
#include <chrono>
#include <fstream>
#include <thread>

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

// Яндекс требует входа посреди партии: задание ждёт в том же окне и продолжается после входа,
// файлы без перевода тем временем обрабатываются, а аккаунт партии остаётся тем, с которым она запущена.
TEST(job_waits_for_login_in_the_pinned_account_and_then_continues) {
  Fixture f;
  const fs::path input = f.root / "in", output = f.root / "out";
  f.video(input / "en.mp4", "eng");
  f.video(input / "ru.mp4", "rus");
  struct Gateway : jobs::AccountGateway {
    std::atomic<bool> logged_in{false};
    std::mutex mutex;
    std::vector<std::string> asked;
    jobs::AccountAccess acquire(const std::string& account, CancelToken&) override {
      {
        std::lock_guard lock(mutex);
        asked.push_back(account);
      }
      if (!logged_in) throw jobs::LoginRequired("нужен вход");
      return {"token-2", 2, {}};
    }
    jobs::AccountAccess recover(const std::string& account, const jobs::AccountAccess&, CancelToken& cancel) override {
      return acquire(account, cancel);
    }
  } gateway;
  struct Provider : jobs::DubProvider {
    const Fixture& fixture;
    std::atomic<int> calls{0};
    std::string token;
    explicit Provider(const Fixture& fx) : fixture(fx) {}
    fs::path obtain(const jobs::DubRequest& request, CancelToken&) override {
      calls++;
      token = request.access->get().token;  // ждёт входа внутри того же задания
      const fs::path dub = fixture.root / "dub.flac";
      fixture.ffmpeg({"-f", "lavfi", "-i", "sine=frequency=220:duration=1", "-ar", "48000", "-ac", "1", "-c:a", "flac", to_utf8(dub)});
      return dub;
    }
  } provider(f);
  struct Watcher : Recorder {
    std::atomic<int> login_requests{0};
    std::string account;
    void login_required(const std::string& id) override {
      account = id;
      login_requests++;
    }
  } recorder;
  BatchRequest r = request(input, output);
  r.account = "A";
  r.jobs = 2;
  {
    Batch batch(f.layout, r, recorder, nullptr, &provider, &gateway);
    batch.start();
    for (int i = 0; i < 400 && (recorder.login_requests == 0 || recorder.status_of("ru.mp4") != "done"); i++)
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
    CHECK_EQ(recorder.login_requests.load(), 1);
    CHECK_EQ(recorder.account, "A");
    CHECK_EQ(recorder.status_of("ru.mp4"), "done");        // файл без перевода не ждал
    CHECK_EQ(recorder.status_of("en.mp4"), "нет записи");  // задание ждёт, а не завершилось ошибкой
    {
      std::lock_guard lock(recorder.mutex);
      CHECK(recorder.states.back() == BatchState::waiting_login);
    }
    // Сообщение о входе без самого входа ничего не меняет.
    batch.account_updated();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK_EQ(recorder.status_of("en.mp4"), "нет записи");
    gateway.logged_in = true;
    batch.account_updated();
    batch.wait();
  }
  CHECK_EQ(recorder.status_of("en.mp4"), "done");
  CHECK_EQ(provider.calls.load(), 1);  // то же задание, без повторной отправки
  CHECK_EQ(provider.token, "token-2");
  for (const std::string& asked : gateway.asked) CHECK_EQ(asked, "A");
  // Остановка во время ожидания входа завершает партию сразу.
  gateway.logged_in = false;
  f.video(input / "fr.mp4", "fra");
  Watcher second;
  Batch waiting(f.layout, r, second, nullptr, &provider, &gateway);
  waiting.start();
  for (int i = 0; i < 400 && second.login_requests == 0; i++) std::this_thread::sleep_for(std::chrono::milliseconds(25));
  CHECK_EQ(second.login_requests.load(), 1);
  waiting.stop();
  waiting.wait();
  CHECK(second.summary.stopped);
  CHECK_EQ(second.status_of("fr.mp4"), "stopped");
  CHECK(!fs::exists(output / "fr.mp4"));
}

TEST(limit_takes_first_files_by_path_and_no_video_is_an_error) {
  Fixture f;
  const fs::path input = f.root / "in";
  f.video(input / "b.mp4");
  fs::copy_file(input / "b.mp4", input / "a.mp4");
  fs::create_directories(input / "sub");
  fs::copy_file(input / "b.mp4", input / "sub" / "c.mp4");
  std::ofstream(input / "notes.txt") << "x";
  BatchRequest r = request(input, f.root / "out");
  r.limit = 2;
  r.jobs = 2;
  auto limited = run(f.layout, r);
  CHECK_EQ(limited->plan.files.size(), 2u);
  CHECK_EQ(limited->plan.files[0], "a.mp4");
  CHECK_EQ(limited->plan.files[1], "b.mp4");
  CHECK_EQ(limited->summary.done, 2);
  fs::create_directories(f.root / "empty");
  CHECK_EQ(run(f.layout, request(f.root / "empty", f.root / "out2"))->summary.error, "Видеофайлы не найдены.");
  CHECK(contains(run(f.layout, request(f.root / "missing"))->summary.error, "не найден"));
  // Выбор самой папки прежних результатов отклоняется.
  CHECK_EQ(run(f.layout, request(f.root / "out", f.root / "out3"))->summary.error, "Выбрана папка готовых переводов.");
}

TEST(pause_holds_new_files_resume_continues_and_stop_leaves_only_confirmed_results) {
  Fixture f;
  const fs::path input = f.root / "in", output = f.root / "out";
  f.video(input / "1.mp4");
  for (const char* name : {"2.mp4", "3.mp4", "4.mp4", "5.mp4"}) fs::copy_file(input / "1.mp4", input / name);
  Recorder recorder;
  BatchRequest r = request(input, output);
  r.jobs = 1;
  Batch batch(f.layout, r, recorder);
  std::atomic<int> finished{0};
  recorder.on_finished = [&](size_t, const jobs::ItemResult&) {
    if (++finished == 1) batch.pause();
  };
  recorder.on_note = [&](size_t index, const std::string& message) {
    if (index == 3 && message == "Сборка видео") batch.stop();
  };
  batch.start();
  for (int i = 0; i < 200 && finished < 1; i++) std::this_thread::sleep_for(std::chrono::milliseconds(50));
  std::this_thread::sleep_for(std::chrono::milliseconds(700));
  // На паузе: первый файл завершён, второй не выдан.
  CHECK_EQ(finished.load(), 1);
  CHECK_EQ(recorder.started_count(), 1u);
  {
    std::lock_guard lock(recorder.mutex);
    CHECK(recorder.states.back() == BatchState::paused);
  }
  batch.resume();
  batch.wait();
  CHECK(recorder.summary.stopped);
  CHECK_EQ(recorder.status_of("1.mp4"), "done");
  CHECK_EQ(recorder.status_of("2.mp4"), "done");
  CHECK_EQ(recorder.status_of("3.mp4"), "done");
  CHECK_EQ(recorder.status_of("4.mp4"), "stopped");
  CHECK_EQ(recorder.status_of("5.mp4"), "нет записи");  // после остановки новые файлы не выдаются
  CHECK(!fs::exists(output / "4.mp4"));
  CHECK(!has_temporary_video(output));
  CHECK(!fs::exists(f.layout.state() / "runs" / results::folder_key(platform::physical_path(output))));
  {
    std::lock_guard lock(recorder.mutex);
    CHECK(recorder.states.back() == BatchState::finished);
  }
  // Повторный запуск: подтверждённые результаты проверяются, остальные создаются.
  auto again = run(f.layout, r);
  CHECK_EQ(again->summary.verified, 3);
  CHECK_EQ(again->summary.done, 2);
  CHECK(!again->summary.stopped);
}

TEST(all_journal_and_cache_combinations_verify_own_results_and_keep_foreign_files) {
  for (const bool journal_on : {false, true})
    for (const bool cache_on : {false, true}) {
      Fixture f;
      jobs::Settings settings;
      settings.journal = journal_on;
      settings.audio_cache = cache_on;
      settings.save(f.layout);
      const jobs::Settings loaded = jobs::Settings::load(f.layout);
      jobs::Journal journal(f.layout.state() / "logs");
      journal.set_enabled(loaded.journal);
      const fs::path input = f.root / "in", output = f.root / "out";
      f.video(input / "a.mp4");
      CHECK_EQ(run(f.layout, request(input, output), &journal)->status_of("a.mp4"), "done");
      CHECK_EQ(run(f.layout, request(input, output), &journal)->status_of("a.mp4"), "verified");
      std::ofstream(output / "a.mp4", std::ios::binary | std::ios::trunc) << "foreign";
      CHECK(contains(run(f.layout, request(input, output), &journal)->status_of("a.mp4"), "не совпадает"));
      CHECK_EQ(read_text(output / "a.mp4"), "foreign");
      CHECK_EQ(fs::exists(f.layout.state() / "logs"), journal_on);
      // Отчёт и квитанция пишутся при любом положении переключателей.
      CHECK(!names_in(f.layout.state() / "reports").empty());
      CHECK(!names_in(f.layout.state() / "receipts").empty());
    }
}

TEST(modified_source_and_wrong_streams_are_rejected) {
  Fixture f;
  const fs::path input = f.root / "in";
  f.video(input / "a.mp4");
  // Файл без звука не подходит.
  f.ffmpeg({"-f", "lavfi", "-i", "color=s=64x64:d=1", "-c:v", "libx264", to_utf8(input / "silent.mp4")});
  auto result = run(f.layout, request(input, f.root / "out"));
  CHECK(contains(result->status_of("silent.mp4"), "Нужны видео и звуковая дорожка"));
  // Проверка потоков ловит подмену: результат с другим видеопотоком не подтверждается.
  const media::Tools tools = f.layout.tools();
  const Json info = media::probe(tools, input / "a.mp4", nullptr);
  f.ffmpeg({"-f", "lavfi", "-i", "color=s=32x32:d=1", "-f", "lavfi", "-i", "sine=duration=1", "-metadata:s:a:0",
            "language=rus", "-c:a", "aac", "-c:v", "libx264", to_utf8(f.root / "other.mp4")});
  try {
    media::verify(tools, info, f.root / "other.mp4", nullptr);
    CHECK(false);
  } catch (const Error& e) {
    CHECK(contains(e.what(), "Изменился видеопоток"));
  }
  media::verify(tools, info, f.root / "out" / "a.mp4", nullptr);
  CHECK(media::is_russian(info["streams"][1]));
  CHECK_EQ(media::source_language(Json{{"tags", {{"language", "GER"}}}}, "en"), "de");
  CHECK_EQ(media::source_language(Json{{"tags", {{"language", "und"}}}}, "fr"), "fr");
}

}  // namespace
