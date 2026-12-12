// Проверки этапа 3: протокол VOT и движок перевода сверяются с записями работы @vot.js/core 3.2.5
// (tests/fixtures/vot — записи обменов с живым сервисом; токены в них скрыты).
#include <cstdlib>
#include <deque>

#include "../src/provider/engine_host.hpp"
#include "../src/provider/limiter.hpp"
#include "../src/provider/protocol.hpp"
#include "harness.hpp"

using namespace vot;
using namespace vot::testing;
using provider::Step;

namespace {

std::string base64_decode(const std::string& text) {
  std::string out;
  unsigned buffer = 0;
  int bits = 0;
  for (const char c : text) {
    int value;
    if (c >= 'A' && c <= 'Z') value = c - 'A';
    else if (c >= 'a' && c <= 'z') value = c - 'a' + 26;
    else if (c >= '0' && c <= '9') value = c - '0' + 52;
    else if (c == '+') value = 62;
    else if (c == '/') value = 63;
    else continue;
    buffer = buffer << 6 | unsigned(value);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out += char(buffer >> bits & 0xff);
    }
  }
  return out;
}

Json fixture(const char* name) {
  std::vector<fs::path> places;
  if (const char* custom = std::getenv("VOT_FIXTURES")) places.emplace_back(from_utf8(custom));
  // От каталога программы вверх: записи находятся и из каталога сборки, и из dist\\tests.
  fs::path up = platform::executable_dir();
  for (int depth = 0; depth < 5 && up.has_relative_path(); depth++, up = up.parent_path()) places.push_back(up / "tests" / "fixtures");
  places.emplace_back(from_utf8(VOT_FIXTURES));
  for (const fs::path& place : places)
    if (const auto value = try_read_json(place / "vot" / (std::string(name) + ".json"))) return *value;
  throw Skipped("нет записей сервиса в tests/fixtures/vot");
}

std::string header(const Json& step, const char* name) { return step["requestHeaders"].value(name, std::string()); }
std::string header(const provider::Headers& headers, const char* name) {
  for (const auto& [key, value] : headers)
    if (key == name) return value;
  return {};
}

// Идентификатор сессии из записанного запроса: поле 1 сообщения YandexSessionRequest.
std::string recorded_uuid(const Json& session_step) {
  const std::string body = base64_decode(session_step["requestBody"].get<std::string>());
  return body.substr(2, size_t(static_cast<unsigned char>(body[1])));
}

TEST(protocol_requests_match_the_sdk_byte_for_byte) {
  for (const char* name : {"live", "standard", "live-denied"}) {
    const Json record = fixture(name);
    const Json& inputs = record["inputs"];
    const Json& first = record["steps"][0];
    const std::string uuid = recorded_uuid(first);
    CHECK_EQ(uuid.size(), 32u);
    const std::string session_body = provider::encode_session_request(uuid, "video-translation");
    CHECK(session_body == base64_decode(first["requestBody"].get<std::string>()));
    CHECK_EQ(header(provider::session_headers(session_body), "Vtrans-Signature"), header(first, "Vtrans-Signature"));
    std::string secret;
    int expires = 0;
    CHECK(provider::decode_session_response(base64_decode(first["responseBody"].get<std::string>()), secret, expires));
    CHECK_EQ(secret, first["decoded"]["secretKey"].get<std::string>());
    CHECK_EQ(expires, 3600);
    const std::string body = provider::encode_translation_request(inputs["url"].get<std::string>(), inputs["duration"].get<double>(),
                                                                  inputs["requestLang"].get<std::string>(), "ru",
                                                                  inputs["useLivelyVoice"].get<bool>());
    for (size_t i = 1; i < record["steps"].size(); i++) {
      const Json& step = record["steps"][i];
      CHECK(body == base64_decode(step["requestBody"].get<std::string>()));
      const provider::Headers headers = provider::translation_headers(uuid, secret, body);
      for (const char* key : {"Vtrans-Signature", "Sec-Vtrans-Sk", "Sec-Vtrans-Token", "User-Agent", "Accept", "Content-Type"})
        CHECK_EQ(header(headers, key), header(step, key));
      provider::TranslationResponse response;
      CHECK(provider::decode_translation_response(base64_decode(step["responseBody"].get<std::string>()), response));
      const Json& decoded = step["decoded"];
      CHECK_EQ(response.status, decoded["status"].get<int>());
      CHECK_EQ(response.is_lively_voice, decoded["isLivelyVoice"].get<bool>());
      CHECK_EQ(response.translation_id, decoded["translationId"].get<std::string>());
      CHECK_EQ(response.remaining_time, decoded.value("remainingTime", 0));
      CHECK_EQ(response.url, decoded.value("url", std::string()));
    }
  }
}

// Программа со стороны движка: отвечает заранее заданными ответами и запоминает запросы.
struct ReplayHost : provider::Host {
  struct Reply {
    int status = 200;
    std::string body, retry_after;
    bool network_error = false;
  };
  std::deque<Reply> replies;
  std::vector<std::string> urls, bodies;
  std::vector<network::Fields> headers;
  std::vector<bool> with_account;
  std::string random;
  int64_t time = 1800000000;

  network::Response post(const std::string& url, const network::Fields& request_headers, const std::string& body,
                         bool account) override {
    urls.push_back(url);
    bodies.push_back(body);
    headers.push_back(request_headers);
    with_account.push_back(account);
    if (replies.empty()) throw Failure("движок сделал лишний запрос " + url);
    const Reply reply = replies.front();
    replies.pop_front();
    if (reply.network_error) throw network::NetworkError("Сеть недоступна: проверка");
    network::Response response;
    response.status = reply.status;
    response.body = reply.body;
    response.retry_after = reply.retry_after;
    return response;
  }
  int64_t now() override { return time; }
  std::string random_bytes(size_t count) override { return random.empty() ? std::string(count, '\x5a') : random.substr(0, count); }
};

std::unique_ptr<provider::Engine> load_engine(provider::Host& host) {
  return provider::Engine::load(platform::executable_dir() / platform::library_name("vot-engine"), host);
}

std::string bytes_from_hex(const std::string& hex) {
  std::string out;
  for (size_t i = 0; i + 1 < hex.size(); i += 2) out += char(std::stoi(hex.substr(i, 2), nullptr, 16));
  return out;
}

TEST(engine_module_replays_recorded_service_answers_like_the_sdk) {
  const struct {
    const char* name;
    std::vector<Step::Kind> kinds;
  } scenarios[] = {{"live", {Step::Kind::waiting, Step::Kind::waiting, Step::Kind::finished}},
                   {"standard", {Step::Kind::waiting, Step::Kind::finished}},
                   {"live-denied", {Step::Kind::login_required}}};
  for (const auto& scenario : scenarios) {
    const Json record = fixture(scenario.name);
    const Json& inputs = record["inputs"];
    const bool live = inputs["useLivelyVoice"].get<bool>();
    ReplayHost host;
    host.random = bytes_from_hex(recorded_uuid(record["steps"][0]));  // тот же идентификатор сессии, что в записи
    for (const Json& step : record["steps"]) host.replies.push_back({step["status"].get<int>(), base64_decode(step["responseBody"].get<std::string>()), "", false});
    const auto engine = load_engine(host);
    CHECK_EQ(engine->info().sdk_version, "3.2.5");
    Step last;
    for (const Step::Kind expected : scenario.kinds) {
      last = engine->translate(inputs["url"].get<std::string>(), inputs["duration"].get<double>(),
                               inputs["requestLang"].get<std::string>(), live);
      CHECK(last.kind == expected);
    }
    CHECK(host.replies.empty());
    // Движок отправил ровно те запросы, что и SDK: адреса, тела и заголовки совпадают с записью.
    CHECK_EQ(host.bodies.size(), record["steps"].size());
    for (size_t i = 0; i < host.bodies.size(); i++) {
      const Json& step = record["steps"][i];
      CHECK_EQ(host.urls[i], "https://" + step["host"].get<std::string>() + step["path"].get<std::string>());
      CHECK(host.bodies[i] == base64_decode(step["requestBody"].get<std::string>()));
      for (const auto& [key, value] : step["requestHeaders"].items()) {
        if (key == "Authorization") continue;  // доступ аккаунта добавляет программа, движок его не видит
        CHECK_EQ(header(host.headers[i], key.c_str()), value.get<std::string>());
      }
      CHECK_EQ(host.headers[i].size(), step["requestHeaders"].size() - (step["requestHeaders"].contains("Authorization") ? 1 : 0));
      CHECK_EQ(bool(host.with_account[i]), step["requestHeaders"].contains("Authorization"));
    }
    if (last.kind == Step::Kind::finished) {
      CHECK_EQ(last.live_confirmed, live);
      CHECK(last.audio_url.rfind("https://vtrans.s3-private.mds.yandex.net/", 0) == 0);
      CHECK(!last.translation_id.empty());
    }
  }
}

TEST(engine_module_classifies_failures_and_keeps_one_session) {
  const Json record = fixture("standard");
  const std::string session_reply = base64_decode(record["steps"][0]["responseBody"].get<std::string>());
  const std::string waiting = base64_decode(record["steps"][1]["responseBody"].get<std::string>());
  const std::string finished = base64_decode(record["steps"][2]["responseBody"].get<std::string>());
  ReplayHost host;
  const auto engine = load_engine(host);
  const auto step = [&](bool live = false) { return engine->translate("https://x.example/a.mp4", 80, "en", live); };
  const auto sessions = [&] { return std::count(host.urls.begin(), host.urls.end(), "https://api.browser.yandex.ru/session/create"); };

  host.replies = {{200, session_reply, "", false}, {200, waiting, "", false}, {200, waiting, "", false}};
  CHECK(step().kind == Step::Kind::waiting);
  CHECK_EQ(step().remaining_seconds, 33);
  CHECK_EQ(sessions(), 1);  // сессия используется повторно
  // Ограничение частоты: срок из Retry-After.
  host.replies = {{429, "", "45", false}};
  const Step limited = step();
  CHECK(limited.kind == Step::Kind::rate_limited);
  CHECK_EQ(limited.retry_delay_ms, 45000);
  // Сбой сети и ошибка сервера временные.
  host.replies = {{200, "", "", true}};
  CHECK(step().kind == Step::Kind::transient);
  host.replies = {{502, "bad gateway", "", false}};
  CHECK(step().kind == Step::Kind::transient);
  CHECK_EQ(sessions(), 1);
  // Обычная готовая дорожка в режиме Live Voice не принимается за живую.
  host.replies = {{200, finished, "", false}};
  CHECK(step(true).kind == Step::Kind::live_not_confirmed);
  // HTTP 401 в режиме Live Voice — требование входа, а отказ клиенту заставляет создать сессию заново.
  host.replies = {{401, "", "", false}};
  CHECK(step(true).kind == Step::Kind::login_required);
  host.replies = {{403, "", "", false}, {200, session_reply, "", false}, {200, finished, "", false}};
  CHECK(step().kind == Step::Kind::transient);
  CHECK(step().kind == Step::Kind::finished);
  CHECK_EQ(sessions(), 2);
  // Сессия заменяется заранее, по собственному сроку (3600 с), без участия пользователя.
  host.time += 3600 - 30;
  host.replies = {{200, session_reply, "", false}, {200, finished, "", false}};
  CHECK(step().kind == Step::Kind::finished);
  CHECK_EQ(sessions(), 3);
  // Неудачное создание сессии не оставляет движок с негодной сессией.
  host.time += 4000;
  host.replies = {{500, "", "", false}};
  CHECK(step().kind == Step::Kind::transient);
  host.replies = {{200, session_reply, "", false}, {200, waiting, "", false}};
  CHECK(step().kind == Step::Kind::waiting);
  // Исключение программы (остановка партии) проходит через границу модуля.
  struct Stopping : ReplayHost {
    network::Response post(const std::string&, const network::Fields&, const std::string&, bool) override { throw Cancelled(); }
  } stopping;
  const auto other = load_engine(stopping);
  bool cancelled = false;
  try {
    other->translate("https://x.example/a.mp4", 80, "en", false);
  } catch (const Cancelled&) {
    cancelled = true;
  }
  CHECK(cancelled);
}

TEST(missing_engine_module_is_reported) {
  ReplayHost host;
  bool refused = false;
  try {
    provider::Engine::load(platform::executable_dir() / platform::library_name("no-such-engine"), host);
  } catch (const Error& failure) {
    refused = contains(failure.what(), "Не удалось загрузить модуль");
  }
  CHECK(refused);
}

// Общая пауза провайдера и разбор срока повтора.
TEST(shared_pause_respects_the_provider_delay_and_survives_restart) {
  CHECK_EQ(provider::retry_delay_ms("Слишком много запросов.\nПопробуйте снова через 5 минут"), 300000);
  CHECK_EQ(provider::retry_delay_ms("Служебный запрос VOT: HTTP 429 Retry-After: 45"), 45000);
  CHECK_EQ(provider::retry_delay_ms("Too many requests, try again in 1 hour"), 3600000);
  CHECK_EQ(provider::retry_delay_ms("HTTP 429"), 300000);
  CHECK_EQ(provider::retry_delay_ms("Access denied"), 0);

  const fs::path root = fs::temp_directory_path() / from_utf8("vot-п-" + new_uuid().substr(0, 8));
  const fs::path state = root / "state" / "yandex-retry.json";
  int64_t now = 100;
  int64_t slept = 0;
  const provider::RequestGate::Clock clock{[&] { return now; }, [&](int64_t ms, CancelToken*) {
                                             now += ms;
                                             slept += ms;
                                           }};
  {
    provider::RequestGate gate(state, clock);
    gate.wait(nullptr);
    CHECK_EQ(slept, 0);
    gate.wait(nullptr);
    CHECK_EQ(slept, 1500);  // интервал между запросами
    CHECK(gate.block(300000));
    CHECK(!gate.block(1000));  // более длинная пауза не сокращается и не начинается заново
    const int64_t until = gate.blocked_until_ms();
    CHECK_EQ(until, now + 301000);
    gate.wait(nullptr);
    CHECK_EQ(now, until);
  }
  // Перезапуск приложения и смена аккаунта паузу не снимают: срок читается с диска.
  now = 2000000;
  {
    provider::RequestGate gate(state, clock);
    CHECK(gate.block(600000));
  }
  now += 1000;
  {
    provider::RequestGate restarted(state, clock);
    CHECK_EQ(restarted.blocked_until_ms(), 2000000 + 601000);
    const int64_t before = now;
    restarted.wait(nullptr);
    CHECK_EQ(now - before, 600000);
  }
  // Более длинная пауза, записанная на диск, действует после перезапуска.
  write_json_atomic(state, Json{{"until", now + 900000}});
  {
    provider::RequestGate both(state, clock);
    CHECK_EQ(both.blocked_until_ms(), now + 900000);
    // Остановка партии прерывает ожидание паузы.
    CancelToken cancel;
    cancel.cancel();
    bool stopped = false;
    try {
      both.wait(&cancel);
    } catch (const Cancelled&) {
      stopped = true;
    }
    CHECK(stopped);
  }
  // Дальний срок сохраняется с точностью до миллисекунды и после чтения из файла.
  constexpr int64_t far_deadline = 9007199254740993LL;
  {
    provider::RequestGate gate(state, clock);
    gate.block(far_deadline - now - 1000);
  }
  {
    provider::RequestGate restarted(state, clock);
    CHECK_EQ(restarted.blocked_until_ms(), far_deadline);
  }
  platform::remove_tree(root);
}

}  // namespace
