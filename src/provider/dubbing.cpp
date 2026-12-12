#include "dubbing.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <exception>
#include <utility>

#include "../network/relay.hpp"

namespace vot::provider {

namespace {

using jobs::AccountAccess;
using jobs::DubRequest;
using results::Voice;

const char kSessionUrl[] = "https://api.browser.yandex.ru/session/create";
const char kTranslateUrl[] = "https://api.browser.yandex.ru/video-translation/translate";

// Доступ аккаунта и отмена для шага движка, который выполняет текущий поток.
thread_local const std::string* step_token = nullptr;
thread_local CancelToken* step_cancel = nullptr;
struct StepScope {
  StepScope(const std::string* token, CancelToken* cancel) {
    step_token = token;
    step_cancel = cancel;
  }
  ~StepScope() {
    step_token = nullptr;
    step_cancel = nullptr;
  }
};

struct Counters {
  std::atomic<uint64_t> control_calls{0}, control_sent{0}, control_received{0}, downloaded{0}, served_closed{0};
};

// Сторона программы для движка: только два служебных адреса, маршрут и доступ аккаунта.
class ControlHost : public Host {
 public:
  ControlHost(network::Transport& transport, Counters& counters, RequestGate::Clock& clock)
      : transport_(transport), counters_(counters), clock_(clock) {}

  network::Response post(const std::string& url, const network::Fields& headers, const std::string& body,
                         bool with_account) override {
    if ((url != kSessionUrl && url != kTranslateUrl) || body.size() > 16384) throw Error("Недопустимый служебный запрос VOT.");
    network::Request request;
    request.method = "POST";
    request.url = url;
    request.headers = headers;
    request.body = body;
    request.timeout_seconds = 35;
    request.max_response = 65536;
    if (with_account) {
      if (!step_token) throw Error("Для Live Voice нужен вход в аккаунт Яндекса.");
      request.headers.emplace_back("Authorization", "OAuth " + *step_token);
    }
    counters_.control_calls++;
    counters_.control_sent += body.size();
    const network::Response response = transport_.send(request, step_cancel);
    counters_.control_received += response.body.size();
    return response;
  }
  int64_t now() override { return clock_.now_ms() / 1000; }

 private:
  network::Transport& transport_;
  Counters& counters_;
  RequestGate::Clock& clock_;
};

// Сколько частей переводится одновременно во всей партии.
class Slots {
 public:
  explicit Slots(int count) : free_(count) {}
  class Hold {
   public:
    Hold(Slots& slots, CancelToken& cancel) : slots_(slots) {
      std::unique_lock lock(slots_.mutex_);
      while (!slots_.free_) {
        cancel.check();
        slots_.wake_.wait_for(lock, std::chrono::milliseconds(200));
      }
      slots_.free_--;
    }
    ~Hold() {
      {
        std::lock_guard lock(slots_.mutex_);
        slots_.free_++;
      }
      slots_.wake_.notify_one();
    }

   private:
    Slots& slots_;
  };

 private:
  std::mutex mutex_;
  std::condition_variable wake_;
  int free_;
};

// Временная ссылка перестала работать: часть нужно опубликовать заново.
struct RouteLost {};

struct TranslationRefused : Error {
  explicit TranslationRefused(bool retry_later) : Error("Яндекс не смог перевести видео."), retry_later(retry_later) {}
  bool retry_later;
};

// Локальный сервер и туннель Cloudflare. Создаются при первой публикации; закрывшийся туннель заменяется новым.
class Publisher {
 public:
  Publisher(fs::path cloudflared, RequestGate::Clock& clock) : cloudflared_(std::move(cloudflared)), clock_(clock) {}

  struct Route {
    std::string url, path;
    uint64_t generation = 0;
  };
  Route publish(const fs::path& file, CancelToken& cancel) {
    std::lock_guard lock(mutex_);
    if (!server_) server_ = std::make_unique<network::FileServer>();
    if (!tunnel_ || !tunnel_->alive()) {
      tunnel_.reset();
      for (int attempt = 0;; attempt++) {
        try {
          tunnel_ = std::make_unique<network::Tunnel>(cloudflared_, server_->port(), &cancel);
          break;
        } catch (const Error&) {
          if (attempt == 2) throw;
        }
        clock_.sleep(3000, &cancel);
      }
      generation_++;
    }
    const std::string path = server_->publish(file);
    return {tunnel_->base_url() + path, path, generation_};
  }
  void revoke(const Route& route) {
    std::lock_guard lock(mutex_);
    if (server_) server_->revoke(route.path);
  }
  bool alive(const Route& route) {
    std::lock_guard lock(mutex_);
    return tunnel_ && generation_ == route.generation && tunnel_->alive();
  }
  uint64_t served() {
    std::lock_guard lock(mutex_);
    return server_ ? server_->served_bytes() : 0;
  }

 private:
  fs::path cloudflared_;
  RequestGate::Clock& clock_;
  std::mutex mutex_;
  std::unique_ptr<network::FileServer> server_;
  std::unique_ptr<network::Tunnel> tunnel_;
  uint64_t generation_ = 0;
};

std::string clock_text(int64_t ms) {
  const int64_t seconds = ms / 1000;
  char buffer[16];
  if (std::in_range<std::time_t>(seconds)) {
    const std::time_t time = std::time_t(seconds);
    std::tm local{};
#ifdef _WIN32
    const bool converted = localtime_s(&local, &time) == 0;
#else
    const bool converted = localtime_r(&time, &local) != nullptr;
#endif
    if (converted && std::strftime(buffer, sizeof buffer, "%H:%M", &local)) return buffer;
  }
  // Дальний срок может выходить за диапазон системного календаря.
  const int minutes = int((seconds % 86400 + 86400) % 86400 / 60);
  std::snprintf(buffer, sizeof buffer, "%02d:%02d UTC", minutes / 60, minutes % 60);
  return buffer;
}

std::string safe_name(const std::string& text) {
  std::string out;
  for (const char c : text) out += (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ? c : '_';
  return out.substr(0, 16);
}

void remove_quietly(const fs::path& file) {
  std::error_code ignored;
  fs::remove(platform::long_path(file), ignored);
}

}  // namespace

struct Dubbing::Impl {
  Impl(DubbingOptions given, network::Transport& control)
      : options(std::move(given)),
        gate(options.layout.state() / "yandex-retry.json", options.clock),
        host(control, counters, options.clock),
        slots(std::clamp(options.jobs, 1, 12)),
        publisher(options.cloudflared, options.clock) {
    engine = Engine::load(options.engine_module, host);
    // Рабочая папка этого запуска. Папки запусков, которые уже не работают, удаляются.
    const fs::path works = options.layout.state() / "work";
    std::error_code error;
    fs::create_directories(works, error);
    for (const auto& entry : fs::directory_iterator(works, error)) {
      const std::string name = to_utf8(entry.path().filename());
      if (!is_uuid(name) || !entry.is_directory(error)) continue;
      if (const auto unused = platform::lock_output("work-" + name)) platform::remove_tree(entry.path());
    }
    const std::string id = new_uuid();
    work_lock = platform::lock_output("work-" + id);
    work = works / id;
    fs::create_directories(work);
  }
  ~Impl() {
    platform::remove_tree(work);
  }

  struct Job {
    const DubRequest& request;
    CancelToken& cancel;
    media::Tools tools;
    void note(const std::string& text) const {
      if (request.note) request.note(text);
    }
    // Допуск очереди на новую часть: на паузе партии ждёт команды «Продолжить».
    void admit() const {
      if (request.admit) request.admit();
      cancel.check();
    }
  };
  struct Finished {
    std::string url;
    bool live_confirmed = false;
  };

  fs::path folder(Voice voice) const {
    if (!options.audio_cache) return work;
    return (options.cache_root.empty() ? options.layout.state() / "cache" : options.cache_root) / results::voice_name(voice);
  }

  // Запись о происхождении озвучки рядом с файлом. Для Live Voice в ней подтверждение сервиса.
  void write_record(const Job& job, const fs::path& audio, double start, double end, bool live_confirmed) {
    const EngineInfo info = engine->info();
    write_json_atomic(platform::long_path(fs::path(audio) += ".json"),
                      Json{{"source", job.request.source_hash},
                           {"stream", job.request.stream.at("index").get<int>()},
                           {"language", job.request.language},
                           {"target", job.request.target},
                           {"voice", results::voice_name(job.request.voice)},
                           {"start", start},
                           {"end", end},
                           {"audio", platform::sha256_file(audio, &job.cancel)},
                           {"liveConfirmed", live_confirmed},
                           {"sdk", info.sdk_version},
                           {"engine", info.engine_version},
                           {"created", iso_now()}});
  }

  // Готовая озвучка этого исходника, режима и отрезка: запись совпадает, файл не изменён, звук декодируется.
  bool usable(const Job& job, const fs::path& audio, double start, double end) {
    std::error_code error;
    if (!fs::exists(platform::long_path(audio), error)) return false;
    const auto record = try_read_json(platform::long_path(fs::path(audio) += ".json"));
    if (!record || !record->is_object()) return false;
    const bool live = job.request.voice == Voice::live;
    if (record->value("source", std::string()) != job.request.source_hash ||
        record->value("voice", std::string()) != results::voice_name(job.request.voice) ||
        (job.request.language != "auto" && record->value("language", std::string()) != job.request.language) ||
        record->value("target", std::string("ru")) != job.request.target ||
        record->value("stream", -1) != job.request.stream.at("index").get<int>() || (live && !record->value("liveConfirmed", false)))
      return false;
    if (record->value("audio", std::string()) != platform::sha256_file(audio, &job.cancel)) return false;
    try {
      media::check_dub(job.tools, audio, end - start, &job.cancel);
    } catch (const Error&) {
      return false;
    }
    return true;
  }

  // Опрос сервиса до готовой ссылки. Пауза Яндекса и ожидание входа в срок ожидания не входят.
  Finished translate(const Job& job, const Publisher::Route& route, double seconds) {
    const bool live = job.request.voice == Voice::live;
    AccountAccess access;
    const int64_t limit_ms = int64_t(std::max(1800.0, seconds * 2) * 1000);
    const int64_t started = options.clock.now_ms();
    int64_t excluded = 0;
    int failures = 0, limited = 0, rejected = 0;
    bool announced = false;
    while (options.clock.now_ms() - started - excluded < limit_ms) {
      {
        const int64_t before = options.clock.now_ms();
        const int64_t until = gate.blocked_until_ms();
        if (until > before + 2000) job.note("Пауза Яндекса до " + clock_text(until));
        gate.wait(&job.cancel);
        excluded += options.clock.now_ms() - before;
      }
      if (!publisher.alive(route)) throw RouteLost{};
      if (live) {
        // Срок входа сверяется перед каждой отправкой: продлённый доступ подхватывается посреди опроса,
        // не дожидаясь отказа сервера. Ожидание входа в срок задания не входит.
        const int64_t before = options.clock.now_ms();
        try {
          access = job.request.access->get();
        } catch (const network::NetworkError& failure) {
          // Срок входа вышел, а продлить его не дала сеть: это временный сбой, а не отказ Яндекса.
          if (++failures > 3) throw Error(mask_secrets(failure.what()));
          options.clock.sleep(5000 * failures, &job.cancel);
          continue;
        }
        excluded += options.clock.now_ms() - before;
      }
      Step step;
      {
        StepScope scope(live ? &access.token : nullptr, &job.cancel);
        // Для дорожки без метки сервису передаётся та же подсказка, что и в SDK по умолчанию; язык он распознаёт сам.
        step = engine->translate(route.url, seconds, job.request.language == "auto" ? "en" : job.request.language, live,
                                 job.request.target);
      }
      job.cancel.check();
      switch (step.kind) {
        case Step::Kind::finished:
          return {step.audio_url, step.live_confirmed};
        case Step::Kind::waiting:
          failures = 0;
          if (!announced) job.note("Яндекс обрабатывает дорожку");
          announced = true;
          options.clock.sleep(1000 * int64_t(std::clamp(step.remaining_seconds > 0 ? step.remaining_seconds : 15, 10, 60)),
                              &job.cancel);
          break;
        case Step::Kind::login_required: {
          if (++rejected > 3) throw Error("Яндекс не принимает вход этого аккаунта для Live Voice. Проверьте аккаунт и повторите.");
          job.note("Яндекс запросил повторный вход");
          const int64_t before = options.clock.now_ms();
          access = job.request.access->replace(access);
          excluded += options.clock.now_ms() - before;
          break;
        }
        case Step::Kind::rate_limited: {
          if (const auto delay = gate.block(step.retry_delay_ms)) {
            const int64_t seconds = *delay / 1000 + (*delay % 1000 != 0);
            job.note("Яндекс ограничил частоту. Очередь ждёт " + std::to_string(seconds) + " с.");
          }
          if (++limited > 6)
            throw Error("Яндекс продолжает ограничивать частоту. Следующая попытка не раньше " + clock_text(gate.blocked_until_ms()) +
                        "; пауза сохранена и учтётся при повторном запуске.");
          break;
        }
        case Step::Kind::transient:
          if (++failures > 3) throw Error("Сервис перевода не отвечает.");
          options.clock.sleep(5000 * failures, &job.cancel);
          break;
        case Step::Kind::live_not_confirmed:
          // Для русского перевода это отказ сервиса. Для других языков живых голосов у сервиса может не быть.
          if (job.request.target != "ru")
            throw Error("Сервер не подтвердил Live Voice для языка перевода «" + job.request.target +
                        "». Выберите озвучку Standard или русский язык перевода.");
          throw Error("Сервер не подтвердил Live Voice в готовой дорожке.");
        case Step::Kind::failed:
          throw TranslationRefused(step.retry_later);
      }
    }
    throw Error("Истёк срок ожидания перевода.");
  }

  // Переводит один подготовленный файл (целую дорожку или её часть) и кладёт проверенную озвучку в destination.
  void fetch_part(const Job& job, const fs::path& file, double start, double end, const fs::path& destination,
                  const std::string& label) {
    const double duration = end - start;
    const fs::path partial = work / (new_uuid() + ".audio");
    struct Cleanup {
      const fs::path& file;
      ~Cleanup() { remove_quietly(file); }
    } cleanup{partial};
    bool retried_later = false;
    int lost = 0;
    for (;;) {
      const Publisher::Route route = publisher.publish(file, job.cancel);
      struct Revoke {
        Publisher& publisher;
        const Publisher::Route& route;
        ~Revoke() { publisher.revoke(route); }
      } revoke{publisher, route};
      try {
        job.note(label);
        const Finished finished = translate(job, route, duration);
        for (int attempt = 0;; attempt++) {
          try {
            network::download(finished.url, partial, &job.cancel, options.allow_plain_http);
            std::error_code error;
            counters.downloaded += fs::file_size(platform::long_path(partial), error);
            media::check_dub(job.tools, partial, duration, &job.cancel);
            break;
          } catch (const Error&) {
            if (attempt == 2) throw;
          }
          options.clock.sleep(2000 * (attempt + 1), &job.cancel);
        }
        fs::create_directories(destination.parent_path());
        platform::replace_file(partial, destination);
        write_record(job, destination, start, end, finished.live_confirmed);
        return;
      } catch (const RouteLost&) {
        if (++lost > 3) throw Error("Временная ссылка Cloudflare закрывалась несколько раз подряд. Проверьте соединение и повторите.");
        job.note("Временная ссылка закрылась. Часть публикуется заново.");
        continue;
      } catch (const TranslationRefused& failure) {
        if (retried_later || !failure.retry_later) throw;
        retried_later = true;
        job.note("Сервис попросил повторить запрос. Следующая попытка через 30 с.");
      }
      publisher.revoke(route);
      options.clock.sleep(30000, &job.cancel);
    }
  }

  fs::path obtain(const DubRequest& request, CancelToken& cancel) {
    const Job job{request, cancel, options.layout.tools()};
    const double seconds = media::duration_seconds(request.info);
    const bool live = request.voice == Voice::live;
    if (live && !request.access) throw Error("Для Live Voice выберите аккаунт Яндекса и войдите в него.");
    const int index = request.stream.at("index").get<int>();
    if (request.language == request.target)
      throw Error("Дорожка " + std::to_string(index) + " уже на языке перевода (" + request.target + "): перевод с языка на него же не выполняется.");
    // Имя в кэше для русского перевода прежнее; для других языков к нему добавлен язык озвучки.
    const std::string name = request.source_hash.substr(0, 32) + "-" + std::to_string(index) + "-" + safe_name(request.language) +
                             (request.target == "ru" ? std::string() : "-to-" + safe_name(request.target));
    const fs::path dub = folder(request.voice) / (name + ".audio");
    if (usable(job, dub, 0, seconds)) {
      job.note("Озвучка взята из кэша");
      return dub;
    }
    if (options.audio_cache && request.language == "auto") {
      // Озвучка этой дорожки, сохранённая раньше с явно заданным языком исходника, остаётся пригодной.
      const std::string head = request.source_hash.substr(0, 32) + "-" + std::to_string(index) + "-";
      const std::string tail = (request.target == "ru" ? std::string() : "-to-" + safe_name(request.target)) + ".audio";
      std::error_code error;
      for (fs::directory_iterator it(folder(request.voice), error), end; !error && it != end; it.increment(error)) {
        const std::string file = to_utf8(it->path().filename());
        if (file.size() != head.size() + 2 + tail.size() || file.rfind(head, 0) != 0 ||
            file.compare(file.size() - tail.size(), tail.size(), tail) != 0)
          continue;
        if (usable(job, it->path(), 0, seconds)) {
          job.note("Озвучка взята из кэша");
          return it->path();
        }
      }
    }
    fs::create_directories(dub.parent_path());

    const fs::path prepared = work / (new_uuid() + ".mp4");
    struct Cleanup {
      const fs::path& file;
      ~Cleanup() { remove_quietly(file); }
    } cleanup{prepared};
    job.note("Подготовка звука");
    media::prepare(job.tools, request.source, request.stream, request.info, prepared, &cancel);
    if (seconds <= media::kWholeTrackLimit) {
      Slots::Hold hold(slots, cancel);
      job.admit();
      fetch_part(job, prepared, 0, seconds, dub, "Звук отправлен в VOT");
      return dub;
    }

    const std::vector<double> cuts = media::choose_cuts(media::find_pauses(job.tools, prepared, &cancel), seconds);
    std::vector<media::Part> parts;
    for (size_t i = 1; i < cuts.size(); i++)
      parts.push_back({cuts[i - 1], cuts[i],
                       folder(request.voice) / (name + "." + std::to_string(std::llround(cuts[i - 1] * 1000)) + "-" +
                                                std::to_string(std::llround(cuts[i] * 1000)) + ".audio")});
    std::vector<std::exception_ptr> failures(parts.size());
    std::atomic<int> ready{0};
    {
      std::vector<std::thread> threads;
      for (size_t i = 0; i < parts.size(); i++)
        threads.emplace_back([&, i] {
          try {
            const media::Part& part = parts[i];
            Slots::Hold hold(slots, cancel);
            if (!usable(job, part.audio, part.start, part.end)) {
              job.admit();
              const fs::path piece = work / (new_uuid() + ".mp4");
              Cleanup remove_piece{piece};
              media::cut_piece(job.tools, prepared, part.start, part.end - part.start, piece, &cancel);
              fetch_part(job, piece, part.start, part.end, part.audio,
                         "Часть " + std::to_string(i + 1) + " из " + std::to_string(parts.size()) + " отправлена в VOT");
            }
            job.note("Готово частей: " + std::to_string(++ready) + " из " + std::to_string(parts.size()));
          } catch (const Cancelled&) {
            failures[i] = std::current_exception();
          } catch (const std::exception& failure) {
            failures[i] = std::current_exception();
            // Причина видна сразу и по каждой части: в итог файла попадает только первая из них.
            job.note("Часть " + std::to_string(i + 1) + " из " + std::to_string(parts.size()) + " не переведена: " +
                     mask_secrets(failure.what()));
          } catch (...) {
            failures[i] = std::current_exception();
          }
        });
      for (std::thread& thread : threads) thread.join();
    }
    cancel.check();
    for (const std::exception_ptr& failure : failures)
      if (failure) std::rethrow_exception(failure);

    job.note("Склейка частей");
    const fs::path combined = work / (new_uuid() + ".audio");
    Cleanup remove_combined{combined};
    media::join_parts(job.tools, parts, combined, &cancel);
    media::check_dub(job.tools, combined, seconds, &cancel);
    platform::replace_file(combined, dub);
    // Каждая часть прошла проверку usable: для Live Voice это подтверждение сервиса по каждой части.
    write_record(job, dub, 0, seconds, live);
    for (const media::Part& part : parts) {
      remove_quietly(part.audio);
      remove_quietly(fs::path(part.audio) += ".json");
    }
    return dub;
  }

  DubbingOptions options;
  Counters counters;
  RequestGate gate;
  ControlHost host;
  Slots slots;
  Publisher publisher;
  std::unique_ptr<Engine> engine;
  std::unique_ptr<platform::OutputLock> work_lock;
  fs::path work;
};

namespace {

// Файл кэша: озвучка или запись о ней. Остальное в папке программе не принадлежит.
bool is_cache_file(const fs::path& file, bool& audio) {
  const std::string name = to_utf8(file.filename());
  const auto ends = [&](const char* tail) {
    const std::string_view suffix(tail);
    return name.size() > suffix.size() && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
  };
  audio = ends(".audio");
  return audio || ends(".audio.json");
}

template <typename Action>
void each_cache_file(const fs::path& root, Action action) {
  for (const char* voice : {"live", "standard"}) {
    std::error_code error;
    for (fs::directory_iterator it(root / voice, error), end; !error && it != end; it.increment(error)) {
      bool audio = false;
      std::error_code ignored;
      if (it->is_regular_file(ignored) && is_cache_file(it->path(), audio)) action(it->path(), audio);
    }
  }
}

}  // namespace

CacheUsage cache_usage(const fs::path& root) {
  CacheUsage usage;
  each_cache_file(root, [&](const fs::path& file, bool audio) {
    std::error_code error;
    const auto size = fs::file_size(platform::long_path(file), error);
    if (!error) usage.bytes += size;
    if (audio) usage.files++;
  });
  return usage;
}

uint64_t clear_cache(const fs::path& root) {
  std::vector<std::pair<fs::path, bool>> files;
  each_cache_file(root, [&](const fs::path& file, bool audio) { files.emplace_back(file, audio); });
  uint64_t removed = 0;
  for (const auto& [file, audio] : files) {
    std::error_code error;
    if (fs::remove(platform::long_path(file), error) && audio) removed++;
  }
  return removed;
}

Dubbing::Dubbing(DubbingOptions options, network::Transport& control)
    : impl_(std::make_unique<Impl>(std::move(options), control)) {}
Dubbing::~Dubbing() = default;

fs::path Dubbing::obtain(const jobs::DubRequest& request, CancelToken& cancel) { return impl_->obtain(request, cancel); }

Traffic Dubbing::traffic() const {
  return {impl_->counters.control_calls, impl_->counters.control_sent, impl_->counters.control_received,
          impl_->publisher.served(), impl_->counters.downloaded};
}

Json Dubbing::usage() {
  const Traffic total = traffic();
  const EngineInfo info = impl_->engine->info();
  return Json{{"traffic",
               {{"controlCalls", total.control_calls},
                {"controlSent", total.control_sent},
                {"controlReceived", total.control_received},
                {"downloaded", total.downloaded}}},
              {"servedBytes", total.served},
              {"engine", info.engine_version},
              {"sdk", info.sdk_version}};
}

EngineInfo Dubbing::engine() const { return impl_->engine->info(); }

int64_t Dubbing::paused_until_ms() {
  const int64_t until = impl_->gate.blocked_until_ms();
  return until > impl_->options.clock.now_ms() ? until : 0;
}

}  // namespace vot::provider
