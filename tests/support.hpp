// Общее для проверок с настоящим FFmpeg: временная поставка и наблюдатель партии.
#pragma once

#include <functional>
#include <mutex>

#include "../src/jobs/batch.hpp"
#include "harness.hpp"

namespace vot::testing {

using jobs::BatchState;
using results::Layout;

inline fs::path real_bin;  // каталог с ffmpeg и ffprobe; пусто — из PATH

// Временная поставка: свой каталог приложения с пустым состоянием и настоящими инструментами.
struct Fixture {
  fs::path root;
  Layout layout;
  Fixture() {
    root = fs::temp_directory_path() / from_utf8("vot-т-" + new_uuid().substr(0, 8));
    fs::create_directories(root / "app");
    root = platform::physical_path(root);
    layout = Layout{root / "app", real_bin.empty() ? root / "app" / "bin" : real_bin};
  }
  ~Fixture() { platform::remove_tree(root); }
  void ffmpeg(std::vector<std::string> args) const {
    args.insert(args.begin(), {"-v", "error", "-y"});
    const auto result = platform::run(layout.tools().ffmpeg, args, nullptr);
    if (result.exit_code) throw Failure("ffmpeg: " + result.err);
  }
  // Секундное видео с одной звуковой дорожкой на указанном языке.
  void video(const fs::path& file, const std::string& language = "rus") const {
    fs::create_directories(file.parent_path());
    ffmpeg({"-f", "lavfi", "-i", "color=s=64x64:d=1", "-f", "lavfi", "-i", "sine=duration=1", "-metadata:s:a:0",
            "language=" + language, "-c:a", "aac", "-c:v", "libx264", to_utf8(file)});
  }
};

struct Recorder : jobs::BatchObserver {
  std::mutex mutex;
  jobs::Plan plan;
  std::vector<jobs::ItemResult> items;
  std::vector<size_t> started;
  std::vector<BatchState> states;
  jobs::Summary summary;
  std::function<void(size_t, const jobs::ItemResult&)> on_finished;
  std::function<void(size_t, const std::string&)> on_note;

  void planned(const jobs::Plan& p) override { plan = p; }
  void item_started(size_t index) override {
    std::lock_guard lock(mutex);
    started.push_back(index);
  }
  void item_note(size_t index, const std::string& message) override {
    if (on_note) on_note(index, message);
  }
  void item_finished(size_t index, const jobs::ItemResult& item, int) override {
    {
      std::lock_guard lock(mutex);
      items.push_back(item);
    }
    if (on_finished) on_finished(index, item);
  }
  void state_changed(BatchState state) override {
    std::lock_guard lock(mutex);
    states.push_back(state);
  }
  void finished(const jobs::Summary& s) override { summary = s; }
  size_t started_count() {
    std::lock_guard lock(mutex);
    return started.size();
  }
  std::string status_of(const std::string& file) {
    for (const auto& item : items)
      if (item.file == file) return item.status == "error" ? "error: " + item.error : item.status;
    return "нет записи";
  }
};

}  // namespace vot::testing
