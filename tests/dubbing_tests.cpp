// Проверки этапа 3: публикация звука, нарезка и перевод дорожки через настоящий модуль движка.
// Сервис VOT заменён подменой на уровне транспорта, cloudflared — программой fake-cloudflared, сеть не нужна.
#include <chrono>
#include <cstring>
#include <fstream>
#include <set>
#include <thread>

#ifdef _WIN32
#include <winsock2.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "../src/network/relay.hpp"
#include "../src/provider/dubbing.hpp"
#include "fake_vot.hpp"
#include "support.hpp"

using namespace vot;
using namespace vot::testing;
using jobs::Batch;
using jobs::BatchRequest;
using results::Voice;

TEST(file_server_serves_only_published_files_with_ranges) {
  Fixture fixture;
  const fs::path file = fixture.root / "звук.mp4";
  std::string content;
  for (int i = 0; i < 100000; i++) content += char('a' + i % 23);
  std::ofstream(file, std::ios::binary) << content;
  network::FileServer server;
  const std::string path = server.publish(file);
  CHECK_EQ(path.size(), 69u);
  const std::string base = "http://127.0.0.1:" + std::to_string(server.port());
  const auto transport = network::make_transport("", true);
  const auto ask = [&](const std::string& method, const std::string& target, const std::string& range = "") {
    network::Request request;
    request.method = method;
    request.url = base + target;
    request.max_response = 200000;
    if (!range.empty()) request.headers.emplace_back("Range", range);
    return transport->send(request);
  };
  const auto whole = ask("GET", path);
  CHECK_EQ(whole.status, 200);
  CHECK(whole.body == content);
  CHECK_EQ(server.served_bytes(), content.size());
  const auto middle = ask("GET", path, "bytes=2-5");
  CHECK_EQ(middle.status, 206);
  CHECK_EQ(middle.body, content.substr(2, 4));
  const auto tail = ask("GET", path, "bytes=-3");
  CHECK_EQ(tail.status, 206);
  CHECK_EQ(tail.body, content.substr(content.size() - 3));
  const auto rest = ask("GET", path, "bytes=99990-");
  CHECK_EQ(rest.body, content.substr(99990));
  CHECK_EQ(ask("GET", path, "bytes=200000-").status, 416);
  CHECK_EQ(ask("GET", path, "bytes=5-2").status, 416);
  const auto head = ask("HEAD", path);
  CHECK_EQ(head.status, 200);
  CHECK(head.body.empty());
  CHECK_EQ(ask("GET", "/" + std::string(64, '0') + ".mp4").status, 404);
  CHECK_EQ(ask("GET", "/").status, 404);
  CHECK_EQ(ask("POST", path).status, 404);
  CHECK_EQ(ask("DELETE", path).status, 404);

  // Скачивание готовой озвучки в файл тем же путём, каким его делает перевод.
  const fs::path copy = fixture.root / "копия.audio";
  network::download(base + path, copy, nullptr, true);
  CHECK_EQ(fs::file_size(copy), content.size());
  CHECK_EQ(platform::sha256_file(copy, nullptr), platform::sha256_file(file, nullptr));
  bool refused = false;
  try {
    network::download(base + path, copy, nullptr);  // без разрешения для проверок — только HTTPS
  } catch (const Error&) {
    refused = true;
  }
  CHECK(refused);

  server.revoke(path);
  CHECK_EQ(ask("GET", path).status, 404);
  bool missing = false;
  try {
    network::download(base + path, copy, nullptr, true);
  } catch (const Error& failure) {
    missing = contains(failure.what(), "HTTP 404");
  }
  CHECK(missing);
}

namespace {

// Управляем чтением и закрытием сокета независимо от Content-Length.
struct LocalClient {
#ifdef _WIN32
  const SOCKET socket = ::socket(AF_INET, SOCK_STREAM, 0);
#else
  const int socket = ::socket(AF_INET, SOCK_STREAM, 0);
#endif

  LocalClient() = default;
  LocalClient(const LocalClient&) = delete;
  LocalClient& operator=(const LocalClient&) = delete;

  ~LocalClient() {
#ifdef _WIN32
    closesocket(socket);
#else
    close(socket);
#endif
  }

  void request(int port, const std::string& path, bool complete = true) const {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(uint16_t(port));
    const int window = 65536;
    CHECK_EQ(setsockopt(socket, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&window), sizeof window), 0);
    CHECK_EQ(connect(socket, reinterpret_cast<sockaddr*>(&address), sizeof address), 0);
    const std::string text = "GET " + path + " HTTP/1.1\r\nHost: localhost\r\n" + (complete ? "\r\n" : "");
    CHECK_EQ(send(socket, text.data(), int(text.size()), 0), int(text.size()));
  }

  std::string read_chunk() const {
    fd_set readers;
    FD_ZERO(&readers);
    FD_SET(socket, &readers);
    timeval timeout{4, 0};
    CHECK_EQ(select(int(socket + 1), &readers, nullptr, nullptr, &timeout), 1);
    char buffer[257];
    const auto got = recv(socket, buffer, sizeof buffer, 0);
    if (got < 0) {
#ifdef _WIN32
      const int error = WSAGetLastError();
#else
      const int error = errno;
#endif
      throw Failure("Ошибка чтения ответа локального сервера: " + std::to_string(error));
    }
    return std::string(buffer, size_t(got));
  }

  std::string read_headers() const {
    std::string response;
    while (response.find("\r\n\r\n") == std::string::npos) {
      const auto chunk = read_chunk();
      CHECK(!chunk.empty());
      response += chunk;
    }
    return response;
  }
};

}  // namespace

TEST(file_server_delivers_the_full_response_to_a_slow_reader) {
  Fixture fixture;
  const auto file = fixture.root / "audio.mp4";
  const std::string content(100000, 'x');
  std::ofstream(file, std::ios::binary) << content;
  network::FileServer server;
  LocalClient client;
  client.request(server.port(), server.publish(file));
  // Клиент не закрывает соединение первым. Сервер должен передать всё тело и прислать EOF.
  auto response = client.read_headers();
  while (true) {
    const auto chunk = client.read_chunk();
    if (chunk.empty()) break;
    response += chunk;
  }
  CHECK(response.starts_with("HTTP/1.1 200 OK\r\n"));
  CHECK(contains(response, "\r\nContent-Length: 100000\r\n"));
  CHECK(response.substr(response.find("\r\n\r\n") + 4) == content);
}

TEST(file_server_handles_disconnect_and_stops_with_blocked_clients) {
  Fixture fixture;
  const auto file = fixture.root / "audio.mp4";
  std::ofstream(file, std::ios::binary) << std::string(8 << 20, 'x');
  auto server = std::make_unique<network::FileServer>();
  const auto path = server->publish(file);
  {
    LocalClient aborted;
    aborted.request(server->port(), path);
    CHECK(!aborted.read_chunk().empty());
    const linger reset{1, 0};
    CHECK_EQ(setsockopt(aborted.socket, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&reset), sizeof reset), 0);
  }
  // При остановке один клиент не закончил запрос, другой ждёт EOF, третий не читает тело.
  LocalClient incomplete, waiting, stalled;
  incomplete.request(server->port(), path, false);
  waiting.request(server->port(), "/");
  CHECK(waiting.read_headers().starts_with("HTTP/1.1 404 Not Found\r\n"));
  stalled.request(server->port(), path);
  CHECK(stalled.read_headers().starts_with("HTTP/1.1 200 OK\r\n"));
  const auto start = std::chrono::steady_clock::now();
  server.reset();
  CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(1));
  CHECK(waiting.read_chunk().empty());
  CHECK(fs::remove(file));
}

TEST(tunnel_reports_its_address_and_failures) {
  const fs::path cloudflared = helper("fake-cloudflared");
  std::error_code ignored;
  fs::remove(signal_file("stop"), ignored);
  fs::remove(signal_file("fail"), ignored);
  {
    network::Tunnel tunnel(cloudflared, 4321, nullptr);
    CHECK(contains(tunnel.base_url(), "https://p4321-"));
    CHECK(contains(tunnel.base_url(), ".trycloudflare.com"));
    CHECK(tunnel.alive());
    std::ofstream(signal_file("stop")) << "1";
    for (int i = 0; i < 200 && tunnel.alive(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(!tunnel.alive());
  }
  std::ofstream(signal_file("fail")) << "1";
  std::string reason;
  try {
    network::Tunnel tunnel(cloudflared, 4321, nullptr);
  } catch (const Error& failure) {
    reason = failure.what();
  }
  fs::remove(signal_file("fail"), ignored);
  CHECK(contains(reason, "Cloudflare завершился"));
  reason.clear();
  try {
    network::Tunnel tunnel(cloudflared.parent_path() / "нет-такого-cloudflared", 4321, nullptr);
  } catch (const Error& failure) {
    reason = failure.what();
  }
  CHECK(contains(reason, "Не удалось запустить"));
}

// Долго живущий процесс (cloudflared) не должен удерживать каналы процессов, запущенных одновременно с ним:
// иначе FFmpeg давно завершился, а программа всё ждёт конца его вывода.
TEST(long_running_process_does_not_hold_pipes_of_other_processes) {
  const fs::path cloudflared = helper("fake-cloudflared");
  Fixture fixture;
  const media::Tools tools = fixture.layout.tools();
  std::atomic<bool> done{false};
  std::atomic<int> finished{0}, exited{0};
  std::vector<std::thread> runners;
  for (int thread = 0; thread < 3; thread++)
    runners.emplace_back([&] {
      while (!done) {
        const auto result = platform::run(tools.ffprobe, {"-version"}, nullptr);
        if (result.exit_code == 0 && !result.out.empty()) finished++;
      }
      exited++;
    });
  std::vector<std::unique_ptr<network::Tunnel>> tunnels;
  for (int i = 0; i < 6; i++) tunnels.push_back(std::make_unique<network::Tunnel>(cloudflared, 4000 + i, nullptr));
  // Туннели открыты, а каждый поток коротких процессов должен довести свой запуск до конца.
  done = true;
  for (int i = 0; i < 400 && exited < 3; i++) std::this_thread::sleep_for(std::chrono::milliseconds(25));
  const bool stuck = exited < 3;
  tunnels.clear();  // при ошибке это освобождает зависшие запуски, и тест завершается с понятной причиной
  for (std::thread& runner : runners) runner.join();
  if (stuck) throw Failure("запуск FFprobe не завершился, пока открыт туннель: его канал достался другому процессу");
  CHECK(finished > 0);
}

TEST(track_is_cut_at_pauses_and_joined_on_sample_boundaries) {
  // Разрезы выбираются в паузах рядом с ровными границами; длинная пауза предпочтительнее близкой короткой.
  const std::vector<double> cuts =
      media::choose_cuts({{430.75, 1.5}, {520, 0.3}, {866.0, 0.3}, {881.0, 3.0}, {1000, 3}}, 1300);
  CHECK_EQ(cuts.size(), 4u);
  CHECK_EQ(cuts[0], 0.0);
  CHECK_EQ(cuts[1], 430.75);
  CHECK_EQ(cuts[2], 881.0);
  CHECK_EQ(cuts[3], 1300.0);
  // Без пауз — ровные части, округлённые до миллисекунды.
  const std::vector<double> even = media::choose_cuts({}, 1000);
  CHECK_EQ(even.size(), 3u);
  CHECK_EQ(even[1], 500.0);
  CHECK_EQ(media::choose_cuts({}, 1201)[1], 400.333);

  Fixture fixture;
  const media::Tools tools = fixture.layout.tools();
  const fs::path source = fixture.root / "исходник.mkv";
  // Звук начинается на 0,5 с позже видео, в середине пауза.
  fixture.ffmpeg({"-f", "lavfi", "-i", "color=s=64x64:r=5:d=20", "-f", "lavfi", "-i", "sine=f=330:d=19.5", "-af",
                  "volume=0:enable='between(t,9,10.5)',adelay=500:all=1", "-metadata:s:a:0", "language=eng", "-c:a", "aac",
                  "-c:v", "libx264", "-preset", "ultrafast", to_utf8(source)});
  const Json info = media::probe(tools, source, nullptr);
  const Json* audio = nullptr;
  for (const Json& stream : info["streams"])
    if (media::is_audio(stream)) audio = &stream;
  CHECK(audio);
  const fs::path prepared = fixture.root / "prepared.mp4";
  media::prepare(tools, source, *audio, info, prepared, nullptr);
  const Json prepared_info = media::probe(tools, prepared, nullptr);
  CHECK(std::abs(media::duration_seconds(prepared_info) - media::duration_seconds(info)) < 0.3);
  int video_tracks = 0;
  for (const Json& stream : prepared_info["streams"]) {
    if (media::is_audio(stream)) {
      CHECK_EQ(stream.value("sample_rate", std::string()), "24000");
      CHECK_EQ(stream.value("channels", 0), 1);
    } else {
      video_tracks++;
    }
  }
  CHECK_EQ(video_tracks, 1);

  const std::vector<media::Pause> pauses = media::find_pauses(tools, prepared, nullptr);
  bool found = false;
  for (const media::Pause& pause : pauses) found = found || (std::abs(pause.middle - 10.25) < 0.3 && pause.duration > 1);
  CHECK(found);

  std::vector<media::Part> parts{{0, 10.25, fixture.root / "p1.mp4"}, {10.25, 20, fixture.root / "p2.mp4"}};
  for (const media::Part& part : parts) {
    media::cut_piece(tools, prepared, part.start, part.end - part.start, part.audio, nullptr);
    media::check_dub(tools, part.audio, part.end - part.start, nullptr);
  }
  const fs::path joined = fixture.root / "joined.audio";
  media::join_parts(tools, parts, joined, nullptr);
  media::check_dub(tools, joined, 20, nullptr);
  const Json joined_info = media::probe(tools, joined, nullptr);
  // FLAC 48 кГц: длина равна сумме отрезков с точностью до отсчёта.
  CHECK_EQ(joined_info["streams"][0].value("sample_rate", std::string()), "48000");
  CHECK(std::abs(media::duration_seconds(joined_info) - 20) < 0.001);
}

TEST(foreign_video_is_translated_with_live_voice_and_reused_from_cache) {
  Stage stage;
  stage.foreign("курс/урок.mp4");
  const std::string lesson = to_utf8(fs::path(from_utf8("курс")) / from_utf8("урок.mp4"));  // с разделителем этой ОС
  stage.video(stage.source_root / from_utf8("уже-русский.mp4"));
  const auto first = stage.run(Voice::live);
  CHECK_EQ(first->recorder->status_of(lesson), "done");
  CHECK_EQ(first->recorder->status_of("уже-русский.mp4"), "done");
  CHECK_EQ(first->recorder->summary.done, 2);

  // Одна служебная сессия и два запроса перевода одной и той же ссылки; доступ аккаунта только в переводе.
  {
    std::lock_guard lock(stage.service.mutex);
    CHECK_EQ(stage.service.calls.size(), 3u);
    CHECK(stage.service.calls[0].session);
    CHECK(stage.service.calls[0].authorization.empty());
  }
  const auto calls = stage.service.translations();
  CHECK_EQ(calls.size(), 2u);
  for (const auto& call : calls) {
    CHECK_EQ(call.authorization, "OAuth token-1");
    CHECK(call.asked.lively);
    CHECK(call.asked.url.rfind("https://p", 0) == 0 && contains(call.asked.url, ".trycloudflare.com/"));
    CHECK(std::abs(call.asked.duration - 12) < 0.5);
  }
  CHECK_EQ(calls[0].asked.url, calls[1].asked.url);
  CHECK(calls[1].at - calls[0].at >= 10000);  // следующий опрос не раньше чем через 10 с

  // Готовый файл: видео, русская дорожка вместо иностранной, квитанция с подтверждённым Live Voice.
  const fs::path output = stage.root / "out" / from_utf8("курс") / from_utf8("урок.mp4");
  const Json info = stage.probe(output);
  int audio = 0;
  for (const Json& stream : info["streams"])
    if (media::is_audio(stream)) {
      audio++;
      CHECK_EQ(language_of(stream), "rus");
    }
  CHECK_EQ(audio, 1);
  CHECK_EQ(first->recorder->items.size(), 2u);
  for (const auto& item : first->recorder->items)
    if (item.file == lesson) CHECK_EQ(item.confirmed_live_tracks, 1);

  // Кэш: озвучка и запись о подтверждении; рабочая папка и временные ссылки не остаются.
  const fs::path cache = stage.layout.state() / "cache" / "live";
  int cached = 0, records = 0;
  for (const auto& entry : fs::directory_iterator(cache)) {
    if (entry.path().extension() == ".audio") cached++;
    if (entry.path().extension() == ".json") {
      records++;
      const Json record = *try_read_json(entry.path());
      CHECK(record["liveConfirmed"].get<bool>());
      CHECK_EQ(record["voice"].get<std::string>(), "live");
      CHECK_EQ(record["sdk"].get<std::string>(), "3.2.5");
      CHECK_EQ(record["audio"].get<std::string>(),
               platform::sha256_file(fs::path(entry.path()).replace_extension(), nullptr));
      CHECK(!contains(record.dump(), "token-1"));
      CHECK(!contains(record.dump(), "trycloudflare"));
    }
  }
  CHECK_EQ(cached, 1);
  CHECK_EQ(records, 1);
  CHECK(fs::is_empty(stage.layout.state() / "work"));
  const Json report = *try_read_json(first->recorder->summary.report);
  CHECK_EQ(report["traffic"]["controlCalls"].get<int>(), 3);
  CHECK(report["servedBytes"].get<uint64_t>() > 1000);
  CHECK(report["traffic"]["downloaded"].get<uint64_t>() > 1000);
  CHECK(!contains(report.dump(), "token-1"));

  // Повторный запуск: готовый файл проверен, сервис не тревожится.
  const auto second = stage.run(Voice::live);
  CHECK_EQ(second->recorder->status_of(lesson), "verified");
  CHECK_EQ(stage.service.translations().size(), 2u);

  // Результат удалён пользователем: видео собирается из проверенной озвучки без нового перевода.
  fs::remove(output);
  const auto third = stage.run(Voice::live);
  CHECK_EQ(third->recorder->status_of(lesson), "done");
  CHECK(third->noted("из кэша"));
  CHECK_EQ(stage.service.translations().size(), 2u);

  // Подменённая озвучка в кэше не принимается: дорожка переводится заново.
  fs::remove(output);
  for (const auto& entry : fs::directory_iterator(cache))
    if (entry.path().extension() == ".audio") {
      std::ofstream damage(entry.path(), std::ios::binary | std::ios::app);
      damage << "x";
    }
  const auto fourth = stage.run(Voice::live);
  CHECK_EQ(fourth->recorder->status_of(lesson), "done");
  CHECK_EQ(stage.service.translations().size(), 4u);
}

TEST(standard_voice_works_without_account_and_live_must_be_confirmed) {
  Stage stage;
  stage.foreign("clip.mkv", 8, "fra");
  const auto standard = stage.run(Voice::standard, false);
  CHECK_EQ(standard->recorder->status_of("clip.mkv"), "done");
  for (const auto& call : stage.service.translations()) {
    CHECK(call.authorization.empty());
    CHECK(!call.asked.lively);
  }
  CHECK(fs::exists(stage.layout.state() / "cache" / "standard"));

  // Live Voice без аккаунта не начинается, а с аккаунтом требует подтверждения сервиса в готовой дорожке.
  fs::remove(stage.root / "out" / "clip.mkv");
  const size_t before = stage.service.translations().size();
  const auto anonymous = stage.run(Voice::live, false);
  CHECK(contains(anonymous->recorder->status_of("clip.mkv"), "выберите аккаунт"));
  CHECK_EQ(stage.service.translations().size(), before);
  stage.service.answer = [](const Asked& asked, int, const std::string&) { return Answer::finished(loopback(asked.url), false); };
  const auto unconfirmed = stage.run(Voice::live);
  CHECK(contains(unconfirmed->recorder->status_of("clip.mkv"), "не подтвердил Live Voice"));
  CHECK(!fs::exists(stage.root / "out" / "clip.mkv"));
  CHECK(!fs::exists(stage.layout.state() / "cache" / "live") || fs::is_empty(stage.layout.state() / "cache" / "live"));

  // Обычная озвучка из кэша не выдаётся за Live Voice и наоборот, а для своего режима берётся без запросов.
  const size_t asked = stage.service.translations().size();
  const auto again = stage.run(Voice::standard, false);
  CHECK_EQ(again->recorder->status_of("clip.mkv"), "done");
  CHECK_EQ(stage.service.translations().size(), asked);
}

TEST(audio_cache_can_be_switched_off) {
  Stage stage;
  stage.foreign("a.mp4", 6);
  const auto first = stage.run(Voice::standard, false, 2, false);
  CHECK_EQ(first->recorder->status_of("a.mp4"), "done");
  CHECK(!fs::exists(stage.layout.state() / "cache"));
  CHECK(fs::is_empty(stage.layout.state() / "work"));
  // Готовый результат подтверждается квитанцией и без кэша.
  const auto second = stage.run(Voice::standard, false, 2, false);
  CHECK_EQ(second->recorder->status_of("a.mp4"), "verified");
  // Без кэша новая сборка заново получает озвучку.
  fs::remove(stage.root / "out" / "a.mp4");
  const size_t before = stage.service.translations().size();
  const auto third = stage.run(Voice::standard, false, 2, false);
  CHECK_EQ(third->recorder->status_of("a.mp4"), "done");
  CHECK(stage.service.translations().size() > before);
}

TEST(login_request_waits_for_the_user_and_continues_the_same_part) {
  Stage stage;
  stage.foreign("lesson.mp4", 6);
  stage.service.answer = [](const Asked& asked, int poll, const std::string& authorization) {
    if (authorization != "OAuth token-2") {
      Answer denied;
      denied.status = 7;
      return denied;
    }
    return poll < 4 ? Answer::waiting() : Answer::finished(loopback(asked.url), true);
  };
  struct Watcher : Recorder {
    std::atomic<int> asked{0};
    std::function<void()> on_login;
    void login_required(const std::string&) override {
      asked++;
      on_login();
    }
  } watcher;
  provider::Dubbing dubbing(stage.options(), stage.service);
  BatchRequest request;
  request.input = stage.source_root;
  request.output = stage.root / "out";
  request.account = "1";
  Batch batch(stage.layout, request, watcher, nullptr, &dubbing, &stage.accounts);
  std::thread user;
  watcher.on_login = [&] {
    // Пользователь входит в том же окне чуть позже.
    user = std::thread([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(150));
      stage.accounts.login("token-2");
      batch.account_updated();
    });
  };
  batch.start();
  batch.wait();
  if (user.joinable()) user.join();
  CHECK_EQ(watcher.status_of("lesson.mp4"), "done");
  CHECK_EQ(watcher.asked.load(), 1);
  bool waited = false;
  for (const BatchState state : watcher.states) waited = waited || state == BatchState::waiting_login;
  CHECK(waited);
  // Часть не публиковалась заново: все запросы — про одну ссылку, после входа с новым доступом.
  CHECK_EQ(stage.service.urls().size(), 1u);
  const auto calls = stage.service.translations();
  CHECK_EQ(calls.front().authorization, "OAuth token-1");
  CHECK_EQ(calls.back().authorization, "OAuth token-2");
}

TEST(rate_limit_pauses_requests_and_the_pause_is_saved) {
  Stage stage;
  stage.foreign("a.mp4", 6);
  stage.foreign("b.mp4", 6);
  std::atomic<int> total{0};
  stage.service.answer = [&](const Asked& asked, int poll, const std::string&) {
    if (++total == 1) {
      Answer limited;
      limited.http = 429;
      limited.retry_after = "40";
      return limited;
    }
    return poll < 2 ? Answer::waiting() : Answer::finished(loopback(asked.url), false);
  };
  const auto run = stage.run(Voice::standard, false);
  CHECK_EQ(run->recorder->summary.done, 2);
  CHECK(run->noted("Яндекс ограничил частоту. Очередь ждёт 40 с."));
  const auto calls = stage.service.translations();
  // После ограничения ни один запрос, от любого файла, не ушёл раньше срока.
  for (size_t i = 1; i < calls.size(); i++) CHECK(calls[i].at - calls[0].at >= 40000);
  // Между запросами всех работников выдержан общий интервал.
  for (size_t i = 2; i < calls.size(); i++) CHECK(calls[i].at - calls[i - 1].at >= 1400);
  const Json saved = *try_read_json(stage.layout.state() / "yandex-retry.json");
  CHECK(saved["until"].get<int64_t>() >= calls[0].at + 40000);
}

TEST(vot_requests_to_try_later_are_retried_only_once) {
  for (const bool succeeds : {true, false}) {
    Stage stage;
    stage.foreign("clip.mp4", 6);
    const auto sleep = stage.clock.sleep;
    int retry_waits = 0;
    stage.clock.sleep = [&](int64_t ms, CancelToken* cancel) {
      if (ms == 30000) retry_waits++;
      sleep(ms, cancel);
    };
    stage.service.answer = [&](const Asked& asked, int, const std::string&) {
      if (succeeds && stage.service.urls().size() == 2) return Answer::finished(loopback(asked.url), false);
      return Answer::failed(succeeds ? "Сервис перегружен, попробуйте позже" : "Please TRY AGAIN LATER");
    };

    const auto run = stage.run(Voice::standard, false, 1);
    CHECK_EQ(run->recorder->status_of("clip.mp4"), succeeds ? "done" : "error: Яндекс не смог перевести видео.");
    CHECK(run->noted("Сервис попросил повторить запрос. Следующая попытка через 30 с."));
    CHECK_EQ(retry_waits, 1);
    const auto calls = stage.service.translations();
    CHECK_EQ(calls.size(), 2u);
    CHECK(calls[0].asked.url != calls[1].asked.url);
    CHECK(calls[1].at - calls[0].at >= 30000);
  }
}

TEST(rate_limit_prefers_retry_after_and_preserves_or_defaults_the_delay) {
  constexpr int64_t initial_time = 1800000000000LL;  // 15 января 2027 г., 08:00 UTC.
  constexpr int64_t far_future_delay = 40000000000000LL;
  const struct {
    int http;
    const char* retry_after;
    const char* message;
    int64_t delay_ms;
  } scenarios[] = {
      {200, "45", "Too many requests, try again in 9 minutes", 45000},
      {200, "0", "Too many requests, try again in 9 minutes", 0},
      {200, "Fri, 15 Jan 2027 08:00:42 GMT junk", "Too many requests, try again in 9 minutes", 540000},
      {429, "Fri, 15 Jan 2027 08:00:42 GMT", "", 42000},
      {429, "Friday, 15-Jan-27 08:00:42 GMT", "", 42000},
      {429, "Wednesday, 15-Jan-70 08:00:42 GMT", "", 1356998442000LL},
      {429, "Thursday, 15-Dec-77 08:00:42 GMT", "", 0},
      {429, "Fri Jan 15 08:00:42 2027", "", 42000},
      {429, "Fri, 15 Jan 2027 08:00:42 GMT junk", "", 300000},
      {429, "Thu, 15 Jan 2027 08:00:42 GMT", "", 300000},
      {429, "Tue, 30 Feb 2027 08:00:42 GMT", "", 300000},
      {429, "100000000", "", 100000000000LL},
      {429, "", "", 300000},
      {429, "2147483648", "", 2147483648000LL},
      {429, "40000000000", "", far_future_delay},
      {429, "9223372036854776", "", 300000},
      {200, "", "Too many requests, try again in 48 HOURS", 172800000},
      {200, "", "Too many requests, try again in 0.125 minutes", 7500},
      {200, "", "Too many requests", 300000},
      {200, "", "Too many requests, try again in 999999999999999999999 days", 300000},
      {200, "", "Too many requests, try again in 9223372036854775.807 seconds", 300000},
  };
  for (const auto& scenario : scenarios) {
    Stage stage;
    stage.foreign("clip.mp4", 6);
    std::atomic<int64_t> now{initial_time};
    stage.clock = {[&] { return now.load(); }, [&](int64_t ms, CancelToken* cancel) {
                     if (cancel) cancel->check();
                     // Первый отрезок дальней паузы прошёл уже после скачка часов.
                     if (scenario.delay_ms == far_future_delay && now == initial_time && ms == 60000)
                       now = initial_time + far_future_delay + 1000;
                     else
                       now += ms;
                   }};
    stage.service.now = stage.clock.now_ms;
    stage.service.answer = [&](const Asked&, int poll, const std::string&) {
      if (poll != 1) return Answer::failed("");
      Answer limited = Answer::failed(scenario.message);
      limited.http = scenario.http;
      limited.retry_after = scenario.retry_after;
      return limited;
    };

    const auto run = stage.run(Voice::standard, false, 1);
    CHECK_EQ(run->recorder->status_of("clip.mp4"), "error: Яндекс не смог перевести видео.");
    const auto calls = stage.service.translations();
    CHECK_EQ(calls.size(), 2u);
    const auto saved = try_read_json(stage.layout.state() / "yandex-retry.json");
    CHECK(saved.has_value());
    const int64_t until = saved->at("until").get<int64_t>();
    CHECK_EQ(until, calls[0].at + scenario.delay_ms + 1000);
    CHECK_EQ(calls[1].at, std::max(until, calls[0].at + 1500));
    if (scenario.delay_ms == far_future_delay) CHECK(run->noted("Пауза Яндекса до "));
  }
}

TEST(lost_tunnel_route_is_published_again) {
  Stage stage;
  stage.foreign("a.mp4", 6);
  std::atomic<int> total{0};
  stage.service.answer = [&](const Asked& asked, int poll, const std::string&) {
    if (++total == 1) std::ofstream(signal_file("stop")) << "1";  // «туннель» закрывается во время обработки
    return poll < 2 ? Answer::waiting() : Answer::finished(loopback(asked.url), false);
  };
  const auto run = stage.run(Voice::standard, false);
  CHECK_EQ(run->recorder->status_of("a.mp4"), "done");
  CHECK(run->noted("публикуется заново"));
  const auto urls = stage.service.urls();
  CHECK_EQ(urls.size(), 2u);
  // Новая ссылка — на новом временном адресе.
  CHECK(urls.begin()->substr(0, urls.begin()->find(".try")) != urls.rbegin()->substr(0, urls.rbegin()->find(".try")));

  // Cloudflare не поднимается совсем: понятная ошибка файла, без зависания.
  Stage offline;
  offline.foreign("b.mp4", 6);
  std::ofstream(signal_file("fail")) << "1";
  const auto failed = offline.run(Voice::standard, false);
  std::error_code ignored;
  fs::remove(signal_file("fail"), ignored);
  CHECK(contains(failed->recorder->status_of("b.mp4"), "Cloudflare"));
  CHECK(offline.service.translations().empty());
}

TEST(long_track_is_translated_in_parts_and_unfinished_parts_resume) {
  Stage stage;
  // 21 минута 40 секунд, две дорожки: иностранная с паузами у границ частей и русская.
  const fs::path source = stage.source_root / "long.mkv";
  fs::create_directories(stage.source_root);
  stage.ffmpeg({"-f", "lavfi", "-i", "color=s=64x64:r=2:d=1300", "-f", "lavfi", "-i", "sine=f=330:r=22050:d=1300", "-f", "lavfi",
                "-i", "sine=f=550:r=22050:d=1300", "-filter_complex",
                "[1:a]volume=0:enable='between(t,430,431.5)+between(t,880,882)'[a]", "-map", "0:v", "-map", "[a]", "-map", "2:a",
                "-metadata:s:a:0", "language=eng", "-metadata:s:a:1", "language=rus", "-c:a", "aac", "-b:a", "16k", "-c:v",
                "libx264", "-preset", "ultrafast", to_utf8(source)});
  std::atomic<int> second_part_refusals{0};
  std::mutex mutex;
  std::vector<double> durations;
  stage.service.answer = [&](const Asked& asked, int poll, const std::string&) {
    if (poll == 1) {
      std::lock_guard lock(mutex);
      durations.push_back(asked.duration);
    }
    // Вторая часть (около 450 с) в первом запуске не переводится.
    if (std::abs(asked.duration - 450.25) < 1 && second_part_refusals.load() < 100) {
      second_part_refusals++;
      return Answer::failed("Не удалось перевести часть");
    }
    return poll < 2 ? Answer::waiting() : Answer::finished(loopback(asked.url), true);
  };
  const auto first = stage.run(Voice::live);
  CHECK_EQ(first->recorder->status_of("long.mkv"), "error: Яндекс не смог перевести видео.");
  CHECK(!fs::exists(stage.root / "out" / "long.mkv"));
  {
    std::lock_guard lock(mutex);
    std::sort(durations.begin(), durations.end());
    CHECK_EQ(durations.size(), 3u);
    CHECK(std::abs(durations[0] - 419) < 0.3);      // 881 … 1300
    CHECK(std::abs(durations[1] - 430.75) < 0.3);   // 0 … 430,75
    CHECK(std::abs(durations[2] - 450.25) < 0.3);   // 430,75 … 881
  }
  // Две переведённые части остались с подтверждением и ждут продолжения.
  const fs::path cache = stage.layout.state() / "cache" / "live";
  int parts = 0;
  for (const auto& entry : fs::directory_iterator(cache))
    if (entry.path().extension() == ".audio") parts++;
  if (parts != 2)
    throw Failure("после первого запуска в кэше частей: " + std::to_string(parts) + ", ожидалось 2. Ход запуска:" +
                  first->all_notes());

  second_part_refusals = 100;
  const size_t before = stage.service.urls().size();
  const auto second = stage.run(Voice::live);
  CHECK_EQ(second->recorder->status_of("long.mkv"), "done");
  CHECK_EQ(stage.service.urls().size(), before + 1);  // отправлена только незавершённая часть
  CHECK(second->noted("Склейка частей"));

  // В кэше одна целая дорожка, части убраны; результат: русская озвучка на месте иностранной, русская дорожка цела.
  int whole = 0;
  for (const auto& entry : fs::directory_iterator(cache)) {
    if (entry.path().extension() == ".audio") whole++;
    if (entry.path().extension() == ".json") {
      const Json record = *try_read_json(entry.path());
      CHECK_EQ(record["start"].get<double>(), 0.0);
      CHECK(std::abs(record["end"].get<double>() - 1300) < 0.2);
      CHECK(record["liveConfirmed"].get<bool>());
    }
  }
  CHECK_EQ(whole, 1);
  const Json info = stage.probe(stage.root / "out" / "long.mkv");
  const Json original = stage.probe(source);
  std::vector<const Json*> audio, original_audio;
  for (const Json& stream : info["streams"])
    if (media::is_audio(stream)) audio.push_back(&stream);
  for (const Json& stream : original["streams"])
    if (media::is_audio(stream)) original_audio.push_back(&stream);
  CHECK_EQ(audio.size(), 2u);
  CHECK_EQ(language_of(*audio[0]), "rus");
  CHECK_EQ(language_of(*audio[1]), "rus");
  CHECK(std::abs(media::duration_seconds(info) - 1300) < 0.5);
  for (const auto& item : second->recorder->items) CHECK_EQ(item.confirmed_live_tracks, 1);
}
