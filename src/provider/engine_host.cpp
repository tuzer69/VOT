#include "engine_host.hpp"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <limits>
#include <utility>

#include "limiter.hpp"
#include "vot_engine.h"

namespace vot::provider {

namespace {

bool asks_to_retry_later(std::string_view message) {
  std::string lower(message);
  for (char& c : lower)
    if (c >= 'A' && c <= 'Z') c = char(c + 32);
  return lower.find("try again later") != std::string::npos || message.find("опробуйте позже") != std::string_view::npos;
}

class LoadedEngine : public Engine {
 public:
  LoadedEngine(std::unique_ptr<platform::Library> library, Host& host) : library_(std::move(library)), host_(host) {
    get_info_ = reinterpret_cast<decltype(get_info_)>(library_->symbol("vot_engine_get_info"));
    create_ = reinterpret_cast<decltype(create_)>(library_->symbol("vot_engine_create"));
    destroy_ = reinterpret_cast<decltype(destroy_)>(library_->symbol("vot_engine_destroy"));
    translate_ = reinterpret_cast<decltype(translate_)>(library_->symbol("vot_engine_translate"));
    if (!get_info_ || !create_ || !destroy_ || !translate_) throw Error("Модуль движка перевода повреждён: в нём нет нужных функций.");
    const vot_engine_info* info = get_info_();
    if (!info || info->abi_version != VOT_ENGINE_ABI_VERSION)
      throw Error("Движок перевода несовместим с этой версией программы (интерфейс " +
                  std::to_string(info ? info->abi_version : 0) + ", нужен " + std::to_string(VOT_ENGINE_ABI_VERSION) + ").");
    info_ = {info->engine_version, info->sdk_version, info->abi_version, false};
    if (info->size >= offsetof(vot_engine_info, features) + sizeof(uint32_t))
      info_.target_languages = (info->features & VOT_ENGINE_FEATURE_TARGET_LANGUAGE) != 0;
    vot_host callbacks{};
    callbacks.size = sizeof callbacks;
    callbacks.context = this;
    callbacks.http_post = &http_post;
    callbacks.now = [](void* self) -> int64_t { return static_cast<LoadedEngine*>(self)->host_.now(); };
    callbacks.random = [](void* self, uint8_t* out, uint32_t count) -> int32_t {
      try {
        const std::string bytes = static_cast<LoadedEngine*>(self)->host_.random_bytes(count);
        if (bytes.size() != count) return 1;
        std::copy(bytes.begin(), bytes.end(), out);
        return 0;
      } catch (...) {
        return 1;
      }
    };
    engine_ = create_(&callbacks);
    if (!engine_) throw Error("Не удалось запустить движок перевода.");
  }
  ~LoadedEngine() override { destroy_(engine_); }

  EngineInfo info() const override { return info_; }

  Step translate(const std::string& url, double seconds, const std::string& language, bool live_voice,
                 const std::string& target) override {
    if (target != "ru" && !info_.target_languages)
      throw Error("Установленный движок перевода " + info_.engine_version +
                  " озвучивает только на русском. Обновите движок или выберите русский язык перевода.");
    vot_translate_request request{};
    request.size = sizeof request;
    request.url = url.c_str();
    request.duration_seconds = seconds;
    request.source_language = language.c_str();
    request.live_voice = live_voice ? 1 : 0;
    request.target_language = target.c_str();
    const auto result = std::make_unique<vot_translate_result>();
    result->size = sizeof(vot_translate_result);
    call_ = {};
    const int32_t code = translate_(engine_, &request, result.get());
    // Исключение программы (остановка, ожидание входа) было задержано на границе модуля и продолжается здесь.
    if (call_.pending) std::rethrow_exception(std::exchange(call_.pending, nullptr));
    if (code != 0) throw Error("Движок перевода отклонил запрос.");
    Step step;
    switch (result->kind) {
      case VOT_STEP_WAITING: step.kind = Step::Kind::waiting; break;
      case VOT_STEP_FINISHED: step.kind = Step::Kind::finished; break;
      case VOT_STEP_LOGIN_REQUIRED: step.kind = Step::Kind::login_required; break;
      case VOT_STEP_RATE_LIMITED: step.kind = Step::Kind::rate_limited; break;
      case VOT_STEP_FAILED: step.kind = Step::Kind::failed; break;
      case VOT_STEP_LIVE_NOT_CONFIRMED: step.kind = Step::Kind::live_not_confirmed; break;
      default: step.kind = Step::Kind::transient;
    }
    step.remaining_seconds = result->remaining_seconds;
    step.live_confirmed = result->live_confirmed != 0;
    step.audio_url = result->audio_url;
    step.translation_id = result->translation_id;
    // ABI передаёт подсказки в строке. За границу движка выходят только признаки повтора.
    if (step.kind == Step::Kind::failed || step.kind == Step::Kind::rate_limited) {
      std::string_view message(result->message, sizeof result->message);
      message = message.substr(0, message.find('\0'));
      const int64_t delay = retry_delay_ms(message);
      if (step.kind == Step::Kind::rate_limited || delay > 0) {
        step.kind = Step::Kind::rate_limited;
        // Старый модуль передаёт текст подсказки, но может пропустить заголовок из ответа HTTP.
        const int64_t retry_after = result->retry_after_seconds >= 0 ? result->retry_after_seconds : call_.retry_after_seconds;
        step.retry_delay_ms = delay > 0 ? delay : kRateLimitFallbackMs;
        if (retry_after >= 0) step.retry_delay_ms = retry_after * 1000;
      } else {
        step.retry_later = asks_to_retry_later(message);
      }
    }
    return step;
  }

 private:
  static int32_t http_post(void* self, const vot_http_request* request, vot_http_reply* reply) {
    call_.retry_after_seconds = -1;
    try {
      network::Fields headers;
      for (uint32_t i = 0; i < request->header_count; i++) headers.emplace_back(request->header_names[i], request->header_values[i]);
      Host& host = static_cast<LoadedEngine*>(self)->host_;
      const network::Response response =
          host.post(request->url, headers, std::string(reinterpret_cast<const char*>(request->body), request->body_size),
                    request->with_account != 0);
      reply->status = response.status;
      const int64_t retry_after = response.retry_after.empty() ? -1 : network::retry_after_seconds(response.retry_after, host.now());
      if (retry_after <= std::numeric_limits<int64_t>::max() / 1000) call_.retry_after_seconds = retry_after;
      reply->retry_after_seconds = call_.retry_after_seconds <= std::numeric_limits<int32_t>::max()
                                      ? int32_t(call_.retry_after_seconds) : -1;
      reply->write(reply->sink, reinterpret_cast<const uint8_t*>(response.body.data()), uint32_t(response.body.size()));
      return VOT_HOST_OK;
    } catch (const network::NetworkError& failure) {
      reply->fail(reply->sink, failure.what());
      return VOT_HOST_NETWORK;
    } catch (...) {
      call_.pending = std::current_exception();
      return VOT_HOST_ABORT;
    }
  }

  std::unique_ptr<platform::Library> library_;
  Host& host_;
  EngineInfo info_;
  vot_engine* engine_ = nullptr;
  const vot_engine_info* (*get_info_)() = nullptr;
  vot_engine* (*create_)(const vot_host*) = nullptr;
  void (*destroy_)(vot_engine*) = nullptr;
  int32_t (*translate_)(vot_engine*, const vot_translate_request*, vot_translate_result*) = nullptr;
  struct HostCall {
    std::exception_ptr pending;
    int64_t retry_after_seconds = -1;
  };
  static thread_local HostCall call_;
};

thread_local LoadedEngine::HostCall LoadedEngine::call_;

}  // namespace

std::unique_ptr<Engine> Engine::load(const fs::path& module, Host& host) {
  return std::make_unique<LoadedEngine>(platform::load_library(module), host);
}

}  // namespace vot::provider
