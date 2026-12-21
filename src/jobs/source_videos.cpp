#include "source_videos.hpp"

#include <algorithm>
#include <utility>

#include "../results/results.hpp"

namespace vot::jobs {

namespace {

void find_videos(const fs::path& directory, const std::set<std::string>& excluded, const CancelToken& cancel,
                 std::vector<fs::path>& found) {
  cancel.check();
  for (const fs::directory_entry& entry : fs::directory_iterator(directory)) {
    const fs::file_status status = entry.symlink_status();  // не переходим по символическим ссылкам
    if (fs::is_directory(status)) {
      if (!excluded.count(path_key(entry.path()))) find_videos(entry.path(), excluded, cancel, found);
    } else if (fs::is_regular_file(status) && results::is_video_file(entry.path())) {
      found.push_back(entry.path());
    }
  }
}

}  // namespace

VideoSource::VideoSource(fs::path resolved) : path_(std::move(resolved)), folder_(fs::is_directory(path_)) {}

std::vector<fs::path> VideoSource::select(const fs::path& app_home, const fs::path& output,
                                          std::set<std::string> excluded, std::optional<uint64_t> limit,
                                          const CancelToken& cancel) const {
  // Фильтр расширений действует только при обходе папки.
  if (!folder_) return {path_};

  excluded.insert(path_key(app_home));
  excluded.insert(path_key(output));
  excluded.insert(path_key(path_ / results::default_output_name()));

  std::vector<fs::path> videos;
  find_videos(path_, excluded, cancel, videos);
  std::sort(videos.begin(), videos.end(),
            [](const fs::path& a, const fs::path& b) { return a.native() < b.native(); });
  if (limit && videos.size() > *limit) videos.resize(size_t(*limit));
  if (videos.empty()) throw Error("Видеофайлы не найдены.");
  return videos;
}

}  // namespace vot::jobs
