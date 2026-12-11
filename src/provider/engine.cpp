// Движок перевода: реализация vot_engine.h. Один шаг — один запрос перевода с трактовкой ответа.
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#include "protocol.hpp"
#include "vot_engine.h"

using namespace vot::provider;

struct vot_engine {
  vot_host host{};
  std::mutex session_mutex;  // одну служебную сессию одновременно создаёт один поток
  std::string uuid, secret_key;
  int64_t created = 0, expires = 0;
};

namespace {

const int64_t kSessionMargin = 60;  // сессия заменяется заранее, до своего срока

struct Body {
  std::string bytes, failure;
};
void write_body(void* sink, const uint8_t* data, uint32_t size) {
  static_cast<Body*>(sink)->bytes.append(reinterpret_cast<const char*>(data), size);
}
void fail_body(void* sink, const char* message) { static_cast<Body*>(sink)->failure = message ? message : ""; }

void set(char* target, size_t capacity, const std::string& value) {
  const size_t count = value.size() < capacity - 1 ? value.size() : capacity - 1;
  std::memcpy(target, value.data(), count);
  target[count] = '\0';
}

struct Reply {
  int32_t outcome = VOT_HOST_OK;
  int32_t status = 0, retry_after = -1;
  Body body;
};

Reply post(vot_engine& engine, const char* path, const Headers& headers, const std::string& body, bool with_account) {
  std::vector<const char*> names, values;
  for (const auto& [name, value] : headers) {
    names.push_back(name.c_str());
    values.push_back(value.c_str());
  }
  const std::string url = std::string(kHost) + path;
  vot_http_request request{};
  request.size = sizeof request;
  request.url = url.c_str();
  request.header_names = names.data();
  request.header_values = values.data();
  request.header_count = uint32_t(names.size());
  request.body = reinterpret_cast<const uint8_t*>(body.data());
  request.body_size = uint32_t(body.size());
  request.with_account = with_account ? 1 : 0;
  Reply reply;
  vot_http_reply raw{};
  raw.size = sizeof raw;
  raw.retry_after_seconds = -1;
  raw.sink = &reply.body;
  raw.write = write_body;
  raw.fail = fail_body;
  reply.outcome = engine.host.http_post(engine.host.context, &request, &raw);
  reply.status = raw.status;
  reply.retry_after = raw.retry_after_seconds;
  return reply;
}

// Общая трактовка неуспешного ответа. Возвращает true, если результат заполнен.
bool transport_problem(const Reply& reply, const char* what, vot_translate_result& result) {
  if (reply.outcome == VOT_HOST_ABORT) {
    result.kind = VOT_STEP_ABORTED;
    return true;
  }
  if (reply.outcome != VOT_HOST_OK) {
    result.kind = VOT_STEP_TRANSIENT;
    set(result.message, sizeof result.message, reply.body.failure.empty() ? "Сеть недоступна." : reply.body.failure);
    return true;
  }
  if (reply.status == 429) {
    result.kind = VOT_STEP_RATE_LIMITED;
    result.retry_after_seconds = reply.retry_after;
    set(result.message, sizeof result.message, "Яндекс ограничил частоту запросов.");
    return true;
  }
  if (reply.status != 200) {
    result.kind = VOT_STEP_TRANSIENT;
    set(result.message, sizeof result.message, std::string(what) + ": HTTP " + std::to_string(reply.status));
    return true;
  }
  return false;
}

// Действующая служебная сессия. Истекающая заменяется заранее, по её собственному сроку.
bool session(vot_engine& engine, std::string& uuid, std::string& secret_key, vot_translate_result& result) {
  std::lock_guard lock(engine.session_mutex);
  const int64_t now = engine.host.now(engine.host.context);
  if (!engine.secret_key.empty() && now < engine.created + engine.expires - kSessionMargin) {
    uuid = engine.uuid;
    secret_key = engine.secret_key;
    return true;
  }
  uint8_t random[16];
  if (engine.host.random(engine.host.context, random, sizeof random) != 0) {
    result.kind = VOT_STEP_TRANSIENT;
    set(result.message, sizeof result.message, "Не удалось получить случайные данные для сессии.");
    return false;
  }
  const std::string fresh = uuid_from_bytes(std::string_view(reinterpret_cast<const char*>(random), sizeof random));
  const std::string body = encode_session_request(fresh, kSessionModule);
  const Reply reply = post(engine, kSessionPath, session_headers(body), body, false);
  if (transport_problem(reply, "Создание сессии VOT", result)) return false;
  std::string key;
  int expires = 0;
  if (!decode_session_response(reply.body.bytes, key, expires)) {
    result.kind = VOT_STEP_TRANSIENT;
    set(result.message, sizeof result.message, "Сервис вернул некорректную служебную сессию.");
    return false;
  }
  engine.uuid = uuid = fresh;
  engine.secret_key = secret_key = key;
  engine.created = now;
  engine.expires = expires;
  return true;
}

void forget_session(vot_engine& engine, const std::string& uuid) {
  std::lock_guard lock(engine.session_mutex);
  if (engine.uuid == uuid) engine.secret_key.clear();
}

}  // namespace

extern "C" {

const vot_engine_info* vot_engine_get_info(void) {
  static const vot_engine_info info{sizeof(vot_engine_info), VOT_ENGINE_ABI_VERSION, kEngineVersion, kSdkVersion,
                                    VOT_ENGINE_FEATURE_TARGET_LANGUAGE};
  return &info;
}

vot_engine* vot_engine_create(const vot_host* host) {
  if (!host || host->size < sizeof(vot_host) || !host->http_post || !host->now || !host->random) return nullptr;
  try {
    vot_engine* engine = new vot_engine();
    engine->host = *host;
    return engine;
  } catch (...) {
    return nullptr;
  }
}

void vot_engine_destroy(vot_engine* engine) { delete engine; }

int32_t vot_engine_translate(vot_engine* engine, const vot_translate_request* request, vot_translate_result* result) {
  // Запрос первой версии интерфейса короче на поле target_language: такой перевод идёт на русский.
  if (!engine || !request || !result || request->size < offsetof(vot_translate_request, target_language) ||
      result->size < sizeof(vot_translate_result) || !request->url || !request->source_language)
    return 1;
  const bool has_target = request->size >= offsetof(vot_translate_request, target_language) + sizeof(const char*);
  const char* target = has_target && request->target_language && *request->target_language ? request->target_language : "ru";
  const uint32_t size = result->size;
  std::memset(result, 0, sizeof(vot_translate_result));
  result->size = size;
  result->retry_after_seconds = -1;
  result->service_status = -1;
  try {
    const bool live = request->live_voice != 0;
    std::string uuid, secret_key;
    if (!session(*engine, uuid, secret_key, *result)) return 0;
    const std::string body = encode_translation_request(request->url, request->duration_seconds, request->source_language, target, live);
    const Reply reply = post(*engine, kTranslatePath, translation_headers(uuid, secret_key, body), body, live);
    if (reply.outcome == VOT_HOST_OK && reply.status == 401 && live) {
      result->kind = VOT_STEP_LOGIN_REQUIRED;
      set(result->message, sizeof result->message, "Яндекс запросил повторный вход.");
      return 0;
    }
    if (transport_problem(reply, "Служебный запрос VOT", *result)) {
      // Отказ клиенту мог быть вызван сессией: следующий шаг создаст новую.
      if (reply.outcome == VOT_HOST_OK && reply.status >= 400 && reply.status < 500 && reply.status != 429) forget_session(*engine, uuid);
      return 0;
    }
    TranslationResponse response;
    if (!decode_translation_response(reply.body.bytes, response)) {
      result->kind = VOT_STEP_TRANSIENT;
      set(result->message, sizeof result->message, "Сервис вернул некорректный ответ.");
      return 0;
    }
    result->service_status = response.status;
    result->remaining_seconds = response.remaining_time;
    result->live_confirmed = response.is_lively_voice ? 1 : 0;
    set(result->translation_id, sizeof result->translation_id, response.translation_id);
    set(result->message, sizeof result->message, response.message);
    switch (response.status) {
      case kFinished:
        if (response.url.empty() || response.url.size() >= sizeof result->audio_url) {
          result->kind = VOT_STEP_FAILED;
          set(result->message, sizeof result->message, "Сервис не прислал ссылку на озвучку.");
        } else if (live && !response.is_lively_voice) {
          result->kind = VOT_STEP_LIVE_NOT_CONFIRMED;
          set(result->message, sizeof result->message, "Сервер не подтвердил Live Voice в готовой дорожке.");
        } else {
          result->kind = VOT_STEP_FINISHED;
          set(result->audio_url, sizeof result->audio_url, response.url);
        }
        break;
      case kWaiting:
      case kLongWaiting:
      case kPartContent:  // частичная озвучка: полная придёт следующим ответом
        result->kind = VOT_STEP_WAITING;
        break;
      case kSessionRequired:
        if (live) {
          result->kind = VOT_STEP_LOGIN_REQUIRED;
          set(result->message, sizeof result->message, "Яндекс запросил повторный вход.");
        } else {
          result->kind = VOT_STEP_FAILED;
          set(result->message, sizeof result->message, "Сервис потребовал вход для обычной озвучки.");
        }
        break;
      case kFailed:
        result->kind = VOT_STEP_FAILED;
        if (response.message.empty()) set(result->message, sizeof result->message, "Яндекс не смог перевести видео.");
        break;
      default:
        result->kind = VOT_STEP_FAILED;
        set(result->message, sizeof result->message, "Неподдерживаемый ответ VOT " + std::to_string(response.status));
    }
    return 0;
  } catch (...) {
    result->kind = VOT_STEP_TRANSIENT;
    set(result->message, sizeof result->message, "Внутренняя ошибка движка перевода.");
    return 0;
  }
}

}  // extern "C"
