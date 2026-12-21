// Общая подготовка заявок и наблюдение за выполнением партии.
#pragma once

#include <memory>

#include "support.hpp"

namespace vot::testing {

using jobs::Batch;
using jobs::BatchRequest;
using results::Voice;

inline BatchRequest request(const fs::path& input, std::optional<fs::path> output = std::nullopt, Voice voice = Voice::live) {
  BatchRequest r;
  r.input = input;
  r.output = std::move(output);
  r.voice = voice;
  return r;
}

// Запускает партию до конца и возвращает наблюдения.
inline std::unique_ptr<Recorder> run(const Layout& layout, const BatchRequest& r, jobs::Journal* journal = nullptr) {
  auto recorder = std::make_unique<Recorder>();
  Batch batch(layout, r, *recorder, journal);
  batch.start();
  batch.wait();
  return recorder;
}

inline std::vector<std::string> names_in(const fs::path& directory) {
  std::vector<std::string> names;
  if (fs::exists(directory))
    for (const auto& entry : fs::recursive_directory_iterator(directory)) names.push_back(to_utf8(entry.path().filename()));
  return names;
}

inline bool has_temporary_video(const fs::path& directory) {
  for (const std::string& name : names_in(directory))
    if (contains(name, ".tmp")) return true;
  return false;
}

}  // namespace vot::testing
