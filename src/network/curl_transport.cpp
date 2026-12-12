// Реализация Transport на libcurl. На Windows TLS обеспечивает Schannel, сертификаты проверяет система.
#include <curl/curl.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <fstream>
#include <limits>
#include <mutex>
#include <regex>

#include "../core/platform.hpp"

#include "transport.hpp"

namespace vot::network {

int64_t retry_after_seconds(const std::string& header, int64_t now_seconds) {
  if (header.empty()) return -1;
  if (header.find_first_not_of("0123456789") == std::string::npos) {
    int64_t seconds = 0;
    const auto parsed = std::from_chars(header.data(), header.data() + header.size(), seconds);
    return parsed.ec == std::errc{} ? seconds : -1;
  }
  // HTTP-date целиком: libcurl допускает неразобранный хвост.
  static const std::regex http_date(
      "[A-Z][a-z]{2}, ([0-9]{2}) [A-Z][a-z]{2} [0-9]{4} [0-9]{2}:[0-9]{2}:[0-9]{2} GMT|"
      "[A-Z][a-z]{5,8}, ([0-9]{2})-[A-Z][a-z]{2}-([0-9]{2}) [0-9]{2}:[0-9]{2}:[0-9]{2} GMT|"
      "[A-Z][a-z]{2} [A-Z][a-z]{2} ([ 0-9][0-9]) [0-9]{2}:[0-9]{2}:[0-9]{2} [0-9]{4}");
  std::smatch match;
  if (!std::regex_match(header, match, http_date)) return -1;
  using namespace std::chrono;
  int64_t date;
  if (match[3].matched) {
    // В формате RFC 850 двузначный год может отстоять вперёд не более чем на 50 лет.
    const sys_seconds now{seconds{now_seconds}};
    const auto today = floor<days>(now);
    const auto limit = year_month_day{today} + years{50};
    const int limit_year = int(limit.year());
    int year = limit_year / 100 * 100 + std::stoi(match[3].str());
    if (year > limit_year) year -= 100;
    const auto parse_year = [&](int full_year) {
      std::string normalized = header;
      normalized.replace(size_t(match.position(3)), 2, std::to_string(full_year));
      return curl_getdate(normalized.c_str(), nullptr);
    };
    date = parse_year(year);
    if (sys_seconds{seconds{date}} > sys_days{limit} + (now - today)) date = parse_year(year - 100);
  } else {
    date = curl_getdate(header.c_str(), nullptr);
  }
  if (date == -1) return -1;
  // libcurl может перенести несуществующий день в следующий месяц.
  const auto day_text = match[1].matched ? match[1] : match[2].matched ? match[2] : match[4];
  const bool leap_second = header.find(":60") != std::string::npos;
  if (leap_second && header.find("23:59:60") == std::string::npos) return -1;
  const auto day = floor<days>(sys_seconds{seconds{date - leap_second}});
  const year_month_day calendar{day};
  constexpr std::string_view weekdays[]{"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
  if (int(calendar.year()) < 1900 || unsigned(calendar.day()) != unsigned(std::stoi(day_text.str())) ||
      !header.starts_with(weekdays[weekday{day}.c_encoding()])) return -1;
  if (date <= now_seconds) return 0;
  const uint64_t delay = uint64_t(date) - uint64_t(now_seconds);
  return delay <= uint64_t(std::numeric_limits<int64_t>::max()) ? int64_t(delay) : -1;
}

namespace {

struct Capture {
  Response* response;
  size_t limit;
  bool overflow = false;
};

size_t on_body(char* data, size_t size, size_t count, void* user) {
  auto* capture = static_cast<Capture*>(user);
  const size_t bytes = size * count;
  if (capture->response->body.size() + bytes > capture->limit) {
    capture->overflow = true;
    return 0;  // прерывает передачу
  }
  capture->response->body.append(data, bytes);
  return bytes;
}

size_t on_header(char* data, size_t size, size_t count, void* user) {
  auto* response = static_cast<Response*>(user);
  std::string line(data, size * count);
  const size_t colon = line.find(':');
  if (colon != std::string::npos) {
    std::string name = line.substr(0, colon);
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    if (name == "retry-after") {
      std::string value = line.substr(colon + 1);
      const auto first = value.find_first_not_of(" \t"), last = value.find_last_not_of(" \t\r\n");
      response->retry_after = first == std::string::npos ? "" : value.substr(first, last - first + 1);
    }
  }
  return size * count;
}

int on_progress(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
  const auto* cancel = static_cast<const CancelToken*>(user);
  return cancel && cancel->cancelled() ? 1 : 0;
}

class CurlTransport : public Transport {
 public:
  CurlTransport(std::string proxy, bool allow_plain_http)
      : proxy_(std::move(proxy)), allow_plain_http_(allow_plain_http) {
    static std::once_flag once;
    std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
  }

  Response send(const Request& request, CancelToken* cancel) override {
    if (cancel) cancel->check();
    const bool https = request.url.rfind("https://", 0) == 0;
    const bool plain = allow_plain_http_ && request.url.rfind("http://", 0) == 0;
    if (!https && !plain) throw Error("Служебные запросы разрешены только по HTTPS.");

    CURL* curl = curl_easy_init();
    if (!curl) throw NetworkError("Не удалось подготовить сетевой запрос.");
    Response response;
    Capture capture{&response, request.max_response};
    curl_slist* headers = nullptr;
    for (const auto& [name, value] : request.headers) headers = curl_slist_append(headers, (name + ": " + value).c_str());
    char error[CURL_ERROR_SIZE] = "";

    curl_easy_setopt(curl, CURLOPT_URL, request.url.c_str());
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, plain ? "http,https" : "https");
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, long(request.timeout_seconds));
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "VOT");
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, error);
    // Пустая строка отключает прокси из окружения; непустая задаёт маршрут и DNS на стороне прокси.
    curl_easy_setopt(curl, CURLOPT_PROXY, proxy_.c_str());
    curl_easy_setopt(curl, CURLOPT_NOPROXY, "");
    if (request.method == "POST") {
      curl_easy_setopt(curl, CURLOPT_POST, 1L);
      curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request.body.data());
      curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, curl_off_t(request.body.size()));
    } else if (request.method == "HEAD") {
      curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    } else if (request.method != "GET") {
      curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, request.method.c_str());
    }
    if (headers) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, on_body);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &capture);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, on_header);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &response);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, on_progress);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, cancel);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);

    const CURLcode code = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (cancel) cancel->check();
    if (capture.overflow) throw NetworkError("Слишком длинный ответ сервера.");
    if (code != CURLE_OK) {
      // Текст libcurl может содержать адрес прокси с паролем, поэтому адреса скрываются.
      const std::string reason = mask_secrets(*error ? error : curl_easy_strerror(code));
      throw NetworkError(std::string(code == CURLE_OPERATION_TIMEDOUT ? "Сервер не ответил вовремя" : "Сеть недоступна") +
                         (proxy_.empty() ? "" : " (через SOCKS5)") + ": " + reason);
    }
    response.status = int(status);
    return response;
  }

 private:
  std::string proxy_;
  bool allow_plain_http_;
};

}  // namespace

void download(const std::string& url, const fs::path& file, CancelToken* cancel, bool allow_plain_http) {
  if (cancel) cancel->check();
  const bool https = url.rfind("https://", 0) == 0;
  if ((!https && !(allow_plain_http && url.rfind("http://", 0) == 0)) || url.find('@') < url.find('/', 9))
    throw Error("Некорректная ссылка на перевод.");
  static std::once_flag once;
  std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
  std::ofstream out(platform::long_path(file), std::ios::binary | std::ios::trunc);
  if (!out) throw Error("Не удалось создать файл озвучки.");
  CURL* curl = curl_easy_init();
  if (!curl) throw NetworkError("Не удалось подготовить сетевой запрос.");
  char error[CURL_ERROR_SIZE] = "";
  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, allow_plain_http ? "http,https" : "https");
  curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, allow_plain_http ? "http,https" : "https");
  curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
  curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
  curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 600L);
  curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 45L);
  curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
  curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 45L);
  curl_easy_setopt(curl, CURLOPT_PROXY, "");
  curl_easy_setopt(curl, CURLOPT_NOPROXY, "*");
  curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, error);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, +[](char* data, size_t size, size_t count, void* stream) -> size_t {
    auto* target = static_cast<std::ofstream*>(stream);
    target->write(data, std::streamsize(size * count));
    return *target ? size * count : 0;
  });
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out);
  curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, on_progress);
  curl_easy_setopt(curl, CURLOPT_XFERINFODATA, cancel);
  curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
  const CURLcode code = curl_easy_perform(curl);
  long status = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
  curl_easy_cleanup(curl);
  out.close();
  if (cancel) cancel->check();
  if (code != CURLE_OK) throw NetworkError("Скачивание озвучки не удалось: " + mask_secrets(*error ? error : curl_easy_strerror(code)));
  if (status != 200) throw Error("Скачивание озвучки: HTTP " + std::to_string(status));
}

std::unique_ptr<Transport> make_transport(const std::string& proxy, bool allow_plain_http) {
  return std::make_unique<CurlTransport>(proxy, allow_plain_http);
}

}  // namespace vot::network
