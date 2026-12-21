// Файлы управления подменой cloudflared в каталоге текущего прогона.
#pragma once

#include <cstdlib>
#include <filesystem>
#include <string>

namespace vot::testing {

inline std::filesystem::path signal_file(const char* kind) {
  namespace fs = std::filesystem;
#ifdef _WIN32
  const auto* directory = _wgetenv(L"VOT_TEST_RUN_DIR");
#else
  const auto* directory = std::getenv("VOT_TEST_RUN_DIR");
#endif
  const fs::path root = directory && *directory ? fs::path(directory) : fs::temp_directory_path();
  return root / (std::string("vot-fake-cloudflared.") + kind);
}

}  // namespace vot::testing
