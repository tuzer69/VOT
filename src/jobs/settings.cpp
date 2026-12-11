#include "settings.hpp"

namespace vot::jobs {

namespace {

fs::path settings_file(const results::Layout& layout) { return layout.state() / "settings.json"; }

template <typename T>
void read(const Json& object, const char* key, T& target) {
  const auto it = object.find(key);
  if (it == object.end()) return;
  try {
    target = it->get<T>();
  } catch (const Json::exception&) {
    // Значение другого типа: остаётся значение по умолчанию.
  }
}

}  // namespace

Settings Settings::load(const results::Layout& layout) {
  Settings settings;
  const auto saved = try_read_json(settings_file(layout));
  if (!saved || !saved->is_object()) return settings;
  const Settings defaults;
  std::string voice = "live";
  read(*saved, "input", settings.input);
  read(*saved, "output", settings.output);
  read(*saved, "language", settings.language);
  read(*saved, "target", settings.target);
  read(*saved, "journalDir", settings.journal_dir);
  read(*saved, "cacheDir", settings.cache_dir);
  read(*saved, "uiLanguage", settings.ui_language);
  read(*saved, "voice", voice);
  read(*saved, "jobs", settings.jobs);
  read(*saved, "limit", settings.limit);
  read(*saved, "journal", settings.journal);
  read(*saved, "audioCache", settings.audio_cache);
  read(*saved, "checkUpdates", settings.check_updates);
  read(*saved, "updateInterval", settings.update_interval);
  read(*saved, "account", settings.account);
  read(*saved, "connection", settings.connection);
  read(*saved, "fallbackAccount", settings.fallback_account);
  read(*saved, "theme", settings.theme);
  if (settings.theme != "dark") settings.theme = "light";
  if (const auto it = saved->find("window"); it != saved->end() && it->is_array() && it->size() == 5) {
    for (const Json& value : *it)
      if (value.is_number_integer()) settings.window.push_back(value.get<int>());
    if (settings.window.size() != 5) settings.window.clear();
  }
  settings.voice = results::parse_voice(voice).value_or(defaults.voice);
  if (settings.jobs < 1 || settings.jobs > 12) settings.jobs = defaults.jobs;
  // Язык исходника в окне больше не выбирается: программа определяет его сама. Прежнее значение не используется.
  settings.language = defaults.language;
  if (!media::find_target(settings.target)) settings.target = defaults.target;
  if (settings.ui_language.empty() || settings.ui_language.size() > 8) settings.ui_language = defaults.ui_language;
  if (settings.connection != "direct" && settings.connection != "custom") settings.connection = defaults.connection;
  if (settings.update_interval != 3 && settings.update_interval != 7 && settings.update_interval != 30) settings.update_interval = 1;
  return settings;
}

void Settings::save(const results::Layout& layout) const {
  fs::create_directories(layout.state());
  write_json_atomic(settings_file(layout), Json{{"version", 1},
                                                 {"input", input},
                                                 {"output", output},
                                                 {"language", language},
                                                 {"target", target},
                                                 {"journalDir", journal_dir},
                                                 {"cacheDir", cache_dir},
                                                 {"uiLanguage", ui_language},
                                                 {"voice", results::voice_name(voice)},
                                                 {"jobs", jobs},
                                                 {"limit", limit},
                                                 {"journal", journal},
                                                 {"audioCache", audio_cache},
                                                 {"checkUpdates", check_updates},
                                                 {"updateInterval", update_interval},
                                                 {"account", account},
                                                 {"connection", connection},
                                                 {"fallbackAccount", fallback_account},
                                                 {"theme", theme},
                                                 {"window", window}});
}

fs::path Settings::journal_directory(const results::Layout& layout) const {
  return journal_dir.empty() ? layout.state() / "logs" : fs::absolute(from_utf8(journal_dir));
}

fs::path Settings::cache_directory(const results::Layout& layout) const {
  return cache_dir.empty() ? layout.state() / "cache" : fs::absolute(from_utf8(cache_dir));
}

BatchRequest Settings::request() const {
  BatchRequest request;
  request.input = from_utf8(input);
  if (!output.empty()) request.output = from_utf8(output);
  request.language = language;
  request.target = target;
  request.voice = voice;
  request.jobs = jobs;
  if (limit) request.limit = limit;
  request.account = account;
  return request;
}

}  // namespace vot::jobs
