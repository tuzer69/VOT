// Отбор и выполнение тестов, вывод в консоль и отчёт для run_tests.py.
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <mutex>
#include <thread>

#include "support.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace vot;
using namespace vot::testing;

namespace {

enum class Outcome { passed, failed, skipped };
constexpr std::array labels{"ok  ", "FAIL", "skip"};
constexpr std::array statuses{"passed", "failed", "skipped"};

}  // namespace
#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
  std::vector<std::string> args;
  for (int i = 1; i < argc; i++) args.push_back(to_utf8(fs::path(argv[i])));
#else
int main(int argc, char** argv) {
  std::vector<std::string> args(argv + 1, argv + argc);
#endif
  std::string filter;
  fs::path report_path;
  bool list_tests = false;
  for (size_t i = 0; i < args.size(); i++) {
    if (args[i] == "--bin" && i + 1 < args.size()) real_bin = fs::absolute(from_utf8(args[++i]));
    else if (args[i] == "--report" && i + 1 < args.size()) report_path = from_utf8(args[++i]);
    else if (args[i] == "--filter" && i + 1 < args.size()) filter = args[++i];
    else if (args[i] == "--list-tests") list_tests = true;
    else filter = args[i];
  }
#ifdef _WIN32
  SetConsoleOutputCP(CP_UTF8);  // сообщения — UTF-8; иначе консоль покажет их в своей кодировке
#endif
  std::vector<const Test*> selected;
  for (const Test& test : tests()) {
    if (contains(test.name, filter)) selected.push_back(&test);
  }
  if (list_tests) {
    for (const Test* test : selected) std::cout << test->name << '\n';
    return 0;
  }
  if (platform::case_insensitive_paths()) {
    const auto has_tools = [](const fs::path& directory) {
      return fs::exists(directory / platform::tool_name("ffmpeg")) && fs::exists(directory / platform::tool_name("ffprobe"));
    };
    if (!real_bin.empty() && !has_tools(real_bin)) {
      std::cout << "В " << to_utf8(real_bin) << " нет ffmpeg и ffprobe; ищу bin рядом с приложением." << std::endl;
      real_bin.clear();
    }
    if (real_bin.empty()) real_bin = Layout::discover().bin;
    if (!has_tools(real_bin)) {
      std::cout << "Не найдены ffmpeg и ffprobe в " << to_utf8(real_bin)
                << ". Укажите каталог: vot-tests --bin <путь к папке bin>." << std::endl;
      return 2;
    }
    std::cout << "FFmpeg: " << to_utf8(real_bin) << std::endl;
  }
  // Имя печатается до запуска теста, чтобы было видно, что выполняется сейчас.
  // Сторож прерывает прогон, если тест не завершился за отведённое время: бесконечного ожидания не бывает.
  using Clock = std::chrono::steady_clock;
  const auto limit = std::chrono::seconds(300);
  std::mutex watch_mutex;
  std::condition_variable watch_wake;
  std::string current;
  Clock::time_point started;
  bool finished = false;
  std::thread watchdog([&] {
    std::unique_lock lock(watch_mutex);
    while (!finished) {
      if (current.empty()) {
        watch_wake.wait(lock);
      } else if (watch_wake.wait_until(lock, started + limit) == std::cv_status::timeout && !current.empty() &&
                 Clock::now() >= started + limit) {
        std::cout << "\nЗАВИС " << current << ": не завершился за " << limit.count() << " с, прогон прерван." << std::endl;
        std::_Exit(3);
      }
    }
  });
  const auto mark = [&](const std::string& name) {
    {
      std::lock_guard lock(watch_mutex);
      current = name;
      started = Clock::now();
    }
    watch_wake.notify_all();
  };
  const auto all_started = Clock::now();
  std::array<int, 3> counts{};
  Json results = Json::array();
  for (const Test* test : selected) {
    std::cout << "...  " << test->name << std::flush;
    mark(test->name);
    const auto test_started = Clock::now();
    Outcome outcome = Outcome::passed;
    std::string detail;
    try {
      test->body();
    } catch (const Skipped& reason) {
      outcome = Outcome::skipped;
      detail = reason.what();
    } catch (const std::exception& failure) {
      outcome = Outcome::failed;
      detail = failure.what();
    }
    mark("");
    const auto index = static_cast<size_t>(outcome);
    ++counts[index];
    if (!report_path.empty()) results.push_back({{"name", test->name}, {"status", statuses[index]}});
    char spent[32];
    std::snprintf(spent, sizeof spent, "%.1f", std::chrono::duration<double>(Clock::now() - test_started).count());
    std::cout << "\r" << labels[index] << " " << test->name << "  (" << spent << " с)" << std::endl;
    if (!detail.empty()) std::cout << "     " << detail << std::endl;
  }
  {
    std::lock_guard lock(watch_mutex);
    finished = true;
  }
  watch_wake.notify_all();
  watchdog.join();
  char total[32];
  std::snprintf(total, sizeof total, "%.0f", std::chrono::duration<double>(Clock::now() - all_started).count());
  const auto [passed, failed, skipped] = counts;
  std::cout << passed << " passed, " << failed << " failed, " << skipped << " skipped, " << total << " с" << std::endl;
  if (!report_path.empty()) {
    // Отчёт для run_tests.py не зависит от строк и оформления в консоли.
    std::ofstream report(report_path, std::ios::binary);
    const Json totals{{"passed", passed}, {"failed", failed}, {"skipped", skipped}};
    report << Json{{"counts", totals}, {"results", std::move(results)}}.dump() << '\n';
    report.close();
    if (!report) {
      std::cerr << "Не удалось записать отчёт vot-tests в " << to_utf8(report_path) << '\n';
      return 1;
    }
  }
  return failed ? 1 : 0;
}
