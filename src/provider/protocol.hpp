// Протокол сервиса VOT в объёме, который использует VOT: служебная сессия и перевод части.
// Сверен с @vot.js/core 3.2.5 по записям tests/fixtures/vot: запросы совпадают с SDK байт в байт.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace vot::provider {

inline constexpr char kSdkVersion[] = "3.2.5";
inline constexpr char kEngineVersion[] = "1.1.0";
inline constexpr char kHost[] = "https://api.browser.yandex.ru";
inline constexpr char kSessionPath[] = "/session/create";
inline constexpr char kTranslatePath[] = "/video-translation/translate";
inline constexpr char kSessionModule[] = "video-translation";

enum Status : int {
  kFailed = 0, kFinished = 1, kWaiting = 2, kLongWaiting = 3, kPartContent = 5, kAudioRequested = 6, kSessionRequired = 7
};

struct TranslationResponse {
  std::string url, translation_id, language, message;
  double duration = 0;
  int status = 0, remaining_time = 0;
  bool is_lively_voice = false;
};

using Headers = std::vector<std::pair<std::string, std::string>>;

std::string encode_session_request(std::string_view uuid, std::string_view module);
bool decode_session_response(std::string_view bytes, std::string& secret_key, int& expires);
std::string encode_translation_request(std::string_view url, double duration, std::string_view request_language,
                                       std::string_view response_language, bool live_voice);
bool decode_translation_response(std::string_view bytes, TranslationResponse& response);

std::string signature(std::string_view body);  // HMAC-SHA-256 в шестнадцатеричной записи
Headers session_headers(std::string_view body);
Headers translation_headers(std::string_view uuid, std::string_view secret_key, std::string_view body);
std::string uuid_from_bytes(std::string_view bytes16);  // 32 шестнадцатеричных знака в верхнем регистре

}  // namespace vot::provider
