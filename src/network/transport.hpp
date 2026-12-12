// Служебные HTTPS-запросы с назначенным маршрутом: напрямую или через явный SOCKS5 с DNS на прокси.
// Переменные окружения с прокси не учитываются: маршрут задаёт только вызывающий.
#pragma once

#include <memory>
#include <utility>

#include "../core/core.hpp"

namespace vot::network {

using Fields = std::vector<std::pair<std::string, std::string>>;

struct Request {
  std::string method = "GET";
  std::string url;
  Fields headers;
  std::string body;
  int timeout_seconds = 30;
  size_t max_response = 65536;  // более длинный ответ считается ошибкой
};

struct Response {
  int status = 0;
  std::string body;
  std::string retry_after;  // заголовок Retry-After, если был
};

// Retry-After в секундах до следующего запроса. -1, если значение отсутствует, неверно или выходит за int32_t.
int32_t retry_after_seconds(const std::string& header, int64_t now_seconds);

// Запрос не дошёл до сервера или ответ не получен: нет сети, таймаут, отказ прокси.
// Отличается от ответа сервера с кодом ошибки, который возвращается как Response.
struct NetworkError : Error {
  using Error::Error;
};

class Transport {
 public:
  virtual ~Transport() = default;
  virtual Response send(const Request& request, CancelToken* cancel = nullptr) = 0;
};

// Приводит адрес прокси к виду socks5h://[user:password@]host:port. Пустая строка — прямое соединение.
// Отбрасывает хвост, который дописывают мобильные провайдеры после порта. Иначе бросает Error.
std::string normalize_proxy(std::string_view address);

// Транспорт на libcurl. proxy — результат normalize_proxy.
// allow_plain_http разрешает http:// и нужен только проверкам с локальным сервером.
std::unique_ptr<Transport> make_transport(const std::string& proxy, bool allow_plain_http = false);

// Скачивает файл по HTTPS напрямую, без прокси: готовая озвучка. До пяти перенаправлений.
// Бросает NetworkError при сбое сети и Error при ответе, отличном от 200.
void download(const std::string& url, const fs::path& file, CancelToken* cancel, bool allow_plain_http = false);

std::string url_encode(std::string_view text);
std::string form_encode(const Fields& fields);

}  // namespace vot::network
