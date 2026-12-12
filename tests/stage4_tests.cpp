// Проверки этапа 4: партия, настройки и совместимость. Критерии R1–R4 на целом пути перевода:
// пауза и остановка посреди перевода, истечение обоих сроков в середине партии, объединение пауз,
// четыре сочетания журнала и кэша, очистка файлов запуска, консольные команды прежнего клиента.
// Сервис VOT, Яндекс OAuth, cloudflared и часы подменены; FFmpeg и модуль движка настоящие. Сеть не нужна.
#include <atomic>
#include <chrono>
#include <fstream>
#include <thread>

#include "../src/accounts/batch_gateway.hpp"
#include "../src/jobs/settings.hpp"
#include "fake_vot.hpp"
#include "fake_yandex.hpp"
#include "support.hpp"

using namespace vot;
using namespace vot::testing;
using jobs::BatchState;

namespace {

// Ждёт условия не дольше limit и сообщает, наступило ли оно.
bool eventually(const std::function<bool()>& condition, std::chrono::milliseconds limit = std::chrono::seconds(60)) {
  const auto deadline = std::chrono::steady_clock::now() + limit;
  while (!condition()) {
    if (std::chrono::steady_clock::now() > deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return true;
}

struct Watcher : Recorder {
  std::mutex notes_mutex;
  std::vector<std::string> notes;
  std::atomic<int> login_requests{0};
  std::function<void(const std::string&)> on_any_note;
  std::function<void()> on_login;
  Watcher() {
    on_note = [this](size_t, const std::string& note) {
      {
        std::lock_guard lock(notes_mutex);
        notes.push_back(note);
      }
      if (on_any_note) on_any_note(note);
    };
  }
  void login_required(const std::string&) override {
    login_requests++;
    if (on_login) on_login();
  }
  int noted(const std::string& part) {
    std::lock_guard lock(notes_mutex);
    int count = 0;
    for (const std::string& note : notes) count += contains(note, part) ? 1 : 0;
    return count;
  }
  std::string all_notes() {
    std::lock_guard lock(notes_mutex);
    std::string text;
    for (const std::string& note : notes) text += "\n       · " + note;
    return text;
  }
  BatchState last_state() {
    std::lock_guard lock(mutex);
    return states.empty() ? BatchState::preparing : states.back();
  }
  bool saw(BatchState wanted) {
    std::lock_guard lock(mutex);
    for (const BatchState state : states)
      if (state == wanted) return true;
    return false;
  }
};

BatchRequest batch_request(const Stage& stage, Voice voice, int jobs, const fs::path& output, bool with_account) {
  BatchRequest request;
  request.input = stage.source_root;
  request.output = output;
  request.voice = voice;
  request.jobs = jobs;
  if (with_account) request.account = "1";
  return request;
}

// Опубликованная ссылка отвечает: подготовленную часть можно скачать.
bool reachable(const Stage& stage, const std::string& tunnel_url) {
  const fs::path file = stage.root / (new_uuid() + ".probe");
  try {
    network::download(loopback(tunnel_url), file, nullptr, true);
  } catch (const Error&) {
    return false;
  }
  std::error_code ignored;
  const bool got = fs::file_size(file, ignored) > 0;
  fs::remove(file, ignored);
  return got;
}

int count_files(const fs::path& directory, const char* extension) {
  int count = 0;
  std::error_code error;
  if (!fs::exists(directory, error)) return 0;
  for (const auto& entry : fs::recursive_directory_iterator(directory))
    if (entry.is_regular_file() && entry.path().extension() == extension) count++;
  return count;
}

std::string all_text(const fs::path& directory) {
  std::string text;
  std::error_code error;
  if (!fs::exists(directory, error)) return text;
  for (const auto& entry : fs::recursive_directory_iterator(directory))
    if (entry.is_regular_file()) text += read_text(entry.path());
  return text;
}

bool has_temporary_file(const fs::path& directory) {
  std::error_code error;
  if (!fs::exists(directory, error)) return false;
  for (const auto& entry : fs::recursive_directory_iterator(directory))
    if (contains(to_utf8(entry.path().filename()), ".tmp")) return true;
  return false;
}

}  // namespace

// R1: пауза останавливает выдачу новых частей, уже отправленная часть завершается; «Продолжить» сохраняет позицию.
TEST(pause_holds_new_parts_inside_a_file_and_resume_keeps_the_position) {
  Stage stage;
  // Один файл с двумя иностранными дорожками: это две части одного задания, они переводятся по очереди.
  const fs::path source = stage.source_root / "two.mkv";
  fs::create_directories(stage.source_root);
  stage.ffmpeg({"-f", "lavfi", "-i", "color=s=64x64:r=5:d=6", "-f", "lavfi", "-i", "sine=f=330:d=6", "-f", "lavfi", "-i",
                "sine=f=550:d=6", "-map", "0:v", "-map", "1:a", "-map", "2:a", "-metadata:s:a:0", "language=eng",
                "-metadata:s:a:1", "language=fra", "-c:a", "aac", "-b:a", "32k", "-c:v", "libx264", "-preset", "ultrafast",
                to_utf8(source)});
  std::atomic<bool> release{false};
  stage.service.answer = [&](const Asked& asked, int, const std::string&) {
    // Первая часть «обрабатывается сервисом», пока проверка не убедится, что партия на паузе.
    return release ? Answer::finished(loopback(asked.url), true) : Answer::waiting(10);
  };
  Watcher watcher;
  provider::Dubbing dubbing(stage.options(1), stage.service);
  Batch batch(stage.layout, batch_request(stage, Voice::live, 1, stage.root / "out", true), watcher, nullptr, &dubbing,
              &stage.accounts);
  batch.start();
  // Первая часть отправлена и опрашивается: ставим паузу.
  CHECK(eventually([&] { return stage.service.translations().size() >= 2; }));
  batch.pause();
  CHECK(eventually([&] { return watcher.last_state() == BatchState::paused; }));
  CHECK_EQ(stage.service.urls().size(), 1u);
  // Уже отправленная часть завершается и на паузе.
  release = true;
  // Вторая дорожка подготовлена, но в сервис не уходит, пока партия на паузе.
  CHECK(eventually([&] { return watcher.noted("Подготовка звука") == 2; }));
  std::this_thread::sleep_for(std::chrono::milliseconds(700));
  CHECK_EQ(stage.service.urls().size(), 1u);
  CHECK(watcher.last_state() == BatchState::paused);
  CHECK_EQ(watcher.started_count(), 1u);
  CHECK(!fs::exists(stage.root / "out" / "two.mkv"));

  batch.resume();
  batch.wait();
  CHECK_EQ(watcher.status_of("two.mkv"), "done");
  // Позиция сохранена: первая часть не отправлялась заново, вторая отправлена один раз.
  CHECK_EQ(stage.service.urls().size(), 2u);
  CHECK(!watcher.summary.stopped);
  const Json info = stage.probe(stage.root / "out" / "two.mkv");
  int russian = 0;
  for (const Json& stream : info["streams"])
    if (media::is_audio(stream) && language_of(stream) == "rus") russian++;
  CHECK_EQ(russian, 2);
}

// R1: остановка не оставляет доступных ссылок, работников и частично опубликованных видео.
TEST(stop_during_translation_leaves_no_links_workers_or_partial_videos) {
  Stage stage;
  stage.foreign("a.mp4", 6);
  stage.foreign("b.mp4", 6);
  std::atomic<bool> finish{false};
  stage.service.answer = [&](const Asked& asked, int, const std::string&) {
    return finish ? Answer::finished(loopback(asked.url), true) : Answer::waiting(10);
  };
  const fs::path output = stage.root / "out";
  std::set<std::string> links;
  {
    Watcher watcher;
    provider::Dubbing dubbing(stage.options(2), stage.service);
    Batch batch(stage.layout, batch_request(stage, Voice::live, 2, output, true), watcher, nullptr, &dubbing, &stage.accounts);
    batch.start();
    // Обе части опубликованы и опрашиваются.
    CHECK(eventually([&] {
      std::lock_guard lock(stage.service.mutex);
      int polled = 0;
      for (const auto& [url, count] : stage.service.polls) polled += count >= 2 ? 1 : 0;
      return polled == 2;
    }));
    links = stage.service.urls();
    CHECK_EQ(links.size(), 2u);
    for (const std::string& link : links) CHECK(reachable(stage, link));

    batch.stop();
    batch.wait();
    CHECK(watcher.summary.stopped);
    CHECK_EQ(watcher.status_of("a.mp4"), "stopped");
    CHECK_EQ(watcher.status_of("b.mp4"), "stopped");
    CHECK(watcher.last_state() == BatchState::finished);
    // Ссылки отозваны сразу, хотя сервер публикации ещё жив; запросы к сервису прекратились.
    for (const std::string& link : links) CHECK(!reachable(stage, link));
    const size_t calls = stage.service.translations().size();
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    CHECK_EQ(stage.service.translations().size(), calls);
    // Ни готовых, ни временных видео; запись о незаконченной публикации убрана.
    CHECK_EQ(count_files(output, ".mp4"), 0);
    CHECK(!has_temporary_file(output));
    CHECK(!fs::exists(stage.layout.state() / "runs" / results::folder_key(platform::physical_path(output))));
    // Отчёт помнит, что партия остановлена, и не содержит ссылок.
    const Json report = *try_read_json(watcher.summary.report);
    CHECK(!contains(report.dump(), "trycloudflare"));
  }
  // Рабочая папка запуска убрана вместе с поставщиком; неподтверждённая озвучка в кэш не попала.
  CHECK(fs::is_empty(stage.layout.state() / "work"));
  CHECK_EQ(count_files(stage.layout.state() / "cache", ".audio"), 0);

  // Повторный запуск после остановки проходит весь путь.
  finish = true;
  const auto again = stage.run(Voice::live);
  CHECK_EQ(again->recorder->summary.done, 2);
  CHECK(!again->recorder->summary.stopped);
}

namespace {

// Яндекс OAuth и сервис VOT за одним маршрутом служебных запросов, как в программе.
struct BothServices : network::Transport {
  FakeYandex& yandex;
  FakeVot& service;
  BothServices(FakeYandex& y, FakeVot& v) : yandex(y), service(v) {}
  network::Response send(const network::Request& request, CancelToken* cancel) override {
    return contains(request.url, "api.browser.yandex.ru") ? service.send(request, cancel) : yandex.send(request, cancel);
  }
};

// Часы аккаунтов идут вместе с часами перевода.
struct SharedClock : accounts::Clock {
  std::function<int64_t()> now_ms;
  int64_t now() const override { return now_ms() / 1000; }
};

}  // namespace

// R3: вход Яндекс ID и служебная сессия VOT истекают посреди партии. Оба срока продлеваются сами,
// опрос продолжается на тех же частях и под тем же аккаунтом, окно входа не появляется.
TEST(both_terms_expire_mid_batch_and_polling_continues_on_the_same_parts) {
  Stage stage;
  for (const char* name : {"1.mp4", "2.mp4", "3.mp4", "4.mp4"}) stage.foreign(name, 6);
  FakeYandex yandex;
  yandex.secret = "own-secret";
  yandex.lifetime = 600;  // вход на 10 минут: продление за минуту до конца срока
  stage.service.session_seconds = 300;
  BothServices services(yandex, stage.service);
  SharedClock clock;
  clock.now_ms = stage.clock.now_ms;
  accounts::Accounts store(stage.root / "accounts", services, clock);
  store.set_own_client(accounts::OwnClient{"own-client", "own-secret"});
  const auto login = store.begin_login();
  const std::string id = store.complete_login(login.state, yandex.authorize(login.url, "1001", "anna")).account.id;
  accounts::BatchGateway gateway(store);

  std::mutex mutex;
  std::map<std::string, int64_t> first_poll, first_seen;  // по ссылке части и по токену
  std::vector<int64_t> refresh_times;
  std::atomic<int> expired_sent{0}, stale_sent{0};
  yandex.before_refresh_reply = [&] {
    std::lock_guard lock(mutex);
    refresh_times.push_back(stage.clock.now_ms());
  };
  stage.service.answer = [&](const Asked& asked, int, const std::string& authorization) {
    const int64_t now = stage.clock.now_ms();
    const std::string token = authorization.size() > 6 ? authorization.substr(6) : std::string();
    bool valid;
    {
      std::lock_guard lock(yandex.mutex);
      valid = yandex.access_user.count(token) > 0;
    }
    int64_t started;
    {
      std::lock_guard lock(mutex);
      started = first_poll.emplace(asked.url, now).first->second;
      const int64_t seen = first_seen.emplace(token, now).first->second;
      if (now - seen > yandex.lifetime * 1000) expired_sent++;  // токен старше своего срока
    }
    if (!valid) {
      // Токен только что заменён продлением: сервис отвечает так же, как на отозванный вход.
      stale_sent++;
      Answer denied;
      denied.status = 7;
      return denied;
    }
    // Каждая часть обрабатывается 25 минут: за это время проходят и срок входа, и несколько сроков сессии.
    return now - started < 1500000 ? Answer::waiting(60) : Answer::finished(loopback(asked.url), true);
  };

  Watcher watcher;
  provider::Dubbing dubbing(stage.options(4), services);
  BatchRequest request = batch_request(stage, Voice::live, 4, stage.root / "out", false);
  request.account = id;
  Batch batch(stage.layout, request, watcher, nullptr, &dubbing, &gateway);
  batch.start();
  batch.wait();
  for (const char* name : {"1.mp4", "2.mp4", "3.mp4", "4.mp4"}) CHECK_EQ(watcher.status_of(name), "done");

  // Вход продлён без участия пользователя, по сроку, а не после отказа сервера.
  CHECK_EQ(watcher.login_requests.load(), 0);
  CHECK(!watcher.saw(BatchState::waiting_login));
  CHECK(yandex.refresh_calls.load() >= 2);
  CHECK_EQ(expired_sent.load(), 0);
  // Четыре одновременных опроса на границе срока дают один обмен: обмены не идут парами.
  {
    std::lock_guard lock(mutex);
    for (size_t i = 1; i < refresh_times.size(); i++) CHECK(refresh_times[i] - refresh_times[i - 1] >= 400000);
    CHECK(first_seen.size() >= 3u);  // в переводе участвовали первый и продлённые токены
  }
  // Отказ из-за только что заменённого токена возможен лишь в момент обмена и входа не требует.
  CHECK(stale_sent.load() <= int(4 * refresh_times.size()));
  // Служебная сессия заменялась по своему сроку, а каждая часть опрашивалась по одной и той же ссылке.
  CHECK(stage.service.sessions() >= 4);
  CHECK_EQ(stage.service.urls().size(), 4u);
  for (const auto& call : stage.service.translations()) CHECK(call.authorization.rfind("OAuth access-", 0) == 0);
  // Запись аккаунта осталась одна, под тем же ID.
  CHECK_EQ(store.list().size(), 1u);
  CHECK_EQ(store.list()[0].id, id);
}

// R3: ожидание входа и пауза Яндекса не входят в срок задания: истёкший за это время таймер
// не завершает часть сразу после восстановления.
TEST(waiting_for_login_and_provider_pause_do_not_use_up_the_part_deadline) {
  Stage stage(2000);  // час проходит за 1,8 с
  stage.foreign("lesson.mp4", 6);
  std::atomic<int> total{0};
  stage.service.answer = [&](const Asked& asked, int, const std::string& authorization) {
    const int call = ++total;
    if (call == 1) {
      // Пауза Яндекса на 40 минут при сроке ожидания части 30 минут.
      Answer limited;
      limited.http = 429;
      limited.retry_after = "2400";
      return limited;
    }
    if (authorization != "OAuth token-2") {
      Answer denied;
      denied.status = 7;
      return denied;
    }
    return call < 5 ? Answer::waiting(10) : Answer::finished(loopback(asked.url), true);
  };
  Watcher watcher;
  provider::Dubbing dubbing(stage.options(), stage.service);
  Batch batch(stage.layout, batch_request(stage, Voice::live, 2, stage.root / "out", true), watcher, nullptr, &dubbing,
              &stage.accounts);
  std::thread user;
  int64_t asked_at = 0, logged_at = 0;
  watcher.on_login = [&] {
    asked_at = stage.clock.now_ms();
    user = std::thread([&] {
      // Пользователь входит через 50 минут.
      stage.clock.sleep(3000000, nullptr);
      logged_at = stage.clock.now_ms();
      stage.accounts.login("token-2");
      batch.account_updated();
    });
  };
  batch.start();
  batch.wait();
  if (user.joinable()) user.join();
  if (watcher.status_of("lesson.mp4") != "done") throw Failure("файл: " + watcher.status_of("lesson.mp4") + watcher.all_notes());
  CHECK_EQ(watcher.login_requests.load(), 1);
  CHECK(logged_at - asked_at >= 3000000);
  CHECK(watcher.noted("Яндекс ограничил частоту") == 1);
  const auto calls = stage.service.translations();
  CHECK(calls[1].at - calls[0].at >= 2400000);  // до конца паузы запросов не было
  CHECK_EQ(stage.service.urls().size(), 1u);    // часть не публиковалась заново
  // Срок общей паузы на диске и после перезапуска тот же.
  const Json saved = *try_read_json(stage.layout.state() / "yandex-retry.json");
  CHECK(saved["until"].get<int64_t>() >= calls[0].at + 2400000);
}

TEST(batch_reports_its_own_reason_for_a_vot_failure) {
  Stage stage;
  stage.foreign("lesson.mp4", 6);
  stage.service.answer = [](const Asked&, int, const std::string&) {
    return Answer::failed("OAuth synthetic-vot-token https://diagnostics.invalid/synthetic-vot-url: чужой текст");
  };
  const fs::path logs = stage.layout.state() / "logs";
  jobs::Journal journal(logs);
  journal.set_enabled(true);
  Recorder observer;
  provider::Dubbing dubbing(stage.options(1), stage.service);
  Batch batch(stage.layout, batch_request(stage, Voice::standard, 1, stage.root / "out", false), observer, &journal,
              &dubbing);
  batch.start();
  batch.wait();

  CHECK_EQ(stage.service.translations().size(), 1u);
  CHECK_EQ(observer.items.size(), 1u);
  const auto report = try_read_json(observer.summary.report);
  CHECK(report.has_value());
  const auto& reported = report->at("items").at(0);
  const std::string log = all_text(logs);
  for (const char* marker : {"synthetic-vot-token", "synthetic-vot-url", "чужой текст"}) {
    CHECK(!contains(observer.items.front().error, marker));
    CHECK(!contains(report->dump(), marker));
    CHECK(!contains(log, marker));
  }
  const std::string reason = "Яндекс не смог перевести видео.";
  CHECK_EQ(observer.items.front().status, "error");
  CHECK_EQ(observer.items.front().error, reason);
  CHECK_EQ(reported.at("status").get<std::string>(), "error");
  CHECK_EQ(reported.at("error").get<std::string>(), reason);
  CHECK(contains(log, "\"event\":\"item\""));
  CHECK(contains(log, "\"status\":\"error\""));
  CHECK(contains(log, "\"error\":\"" + reason + "\""));
}

TEST(batch_reports_each_failed_part_and_uses_the_first_by_part_order) {
  Stage stage;
  const fs::path source = stage.source_root / "long.mkv";
  fs::create_directories(stage.source_root);
  stage.ffmpeg({"-f", "lavfi", "-i", "color=s=64x64:r=2:d=1300", "-f", "lavfi", "-i", "sine=f=330:r=22050:d=1300",
                "-af", "volume=0:enable='between(t,430,431.5)+between(t,880,882)'", "-metadata:s:a:0", "language=eng",
                "-c:a", "aac", "-b:a", "16k", "-c:v", "libx264", "-preset", "ultrafast", to_utf8(source)});
  Watcher watcher;
  const std::string first = "Часть 1 из 3 не переведена: Яндекс не смог перевести видео.";
  const std::string second = "Часть 2 из 3 не переведена: Сервис перевода не отвечает.";
  stage.service.answer = [&](const Asked& asked, int, const std::string&) {
    if (std::abs(asked.duration - 430.75) < 1) {
      // Первая часть завершается позже второй. Итог должен учитывать порядок частей.
      CHECK(eventually([&] { return watcher.noted("Часть 2 из 3 не переведена") == 1; }));
      return Answer::failed("OAuth synthetic-part-token https://diagnostics.invalid/synthetic-part-url");
    }
    Answer unavailable;
    unavailable.http = 502;
    return unavailable;
  };
  const fs::path logs = stage.layout.state() / "logs";
  jobs::Journal journal(logs);
  journal.set_enabled(true);
  provider::Dubbing dubbing(stage.options(3), stage.service);
  Batch batch(stage.layout, batch_request(stage, Voice::standard, 3, stage.root / "out", false), watcher, &journal,
              &dubbing);
  batch.start();
  batch.wait();

  CHECK_EQ(stage.service.urls().size(), 3u);
  CHECK_EQ(stage.service.translations().size(), 9u);  // Один обычный отказ и два исчерпанных временных сбоя.
  CHECK_EQ(watcher.status_of("long.mkv"), "error: Яндекс не смог перевести видео.");
  CHECK_EQ(watcher.noted(first), 1);
  CHECK_EQ(watcher.noted(second), 1);
  const auto report = try_read_json(watcher.summary.report);
  CHECK(report.has_value());
  CHECK_EQ(report->at("items").at(0).at("error").get<std::string>(), "Яндекс не смог перевести видео.");
  const std::string log = all_text(logs);
  for (const auto& note : {first, second}) CHECK(contains(log, "\"message\":\"" + note + "\""));
  CHECK(contains(log, "\"error\":\"Яндекс не смог перевести видео.\""));
  for (const char* marker : {"synthetic-part-token", "synthetic-part-url"}) {
    CHECK_EQ(watcher.noted(marker), 0);
    CHECK(!contains(report->dump(), marker));
    CHECK(!contains(log, marker));
  }
}

TEST(all_journal_and_cache_combinations_hold_on_the_translation_path) {
  for (const bool journal_on : {false, true})
    for (const bool cache_on : {false, true}) {
      Stage stage;
      stage.foreign("lesson.mp4", 6);
      jobs::Settings settings;
      settings.journal = journal_on;
      settings.audio_cache = cache_on;
      settings.save(stage.layout);
      const jobs::Settings loaded = jobs::Settings::load(stage.layout);
      CHECK_EQ(loaded.journal, journal_on);
      CHECK_EQ(loaded.audio_cache, cache_on);
      jobs::Journal journal(stage.layout.state() / "logs");
      journal.set_enabled(loaded.journal);
      const auto run_to = [&](const fs::path& output) {
        auto watcher = std::make_unique<Watcher>();
        provider::Dubbing dubbing(stage.options(2, loaded.audio_cache), stage.service);
        Batch batch(stage.layout, batch_request(stage, Voice::live, 2, output, true), *watcher, &journal, &dubbing,
                    &stage.accounts);
        batch.start();
        batch.wait();
        return watcher;
      };
      const fs::path first = stage.root / "out", second = stage.root / "out-2";
      CHECK_EQ(run_to(first)->status_of("lesson.mp4"), "done");
      const size_t asked = stage.service.urls().size();
      CHECK_EQ(asked, 1u);
      // Повторное открытие проверенного результата.
      CHECK_EQ(run_to(first)->status_of("lesson.mp4"), "verified");
      CHECK_EQ(stage.service.urls().size(), asked);
      // Чужой файл под именем результата: конфликт, файл цел.
      std::ofstream(first / "lesson.mp4", std::ios::binary | std::ios::trunc) << "foreign";
      CHECK(contains(run_to(first)->status_of("lesson.mp4"), "не совпадает"));
      CHECK_EQ(read_text(first / "lesson.mp4"), "foreign");
      // Новая партия для другого вывода.
      const auto other = run_to(second);
      CHECK_EQ(other->status_of("lesson.mp4"), "done");
      CHECK_EQ(stage.service.urls().size(), cache_on ? asked : asked + 1);
      CHECK_EQ(other->noted("из кэша"), cache_on ? 1 : 0);
      CHECK_EQ(run_to(second)->status_of("lesson.mp4"), "verified");

      // Постоянный аудиокэш существует только при включённой настройке; рабочая папка пуста в обоих случаях.
      CHECK_EQ(count_files(stage.layout.state() / "cache", ".audio"), cache_on ? 1 : 0);
      CHECK(fs::is_empty(stage.layout.state() / "work"));
      // Отчёт, квитанции и срок паузы не зависят от переключателей.
      CHECK(count_files(stage.layout.state() / "reports", ".json") >= 5);
      CHECK(count_files(stage.layout.state() / "receipts", ".json") >= 1);
      // Журнал: файла нет, пока он выключен; включённый пишет ход дорожек без ссылок и токенов.
      CHECK_EQ(fs::exists(stage.layout.state() / "logs"), journal_on);
      if (journal_on) {
        const std::string text = all_text(stage.layout.state() / "logs");
        CHECK(contains(text, "\"event\":\"note\""));
        CHECK(contains(text, "Звук отправлен в VOT"));
        CHECK(contains(text, "lesson.mp4"));
        for (const char* secret : {"trycloudflare", "token-1", "OAuth", "127.0.0.1"}) CHECK(!contains(text, secret));
      }
    }
}

TEST(files_of_a_crashed_run_are_cleaned_and_a_running_one_is_left_alone) {
  Stage stage;
  const fs::path works = stage.layout.state() / "work";
  // После аварийного выхода остались рабочая папка и подготовленный звук.
  const fs::path crashed = works / new_uuid();
  fs::create_directories(crashed);
  std::ofstream(crashed / (new_uuid() + ".mp4"), std::ios::binary) << "prepared";
  // Посторонняя папка рядом не принадлежит ни одному запуску.
  fs::create_directories(works / "notes");
  std::ofstream(works / "notes" / "keep.txt") << "keep";

  const auto run_folders = [&] {
    std::set<std::string> names;
    for (const auto& entry : fs::directory_iterator(works))
      if (is_uuid(to_utf8(entry.path().filename()))) names.insert(to_utf8(entry.path().filename()));
    return names;
  };
  {
    provider::Dubbing running(stage.options(), stage.service);
    // Запуск убрал за упавшим и завёл свою папку.
    CHECK(!fs::exists(crashed));
    const auto mine = run_folders();
    CHECK_EQ(mine.size(), 1u);
    std::ofstream(works / *mine.begin() / "part.audio", std::ios::binary) << "in progress";
    {
      // Второй экземпляр программы работает одновременно и чужую папку не трогает.
      provider::Dubbing neighbour(stage.options(), stage.service);
      CHECK_EQ(run_folders().size(), 2u);
      CHECK(fs::exists(works / *mine.begin() / "part.audio"));
    }
    CHECK_EQ(run_folders().size(), 1u);
    CHECK(fs::exists(works / *mine.begin() / "part.audio"));
  }
  CHECK(run_folders().empty());
  CHECK_EQ(read_text(works / "notes" / "keep.txt"), "keep");
}

namespace {

struct Console {
  fs::path exe;
  platform::ProcessResult run(const std::vector<std::string>& args) const { return platform::run(exe, args, nullptr); }
};

// Окружение консольного запуска на время проверки: временная поставка, без токена и прокси из окружения.
struct ConsoleEnvironment {
  explicit ConsoleEnvironment(const Fixture& fixture) {
    platform::set_environment("VOT_HOME", to_utf8(fixture.layout.home));
    platform::set_environment("VOT_BIN", real_bin.empty() ? std::string() : to_utf8(real_bin));
    platform::set_environment("VOT_YANDEX_TOKEN", "");
  }
  ~ConsoleEnvironment() {
    platform::set_environment("VOT_HOME", "");
    platform::set_environment("VOT_BIN", "");
  }
};

}  // namespace

// Этап 4: консольный запуск понимает параметры прежнего translate.cmd и возвращает те же коды.
TEST(console_keeps_the_parameters_and_exit_codes_of_the_previous_translate_command) {
  const Console console{helper("vot-cli")};
  Fixture f;
  const ConsoleEnvironment environment(f);
  const fs::path input = f.root / "in", output = f.root / "out";
  f.video(input / "a.mp4");
  const std::string in = to_utf8(input), out = to_utf8(output);

  // Справка — код 0, вызов без источника — подсказка и код 2, как у прежнего клиента.
  const auto help = console.run({"--help"});
  CHECK_EQ(help.exit_code, 0);
  for (const char* option : {"--output", "--voice standard", "--limit", "--jobs", "--lang", "--proxy URL", "-o"})
    CHECK(contains(help.out, option));
  const auto bare = console.run({});
  CHECK_EQ(bare.exit_code, 2);
  CHECK(contains(bare.out, "--voice standard"));
  CHECK_EQ(console.run({in, in}).exit_code, 2);

  // Недопустимые значения: то же сообщение и код 1; ни один файл не тронут.
  const std::vector<std::pair<std::vector<std::string>, std::string>> refused = {
      {{in, "--jobs", "13"}, "--jobs должен быть целым числом от 1 до 12."},
      {{in, "--jobs", "0"}, "--jobs должен быть целым числом от 1 до 12."},
      {{in, "--voice", "fast"}, "Выберите --voice live или --voice standard."},
      {{in, "--limit", "0"}, "--limit должен быть положительным целым числом."},
      {{in, "--lang", "english"}, "Укажите двухбуквенный код исходного языка."},
      {{in, "--output", "  "}, "Укажите путь в --output."},
      {{in, "--proxy", " "}, "Укажите адрес SOCKS5 после --proxy."},
      {{in, "--speed", "2"}, "Неизвестный параметр --speed."},
      {{to_utf8(f.root / "missing"), "--voice", "standard"}, "Источник не найден"},
  };
  for (const auto& [args, message] : refused) {
    const auto result = console.run(args);
    if (result.exit_code != 1 || !contains(result.err, message))
      throw Failure("параметры «" + args[1] + " " + (args.size() > 2 ? args[2] : "") + "»: код " +
                    std::to_string(result.exit_code) + ", сообщение: " + result.err);
  }
  CHECK(!fs::exists(output));

  // Прежние параметры в длинной, короткой и слитной форме; строки вывода те же.
  const auto first = console.run({in, "-o", out, "--voice", "standard", "--jobs", "2", "--limit", "5", "--lang", "en"});
  if (first.exit_code != 0) throw Failure("перевод: код " + std::to_string(first.exit_code) + "\n" + first.out + first.err);
  CHECK(contains(first.out, "Режим: standard. Видео: 1. Потоков: 2."));
  CHECK(contains(first.out, "1/1 a.mp4 | done"));
  CHECK(contains(first.out, "Отчёт: "));
  CHECK(fs::exists(output / "a.mp4"));
  const auto second = console.run({in, "--output=" + out, "--voice=standard"});
  CHECK_EQ(second.exit_code, 0);
  CHECK(contains(second.out, "1/1 a.mp4 | verified"));

  // Ошибка файла — код 1: чужой файл под именем результата остаётся на месте.
  std::ofstream(output / "a.mp4", std::ios::binary | std::ios::trunc) << "foreign";
  const auto conflict = console.run({in, "--output", out, "--voice", "standard"});
  CHECK_EQ(conflict.exit_code, 1);
  CHECK(contains(conflict.out, "1/1 a.mp4 | "));
  CHECK_EQ(read_text(output / "a.mp4"), "foreign");

  // Live Voice без входа: дорожка, которой нужен перевод, не переводится, код 1.
  Fixture g;
  const ConsoleEnvironment other(g);
  g.video(g.root / "in" / "en.mp4", "eng");
  const auto live = console.run({to_utf8(g.root / "in")});
  CHECK_EQ(live.exit_code, 1);
  CHECK(contains(live.out, "Режим: live. Видео: 1. Потоков: 4."));
  CHECK(contains(live.err, "vot-cli login"));
  CHECK(!fs::exists(g.root / "in" / "VOT" / "en.mp4"));
}

// Этап 4: login --check сохраняет смысл и коды прежнего login.cmd --check.
TEST(console_login_check_keeps_the_meaning_and_exit_codes_of_the_previous_command) {
  const Console console{helper("vot-cli")};
  Fixture f;
  const ConsoleEnvironment environment(f);
  // Входа нет: код 1 и подсказка, сеть не нужна. Прежний login.cmd всегда добавлял --open.
  for (const std::vector<std::string>& args :
       {std::vector<std::string>{"login", "--check"}, std::vector<std::string>{"login", "--open", "--check"}}) {
    const auto result = console.run(args);
    CHECK_EQ(result.exit_code, 1);
    CHECK(contains(result.err, "Вход ещё не выполнен"));
    CHECK(contains(result.out, "Служебные запросы: напрямую."));
  }
  // Пошаговый вход прежнего клиента заменён одной командой: параметр назван, код 1.
  const auto link = console.run({"login", "--link"});
  CHECK_EQ(link.exit_code, 1);
  CHECK(contains(link.err, "--link"));
  CHECK_EQ(console.run({"login", "--check", "--proxy"}).exit_code, 1);
  CHECK_EQ(console.run({"login", "--check", "--proxy", " "}).exit_code, 1);
  CHECK_EQ(console.run({"login", "--check", "--account", "42"}).exit_code, 1);
  const auto list = console.run({"accounts"});
  CHECK_EQ(list.exit_code, 0);
  CHECK(contains(list.out, "Аккаунтов нет"));
  // Состояние не создавалось сверх служебного: записей аккаунтов нет.
  CHECK_EQ(count_files(f.layout.state() / "accounts", ".account"), 0);
}
