#include "updates.hpp"

#include <algorithm>
#include <ctime>

#ifndef VOT_REPOSITORY
#define VOT_REPOSITORY ""
#endif
#ifndef VOT_VERSION
#define VOT_VERSION "0.0.0"
#endif

namespace vot::updates {

namespace {

constexpr int64_t kDay = 24 * 60 * 60, kRetry = 60 * 60;

std::string text_of(const Json& object, const char* key) {
  const auto found = object.find(key);
  return found != object.end() && found->is_string() ? found->get<std::string>() : std::string();
}

int64_t number_of(const Json& object, const char* key) {
  const auto found = object.find(key);
  return found != object.end() && found->is_number_integer() ? found->get<int64_t>() : 0;
}

// Числа версии: «v1.2.10» → 1, 2, 10. Хвост после чисел («-beta») не учитывается.
std::vector<int64_t> parts(std::string_view text) {
  if (!text.empty() && (text.front() == 'v' || text.front() == 'V')) text.remove_prefix(1);
  std::vector<int64_t> numbers;
  int64_t value = 0;
  bool digits = false;
  for (const char c : text) {
    if (c >= '0' && c <= '9') {
      value = std::min<int64_t>(value * 10 + (c - '0'), 1000000000);
      digits = true;
    } else if (c == '.' && digits) {
      numbers.push_back(value);
      value = 0;
      digits = false;
    } else {
      break;
    }
  }
  if (digits) numbers.push_back(value);
  return numbers;
}

// Имя репозитория попадает в адрес запроса: только «владелец/имя» из допустимых знаков.
bool valid_repository(const std::string& text) {
  const size_t slash = text.find('/');
  if (slash == std::string::npos || slash == 0 || slash + 1 == text.size() || text.find('/', slash + 1) != std::string::npos) return false;
  if (text.find("..") != std::string::npos || text.front() == '.' || text[slash + 1] == '.') return false;
  return std::all_of(text.begin(), text.end(), [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_' || c == '.' || c == '/';
  });
}

}  // namespace

std::string repository() { return VOT_REPOSITORY; }
std::string version() { return VOT_VERSION; }

bool newer(std::string_view latest, std::string_view current) {
  std::vector<int64_t> a = parts(latest), b = parts(current);
  if (a.empty()) return false;
  a.resize(std::max(a.size(), b.size()));
  b.resize(a.size());
  return a > b;
}

int normal_interval(int days) { return days == 3 || days == 7 || days == 30 ? days : 1; }

Checker::Checker(Options options, network::Transport& transport) : options_(std::move(options)), transport_(transport) {
  if (!options_.now) options_.now = [] { return int64_t(std::time(nullptr)); };
  if (!valid_repository(options_.repository)) options_.repository.clear();
}

bool Checker::due(int interval_days) {
  if (options_.repository.empty()) return false;
  std::lock_guard lock(mutex_);
  const auto saved = try_read_json(options_.layout.state() / "update.json");
  if (!saved || !saved->is_object()) return true;
  const int64_t now = options_.now();
  // После сбоя сети или лимита повтор назначен отдельно и срока между проверками не ждёт.
  if (const int64_t retry_at = number_of(*saved, "retryAt")) return now >= retry_at;
  return now >= number_of(*saved, "checkedAt") + normal_interval(interval_days) * kDay;
}

void Checker::check(CancelToken* cancel) {
  if (options_.repository.empty()) return;
  const int64_t now = options_.now();
  std::string latest, page, error;
  int64_t retry_at = 0;
  try {
    network::Request request;
    request.url = options_.github + "/repos/" + options_.repository + "/releases/latest";
    request.headers = {{"Accept", "application/vnd.github+json"}, {"User-Agent", "VOT"}, {"X-GitHub-Api-Version", "2022-11-28"}};
    request.max_response = 4 * 1024 * 1024;
    const network::Response reply = transport_.send(request, cancel);
    const Json body = reply.status == 200 ? Json::parse(reply.body, nullptr, false) : Json();
    const std::string tag = body.is_object() ? text_of(body, "tag_name") : std::string();
    if (reply.status == 429 || (reply.status == 403 && !reply.retry_after.empty())) {
      // Лимит GitHub: повтор откладывается на срок из ответа, но не меньше часа.
      retry_at = now + std::max<int64_t>(kRetry, std::atoll(reply.retry_after.c_str()));
      error = "GitHub ограничил число запросов. Проверка повторится позже.";
    } else if (reply.status == 404) {
      error = "У приложения пока нет опубликованных версий.";
    } else if (tag.empty() || tag.size() > 60 || parts(tag).empty()) {
      retry_at = now + kRetry;
      error = "GitHub ответил не так, как ожидалось (код " + std::to_string(reply.status) + ").";
    } else {
      latest = tag;
      // Адрес страницы приходит из ответа: открывается только страница на github.com.
      page = text_of(body, "html_url");
      if (page.rfind("https://github.com/", 0) != 0 || page.find_first_of(" \t\r\n\"'<>") != std::string::npos)
        page = "https://github.com/" + options_.repository + "/releases/latest";
    }
  } catch (const network::NetworkError&) {
    retry_at = now + kRetry;
    error = "Нет связи с GitHub. Проверка повторится позже.";
  }
  std::lock_guard lock(mutex_);
  Json saved = try_read_json(options_.layout.state() / "update.json").value_or(Json::object());
  if (!saved.is_object()) saved = Json::object();
  saved["checkedAt"] = now;
  saved["retryAt"] = retry_at;
  saved["error"] = error;
  // После сбоя прежние сведения о последней версии остаются.
  if (!latest.empty()) {
    saved["latest"] = latest;
    saved["page"] = page;
  }
  fs::create_directories(options_.layout.state());
  write_json_atomic(options_.layout.state() / "update.json", saved);
}

Status Checker::status() {
  Status status;
  status.current = options_.version;
  status.lines.push_back("Установлена версия " + status.current + ".");
  if (options_.repository.empty()) {
    status.lines.push_back("Адрес репозитория в этой сборке не задан.");
    return status;
  }
  std::lock_guard lock(mutex_);
  const auto saved = try_read_json(options_.layout.state() / "update.json");
  if (!saved || !saved->is_object()) {
    status.lines.push_back("Проверка ещё не выполнялась.");
    return status;
  }
  status.checked_at = number_of(*saved, "checkedAt");
  status.latest = text_of(*saved, "latest");
  status.page = text_of(*saved, "page");
  if (status.page.rfind("https://github.com/", 0) != 0) status.page = "https://github.com/" + options_.repository + "/releases/latest";
  status.available = newer(status.latest, status.current);
  if (status.available) status.lines.push_back("Доступна новая версия: " + status.latest + ".");
  else if (!status.latest.empty()) status.lines.push_back("Это последняя версия.");
  if (const std::string error = text_of(*saved, "error"); !error.empty()) status.lines.push_back(error);
  return status;
}

}  // namespace vot::updates
