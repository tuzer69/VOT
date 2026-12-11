// Подмена сервиса VOT, аккаунта партии и часов для проверок перевода; временная поставка с исходниками.
// Общая для dubbing_tests.cpp и stage4_tests.cpp. Сервис подменён на уровне транспорта, cloudflared —
// программой fake-cloudflared, сеть не нужна.
#pragma once

#include <chrono>
#include <cstring>
#include <fstream>
#include <set>
#include <thread>

#include "../src/network/relay.hpp"
#include "../src/provider/dubbing.hpp"
#include "support.hpp"

namespace vot::testing {

using jobs::Batch;
using jobs::BatchRequest;
using results::Voice;

// --- Сообщения protobuf, которыми отвечает подмена сервиса ---
inline void put_varint(std::string& out, uint64_t value) {
  while (value >= 0x80) {
    out += char(value | 0x80);
    value >>= 7;
  }
  out += char(value);
}
inline void put_text(std::string& out, int field, const std::string& text) {
  put_varint(out, uint64_t(field) << 3 | 2);
  put_varint(out, text.size());
  out += text;
}
inline void put_number(std::string& out, int field, uint64_t value) {
  put_varint(out, uint64_t(field) << 3);
  put_varint(out, value);
}
struct Asked {
  std::string url, source, target;  // ссылка на часть, язык исходника и язык озвучки
  double duration = 0;
  bool lively = false;
};
inline Asked parse_request(const std::string& body) {
  Asked asked;
  size_t at = 0;
  const auto varint = [&] {
    uint64_t value = 0;
    for (int shift = 0; at < body.size(); shift += 7) {
      const unsigned char byte = static_cast<unsigned char>(body[at++]);
      value |= uint64_t(byte & 0x7f) << shift;
      if (!(byte & 0x80)) break;
    }
    return value;
  };
  while (at < body.size()) {
    const uint64_t key = varint();
    const int field = int(key >> 3), wire = int(key & 7);
    if (wire == 0) {
      const uint64_t value = varint();
      if (field == 18) asked.lively = value != 0;
    } else if (wire == 1) {
      if (field == 6) std::memcpy(&asked.duration, body.data() + at, 8);
      at += 8;
    } else if (wire == 2) {
      const size_t size = size_t(varint());
      if (field == 3) asked.url = body.substr(at, size);
      if (field == 8) asked.source = body.substr(at, size);
      if (field == 14) asked.target = body.substr(at, size);
      at += size;
    } else if (wire == 5) {
      at += 4;
    } else {
      throw Failure("подмена сервиса не разобрала запрос");
    }
  }
  return asked;
}

// Ответ сервиса на запрос перевода.
struct Answer {
  int http = 200;
  std::string retry_after;
  int status = 2;  // 0 отказ, 1 готово, 2 ожидание, 5 часть готова, 7 нужен вход
  int remaining = 0;
  bool lively = false;
  std::string url, message;
  static Answer waiting(int seconds = 12) {
    Answer answer;
    answer.remaining = seconds;
    return answer;
  }
  static Answer finished(const std::string& url, bool lively) {
    Answer answer;
    answer.status = 1;
    answer.url = url;
    answer.lively = lively;
    return answer;
  }
  static Answer failed(const std::string& message) {
    Answer answer;
    answer.status = 0;
    answer.message = message;
    return answer;
  }
};

// Адрес подготовленной части на локальном сервере: подмена cloudflared кладёт порт в имя узла.
inline std::string loopback(const std::string& tunnel_url) {
  const size_t p = tunnel_url.find("://p"), dash = tunnel_url.find('-', p), slash = tunnel_url.find('/', p + 4);
  if (p == std::string::npos || dash == std::string::npos || slash == std::string::npos)
    throw Failure("неожиданный адрес публикации: " + tunnel_url);
  return "http://127.0.0.1:" + tunnel_url.substr(p + 4, dash - p - 4) + tunnel_url.substr(slash);
}

// Подмена сервиса VOT на месте служебного транспорта.
struct FakeVot : network::Transport {
  struct Call {
    bool session = false;
    Asked asked;
    std::string authorization;
    int64_t at = 0;
  };
  std::mutex mutex;
  std::vector<Call> calls;
  std::map<std::string, int> polls;  // сколько раз спрашивали про каждый адрес
  std::function<int64_t()> now;
  int session_seconds = 3600;        // срок служебной сессии, который называет сервис
  // По умолчанию: первый ответ — ожидание, второй — готово, озвучкой служит сама опубликованная часть.
  std::function<Answer(const Asked&, int poll, const std::string& authorization)> answer =
      [](const Asked& asked, int poll, const std::string&) {
        return poll == 1 ? Answer::waiting() : Answer::finished(loopback(asked.url), asked.lively);
      };

  network::Response send(const network::Request& request, CancelToken*) override {
    Call call;
    call.at = now ? now() : 0;
    for (const auto& [name, value] : request.headers)
      if (name == "Authorization") call.authorization = value;
    network::Response response;
    response.status = 200;
    if (request.url == "https://api.browser.yandex.ru/session/create") {
      call.session = true;
      put_text(response.body, 1, "0123456789abcdef0123456789abcdef");
      put_number(response.body, 2, uint64_t(session_seconds));
      std::lock_guard lock(mutex);
      calls.push_back(call);
      return response;
    }
    if (request.url != "https://api.browser.yandex.ru/video-translation/translate") throw Failure("лишний адрес " + request.url);
    call.asked = parse_request(request.body);
    int poll;
    {
      std::lock_guard lock(mutex);
      calls.push_back(call);
      poll = ++polls[call.asked.url];
    }
    const Answer reply = answer(call.asked, poll, call.authorization);
    response.status = reply.http;
    response.retry_after = reply.retry_after;
    if (reply.http == 200) {
      if (!reply.url.empty()) put_text(response.body, 1, reply.url);
      put_number(response.body, 4, uint64_t(reply.status));
      if (reply.remaining) put_number(response.body, 5, uint64_t(reply.remaining));
      put_text(response.body, 7, "test-translation");
      if (!reply.message.empty()) put_text(response.body, 9, reply.message);
      if (reply.lively) put_number(response.body, 10, 1);
    }
    return response;
  }
  std::vector<Call> translations() {
    std::lock_guard lock(mutex);
    std::vector<Call> out;
    for (const Call& call : calls)
      if (!call.session) out.push_back(call);
    return out;
  }
  int sessions() {
    std::lock_guard lock(mutex);
    int count = 0;
    for (const Call& call : calls) count += call.session ? 1 : 0;
    return count;
  }
  std::set<std::string> urls() {
    std::set<std::string> out;
    for (const Call& call : translations()) out.insert(call.asked.url);
    return out;
  }
};

struct FakeAccounts : jobs::AccountGateway {
  std::mutex mutex;
  std::string token = "token-1";
  uint64_t generation = 1;
  bool needs_login = false;
  jobs::AccountAccess acquire(const std::string&, CancelToken&) override {
    std::lock_guard lock(mutex);
    if (needs_login) throw jobs::LoginRequired("Нужен вход.");
    return {token, generation, {}};
  }
  jobs::AccountAccess recover(const std::string&, const jobs::AccountAccess& rejected, CancelToken&) override {
    std::lock_guard lock(mutex);
    if (rejected.generation == generation) needs_login = true;
    if (needs_login) throw jobs::LoginRequired("Нужен вход.");
    return {token, generation, {}};
  }
  void login(const std::string& fresh) {
    std::lock_guard lock(mutex);
    token = fresh;
    generation++;
    needs_login = false;
  }
};

// Часы, идущие в speed раз быстрее настоящих: при 200 десять секунд опроса проходят за 50 мс.
inline provider::RequestGate::Clock fast_clock(int speed = 200) {
  using namespace std::chrono;
  const auto origin = steady_clock::now();
  const int64_t base = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
  return {[=] { return base + duration_cast<milliseconds>(steady_clock::now() - origin).count() * speed; },
          [=](int64_t ms, CancelToken* cancel) {
            for (int64_t left = ms; left > 0; left -= 4000) {
              if (cancel) cancel->check();
              std::this_thread::sleep_for(microseconds(std::min<int64_t>(left, 4000) * 1000 / speed));
            }
          }};
}

inline fs::path helper(const char* name) {
  const fs::path file = platform::executable_dir() / platform::tool_name(name);
  if (!fs::exists(file)) throw Skipped("рядом с тестами нет " + to_utf8(file.filename()));
  return file;
}
inline fs::path signal_file(const char* kind) { return fs::temp_directory_path() / (std::string("vot-fake-cloudflared.") + kind); }

struct Stage : Fixture {
  FakeVot service;
  FakeAccounts accounts;
  provider::RequestGate::Clock clock;
  fs::path source_root = root / "src";
  explicit Stage(int speed = 200) : clock(fast_clock(speed)) {
    service.now = clock.now_ms;
    std::error_code ignored;
    fs::remove(signal_file("stop"), ignored);
    fs::remove(signal_file("fail"), ignored);
  }
  provider::DubbingOptions options(int jobs = 2, bool cache = true) {
    provider::DubbingOptions given;
    given.layout = layout;
    given.engine_module = platform::executable_dir() / platform::library_name("vot-engine");
    given.cloudflared = helper("fake-cloudflared");
    given.jobs = jobs;
    given.audio_cache = cache;
    given.clock = clock;
    given.allow_plain_http = true;
    return given;
  }
  // Видео с иностранной дорожкой нужной длины.
  fs::path foreign(const std::string& name, int seconds = 12, const std::string& language = "eng") {
    const fs::path file = source_root / from_utf8(name);
    fs::create_directories(file.parent_path());
    const std::string length = std::to_string(seconds);
    ffmpeg({"-f", "lavfi", "-i", "color=s=64x64:r=5:d=" + length, "-f", "lavfi", "-i", "sine=f=330:d=" + length,
            "-metadata:s:a:0", "language=" + language, "-c:a", "aac", "-b:a", "32k", "-c:v", "libx264", "-preset", "ultrafast",
            to_utf8(file)});
    return file;
  }
  struct Run {
    std::unique_ptr<Recorder> recorder = std::make_unique<Recorder>();
    std::vector<std::string> notes;
    std::mutex mutex;
    std::string all_notes() {
      std::lock_guard lock(mutex);
      std::string text;
      for (const std::string& note : notes) text += "\n       · " + note;
      return text;
    }
    bool noted(const std::string& part) {
      std::lock_guard lock(mutex);
      for (const std::string& note : notes)
        if (contains(note, part)) return true;
      return false;
    }
  };
  std::unique_ptr<Run> run(Voice voice, bool with_account = true, int jobs = 2, bool cache = true) {
    auto result = std::make_unique<Run>();
    result->recorder->on_note = [raw = result.get()](size_t, const std::string& note) {
      std::lock_guard lock(raw->mutex);
      raw->notes.push_back(note);
    };
    provider::Dubbing dubbing(options(jobs, cache), service);
    BatchRequest request;
    request.input = source_root;
    request.output = root / "out";
    request.voice = voice;
    request.jobs = jobs;
    if (with_account) request.account = "1";
    Batch batch(layout, request, *result->recorder, nullptr, &dubbing, with_account ? &accounts : nullptr);
    batch.start();
    batch.wait();
    return result;
  }
  Json probe(const fs::path& file) { return media::probe(layout.tools(), file, nullptr); }
};

inline std::string language_of(const Json& stream) {
  return stream.contains("tags") ? stream["tags"].value("language", std::string()) : std::string();
}

}  // namespace vot::testing
