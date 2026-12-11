#include "results.hpp"

#include <algorithm>
#include <cstdlib>

namespace vot::results {

namespace {

const std::set<std::string> kPublishedExtensions{".mp4", ".mov", ".mkv"};

std::string string_field(const Json& object, const char* key) {
  if (!object.is_object()) return {};
  const auto it = object.find(key);
  return it != object.end() && it->is_string() ? it->get<std::string>() : std::string();
}

bool has_string(const Json& object, const char* key) {
  return object.is_object() && object.contains(key) && object[key].is_string();
}

fs::path receipts_directory(const Layout& layout, Voice voice) {
  return layout.state() / "receipts" / voice_name(voice);
}

// Имя квитанции. Хеши в имени сокращены до 128 бит, чтобы путь укладывался в MAX_PATH;
// полные хеши лежат внутри файла и сверяются при чтении.
std::string receipt_name(const std::string& source_hash, const std::string& language, const std::string& output_hash) {
  return source_hash.substr(0, 32) + "-" + language + "-" + output_hash.substr(0, 32) + ".json";
}

// Языки квитанции одной строкой. Для русского перевода — прежний вид (только язык исходника),
// поэтому квитанции, выданные до появления выбора языка, остаются действительными.
std::string language_pair(const std::string& language, const std::string& target) {
  return target == "ru" ? language : language + "." + target;
}

}  // namespace

bool is_video_file(const fs::path& file) {
  static const std::set<std::string> extensions{".mp4", ".m4v", ".mkv", ".mov", ".webm", ".avi", ".wmv",
                                                ".flv", ".ts",  ".m2ts", ".mts", ".mpg",  ".mpeg", ".ogv",
                                                ".3gp", ".vob", ".asf", ".mxf", ".f4v"};
  return extensions.count(platform::lower(to_utf8(file.extension()))) != 0;
}

bool keeps_container(const fs::path& file) {
  return kPublishedExtensions.count(platform::lower(to_utf8(file.extension()))) != 0;
}

std::string voice_name(Voice voice) { return voice == Voice::live ? "live" : "standard"; }

std::optional<Voice> parse_voice(std::string_view name) {
  if (name == "live") return Voice::live;
  if (name == "standard") return Voice::standard;
  return std::nullopt;
}

media::Tools Layout::tools() const {
  media::Tools tools{bin / platform::tool_name("ffmpeg"), bin / platform::tool_name("ffprobe")};
  // Вне Windows-поставки (сборка для тестов) инструменты берутся из PATH.
  if (!platform::case_insensitive_paths() && !fs::exists(tools.ffmpeg)) tools = {"ffmpeg", "ffprobe"};
  return tools;
}

Layout Layout::discover() {
  fs::path home = platform::executable_dir();
  if (const std::string given = platform::environment("VOT_HOME"); !given.empty()) home = fs::absolute(from_utf8(given));
  const std::string tools = platform::environment("VOT_BIN");
  return {home, tools.empty() ? home / "bin" : fs::absolute(from_utf8(tools))};
}

void write_receipt(const Layout& layout, const Receipt& receipt) {
  const fs::path directory = receipts_directory(layout, receipt.voice);
  fs::create_directories(directory);
  const std::string pair = language_pair(receipt.language, receipt.target);
  Json value = {{"version", 1},
                {"sourceHash", receipt.source_hash},
                {"language", pair},
                {"target", receipt.target},
                {"outputHash", receipt.output_hash},
                {"voice", voice_name(receipt.voice)},
                {"seconds", receipt.seconds},
                {"audio", receipt.audio},
                {"confirmedLiveTracks", receipt.confirmed_live_tracks},
                {"created", iso_now()}};
  write_json_atomic(directory / receipt_name(receipt.source_hash, pair, receipt.output_hash), value);
}

void confirm_existing(const Layout& layout, Voice voice, const std::string& source_hash, const std::string& source_language,
                      const std::string& output_hash, int expected_live_tracks, const std::string& target) {
  const std::string language = language_pair(source_language, target);
  std::vector<fs::path> candidates{receipts_directory(layout, voice) / receipt_name(source_hash, language, output_hash)};
  // Язык исходника программа определяет сама (auto). Результаты, полученные с явно заданным языком дорожек
  // без метки (консоль, --lang), остаются своими: для того же исходника, результата и языка перевода подходит
  // квитанция с любым языком исходника.
  const bool any_source = source_language == "auto";
  const std::string head = source_hash.substr(0, 32) + "-", tail = "-" + output_hash.substr(0, 32) + ".json";
  const auto same_files = [&](Voice of) {
    std::vector<fs::path> found;
    std::error_code error;
    for (fs::directory_iterator it(receipts_directory(layout, of), error), end; !error && it != end; it.increment(error)) {
      const std::string name = to_utf8(it->path().filename());
      if (name.size() > head.size() + tail.size() && name.rfind(head, 0) == 0 &&
          name.compare(name.size() - tail.size(), tail.size(), tail) == 0)
        found.push_back(it->path());
    }
    return found;
  };
  if (any_source)
    for (const fs::path& file : same_files(voice)) candidates.push_back(file);
  bool live_refused = false;
  for (const fs::path& file : candidates) {
    const auto receipt = try_read_json(file);
    if (!receipt || string_field(*receipt, "outputHash") != output_hash || string_field(*receipt, "sourceHash") != source_hash) continue;
    if ((!any_source && string_field(*receipt, "language") != language) ||
        (receipt->contains("target") ? string_field(*receipt, "target") : std::string("ru")) != target)
      continue;
    if (voice == Voice::live) {
      const auto confirmed = receipt->find("confirmedLiveTracks");
      if (string_field(*receipt, "voice") != "live" || confirmed == receipt->end() || !confirmed->is_number() ||
          confirmed->get<double>() != expected_live_tracks) {
        // Среди квитанций с другим языком исходника может найтись подходящая: отказ откладывается до конца перебора.
        if (!any_source) throw Error("Нет подтверждения режима Live Voice для готового файла.");
        live_refused = true;
        continue;
      }
    }
    return;
  }
  if (live_refused) throw Error("Нет подтверждения режима Live Voice для готового файла.");
  // Папка результата одна на все режимы: готовый перевод того же видео с другой озвучкой или на другой язык
  // называется прямо, а не «чужим файлом».
  for (const Voice other : {Voice::live, Voice::standard})
    for (const fs::path& file : same_files(other)) {
      const auto receipt = try_read_json(file);
      if (receipt && string_field(*receipt, "outputHash") == output_hash && string_field(*receipt, "sourceHash") == source_hash)
        throw Error("В папке результата уже лежит перевод этого видео с другой озвучкой или на другой язык. "
                    "Выберите другую папку результата или уберите готовый файл.");
    }
  throw Error("Выходной файл существует и не совпадает с записью о завершении.");
}

std::string default_output_name() { return "VOT"; }

std::string folder_key(const fs::path& output) { return sha256_hex(platform::lower(to_utf8(output))); }

std::set<std::string> previous_destinations(const Layout& layout) {
  std::set<std::string> found;
  for (const fs::path& directory : {layout.state() / "reports"}) {
    std::error_code error;
    for (fs::directory_iterator it(directory, error), end; !error && it != end; it.increment(error)) {
      const std::string name = to_utf8(it->path().filename());
      if (name.rfind("report-", 0) != 0 || it->path().extension() != ".json") continue;
      const auto report = try_read_json(it->path());
      if (!report || !has_string(*report, "input")) continue;
      if (const auto flag = report->find("outputContainsSources"); flag != report->end() && flag->is_boolean() && flag->get<bool>())
        continue;
      const fs::path input = from_utf8(string_field(*report, "input"));
      const fs::path root = has_string(*report, "inputRoot") ? from_utf8(string_field(*report, "inputRoot"))
                            : is_video_file(input) ? input.parent_path()
                                                   : input;
      const fs::path destination =
          has_string(*report, "output")
              ? from_utf8(string_field(*report, "output"))
              : root / default_output_name();
      if (is_inside(destination, root) || is_inside(destination, layout.home) || destination == destination.root_path())
        continue;
      found.insert(path_key(fs::absolute(destination)));
      if (has_string(*report, "outputFromApp"))
        found.insert(path_key(fs::absolute(layout.home / from_utf8(string_field(*report, "outputFromApp")))));
    }
  }
  return found;
}

Staging::Staging(const Layout& layout, fs::path output) : output_(std::move(output)) {
  const std::string key = folder_key(output_);
  work_ = layout.state() / "runs" / key;
  fs::create_directories(work_);
}

void Staging::recover_directory(const fs::path& directory) {
  std::error_code error;
  std::vector<fs::path> records;
  for (fs::directory_iterator it(directory, error), end; !error && it != end; it.increment(error))
    if (it->is_regular_file(error) && it->path().extension() == ".stage" && is_uuid(to_utf8(it->path().stem())))
      records.push_back(it->path());
  for (const fs::path& record : records) {
    std::error_code ignored;
    std::string relative;
    try {
      relative = read_text(record);
    } catch (const Error&) {
      continue;
    }
    const fs::path rel = from_utf8(relative);
    const fs::path temp = (output_ / rel).lexically_normal();
    const std::string expected = "." + to_utf8(record.stem()) + ".tmp";
    // Удаляется только файл с именем этой записи внутри папки результата.
    bool ours = !rel.is_absolute() && !rel.has_root_name() && to_utf8(temp.stem()) == expected &&
                keeps_container(temp);
    if (ours) {
      try {
        ours = is_inside(output_, platform::physical_path(temp.parent_path()));
      } catch (const Error&) {
        ours = false;
      }
    }
    if (ours) fs::remove(temp, ignored);
    fs::remove(record, ignored);
  }
}

void Staging::recover() {
  recover_directory(work_);
}

Staging::Slot Staging::begin(const fs::path& target) {
  const std::string id = new_uuid();
  Slot slot;
  slot.temp = target.parent_path() / from_utf8("." + id + ".tmp" + to_utf8(target.extension()));
  slot.record = work_ / (id + ".stage");
  write_text_new(slot.record, to_utf8(slot.temp.lexically_relative(output_)));
  return slot;
}

void Staging::end(const Slot& slot) noexcept {
  std::error_code ignored;
  fs::remove(slot.temp, ignored);
  fs::remove(slot.record, ignored);
}

void Staging::close() noexcept { platform::remove_tree(work_); }

Report::Report(const Layout& layout, Json header) : data_(std::move(header)) {
  const fs::path directory = layout.state() / "reports";
  fs::create_directories(directory);
  std::string stamp = iso_now();
  std::replace(stamp.begin(), stamp.end(), ':', '-');
  file_ = directory / ("report-" + stamp + "-" + new_uuid().substr(0, 8) + ".json");
  data_["items"] = Json::array();
  save();
}

void Report::save() { write_json_atomic(file_, data_); }

void Report::add(Json item) {
  std::lock_guard lock(mutex_);
  data_["items"].push_back(std::move(item));
  save();
}

void Report::finish(bool stopped, const Json& extra) {
  std::lock_guard lock(mutex_);
  if (extra.is_object())
    for (const auto& [key, value] : extra.items()) data_[key] = value;
  data_["finished"] = iso_now();
  if (stopped) data_["stopped"] = true;
  save();
}

}  // namespace vot::results
