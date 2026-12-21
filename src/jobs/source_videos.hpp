#pragma once

#include <set>

#include "../core/core.hpp"

namespace vot::jobs {

// Источник партии. Вид источника определяем один раз, до проверки папки результата.
class VideoSource {
 public:
  explicit VideoSource(fs::path resolved);
  const fs::path& path() const { return path_; }
  fs::path root() const { return folder_ ? path_ : path_.parent_path(); }

  // После блокировки папки результата. В excluded передаются ключи прежних папок результата.
  // Лимит применяем в порядке путей. Пустая подборка — ошибка, отмена обхода бросает Cancelled.
  std::vector<fs::path> select(const fs::path& app_home, const fs::path& output,
                               std::set<std::string> excluded, std::optional<uint64_t> limit,
                               const CancelToken& cancel) const;

 private:
  fs::path path_;
  bool folder_;
};

}  // namespace vot::jobs
