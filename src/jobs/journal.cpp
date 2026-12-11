#include "journal.hpp"

#include <fstream>
#include <set>

namespace vot::jobs {

Journal::Journal(fs::path directory) : directory_(std::move(directory)) {}

void Journal::set_enabled(bool enabled) { enabled_.store(enabled); }

void Journal::set_directory(fs::path directory) {
  std::lock_guard lock(mutex_);
  directory_ = std::move(directory);
}

void Journal::write(std::string_view event, const Json& fields) {
  if (!enabled()) return;
  // Коды входа, токены, заголовки, адреса туннеля и пароль прокси сюда не попадают:
  // поля вне списка отбрасываются, а в текстах адреса заменяются.
  static const std::set<std::string> allowed{"file", "status", "error", "message", "state", "voice",  "jobs",
                                             "total", "done",  "verified", "failed", "stopped", "audio", "track"};
  Json line = {{"time", iso_now()}, {"event", std::string(event)}};
  if (fields.is_object())
    for (const auto& [key, value] : fields.items()) {
      if (!allowed.count(key)) continue;
      if (value.is_string()) line[key] = mask_secrets(value.get<std::string>());
      else if (value.is_number() || value.is_boolean()) line[key] = value;
    }
  std::lock_guard lock(mutex_);
  std::error_code error;
  fs::create_directories(directory_, error);
  std::ofstream out(directory_ / ("journal-" + iso_now().substr(0, 10) + ".jsonl"), std::ios::binary | std::ios::app);
  out << line.dump() << '\n';
}

}  // namespace vot::jobs
