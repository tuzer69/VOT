#include "media.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iterator>

#include "../core/platform.hpp"

namespace vot::media {

namespace {

const Json kNull;

const Json& field(const Json& object, const char* key) {
  if (!object.is_object()) return kNull;
  const auto it = object.find(key);
  return it == object.end() ? kNull : *it;
}

std::string text(const Json& object, const char* key) {
  const Json& value = field(object, key);
  return value.is_string() ? value.get<std::string>() : std::string();
}

// Number(x || 0): отсутствующее значение считается нулём.
double number_or_zero(const Json& object, const char* key) {
  const Json& value = field(object, key);
  if (value.is_null() || (value.is_string() && value.get<std::string>().empty())) return 0;
  return number(object, key);
}

std::string ascii_lower(std::string value) {
  for (char& c : value)
    if (c >= 'A' && c <= 'Z') c = char(c + 32);
  return value;
}

std::string decimal(double value) {
  // Как String(number) в JS для значений длительности: кратчайшая запись без экспоненты.
  char buffer[64];
  std::snprintf(buffer, sizeof buffer, "%.6f", value);
  std::string out = buffer;
  out.erase(out.find_last_not_of('0') + 1);
  if (!out.empty() && out.back() == '.') out.pop_back();
  return out;
}

void ffmpeg(const Tools& tools, std::vector<std::string> args, CancelToken* cancel) {
  std::vector<std::string> full{"-nostdin", "-hide_banner", "-loglevel", "error", "-y"};
  full.insert(full.end(), std::make_move_iterator(args.begin()), std::make_move_iterator(args.end()));
  const auto result = platform::run(tools.ffmpeg, full, cancel);
  if (result.exit_code == 0) return;
  std::string tail = result.err;
  while (!tail.empty() && (tail.back() == '\n' || tail.back() == '\r' || tail.back() == ' ')) tail.pop_back();
  throw Error("FFmpeg: " + (tail.empty() ? std::to_string(result.exit_code) : tail));
}

}  // namespace

double number(const Json& object, const char* key) {
  const Json& value = field(object, key);
  if (value.is_number()) return value.get<double>();
  if (!value.is_string()) return std::nan("");
  const std::string raw = value.get<std::string>();
  char* end = nullptr;
  const double parsed = std::strtod(raw.c_str(), &end);
  return end == raw.c_str() || *end ? std::nan("") : parsed;
}

double duration_seconds(const Json& info) { return number(field(info, "format"), "duration"); }

bool is_audio(const Json& stream) { return text(stream, "codec_type") == "audio"; }

bool is_picture_track(const Json& stream) {
  if (text(stream, "codec_type") != "video") return false;
  const Json& attached = field(field(stream, "disposition"), "attached_pic");
  return !(attached.is_number() && attached.get<double>() != 0);
}

const std::vector<Target>& targets() {
  static const std::vector<Target> all{{"ru", "rus", "Русская озвучка"},
                                       {"en", "eng", "English voice-over"},
                                       {"kk", "kaz", "Қазақша дыбыстау"}};
  return all;
}

const Target* find_target(std::string_view code) {
  for (const Target& target : targets())
    if (code == target.code) return &target;
  return nullptr;
}

bool speaks(const Json& stream, std::string_view target) {
  const Target* wanted = find_target(target);
  if (!wanted) return false;
  const std::string language = ascii_lower(text(field(stream, "tags"), "language"));
  return language == wanted->tag || language == wanted->code;
}

bool is_russian(const Json& stream) { return speaks(stream, "ru"); }

std::string source_language(const Json& stream, const std::string& fallback) {
  static const std::map<std::string, std::string> known{
      {"eng", "en"}, {"deu", "de"}, {"ger", "de"}, {"fra", "fr"}, {"fre", "fr"}, {"spa", "es"}, {"ita", "it"},
      {"por", "pt"}, {"zho", "zh"}, {"chi", "zh"}, {"jpn", "ja"}, {"kor", "ko"}, {"ara", "ar"}, {"hin", "hi"},
      {"tur", "tr"}, {"vie", "vi"}, {"ind", "id"}, {"kaz", "kk"}, {"ukr", "uk"}};
  const std::string tag = ascii_lower(text(field(stream, "tags"), "language"));
  if (const auto it = known.find(tag); it != known.end()) return it->second;
  return tag.size() == 2 ? tag : fallback;
}

Json probe(const Tools& tools, const fs::path& file, CancelToken* cancel) {
  const auto result = platform::run(
      tools.ffprobe, {"-v", "error", "-show_streams", "-show_format", "-show_chapters", "-of", "json", to_utf8(file)},
      cancel);
  Json info = result.exit_code == 0 ? Json::parse(result.out, nullptr, false) : Json();
  if (!info.is_object() || !field(info, "streams").is_array() || !field(info, "format").is_object())
    throw Error("FFprobe не смог прочитать файл" + (result.err.empty() ? std::string(".") : ": " + result.err));
  return info;
}

void check_dub(const Tools& tools, const fs::path& file, double seconds, CancelToken* cancel) {
  const Json info = probe(tools, file, cancel);
  const double duration = duration_seconds(info);
  bool audio = false;
  for (const Json& stream : info["streams"]) audio = audio || is_audio(stream);
  if (!audio || !(duration > 0) || std::abs(duration - seconds) > 2)
    throw Error("Длительность озвучки " + decimal(duration) + " с, исходника " + decimal(seconds) +
                " с. Нужна проверка.");
  ffmpeg(tools, {"-xerror", "-i", to_utf8(file), "-map", "0:a:0", "-f", "null", "-"}, cancel);
}

void mux(const Tools& tools, const fs::path& source, const Json& info, const std::map<int, fs::path>& dubs,
         const fs::path& target, CancelToken* cancel, std::string_view language) {
  const Target* voice = find_target(language);
  if (!voice) throw Error("Сервис не озвучивает на языке «" + std::string(language) + "».");
  const std::string voice_title = voice->title;
  const std::string duration = text(field(info, "format"), "duration");
  std::vector<std::string> args{"-copyts", "-start_at_zero", "-i", to_utf8(source)};
  // Порядок входов совпадает с порядком потоков исходника.
  for (const Json& stream : info["streams"]) {
    const int index = stream.at("index").get<int>();
    if (dubs.count(index)) {
      args.insert(args.end(), {"-i", to_utf8(dubs.at(index))});
    }
  }
  args.insert(args.end(), {"-map_metadata", "0", "-map_chapters", "0", "-c", "copy"});
  int audio = 0, input = 1;
  for (const Json& stream : info["streams"]) {
    const int index = stream.at("index").get<int>();
    if (!dubs.count(index)) {
      args.insert(args.end(), {"-map", "0:" + std::to_string(index)});
    } else {
      const std::string spec = ":a:" + std::to_string(audio);
      const std::string title = text(field(stream, "tags"), "title");
      std::string disposition;
      if (const Json& flags = field(stream, "disposition"); flags.is_object())
        for (const auto& [name, value] : flags.items())
          if (value.is_number() && value.get<double>() == 1) disposition += (disposition.empty() ? "" : "+") + name;
      args.insert(args.end(),
                  {"-map", std::to_string(input++) + ":a:0", "-c" + spec, "aac", "-b" + spec, "112k", "-filter" + spec,
                   "asetpts=PTS-STARTPTS,apad,atrim=duration=" + duration, "-metadata:s" + spec,
                   std::string("language=") + voice->tag, "-metadata:s" + spec,
                   "title=" + (title.empty() ? voice_title : voice_title + " — " + title),
                   "-disposition" + spec, disposition.empty() ? "0" : disposition});
    }
    if (is_audio(stream)) audio++;
  }
  const std::string extension = ascii_lower(to_utf8(target.extension()));
  if (extension == ".mp4" || extension == ".mov") args.insert(args.end(), {"-movflags", "+faststart"});
  args.push_back(to_utf8(target));
  ffmpeg(tools, std::move(args), cancel);
}

void verify(const Tools& tools, const Json& source_info, const fs::path& file, CancelToken* cancel, std::string_view language) {
  const Json out = probe(tools, file, cancel);
  const Json& original = source_info["streams"];
  const Json& produced = out["streams"];
  const Json& source_format = field(source_info, "format");
  const Json& out_format = field(out, "format");
  if (produced.size() != original.size()) throw Error("Изменилось число потоков.");
  for (size_t i = 0; i < original.size(); i++) {
    const Json& s = original[i];
    const Json& t = produced[i];
    const std::string type = text(s, "codec_type");
    if (text(t, "codec_type") != type) throw Error("Изменился порядок потоков.");
    if (type == "audio" && !speaks(t, language)) throw Error("У звуковой дорожки нет метки языка перевода.");
    if (type == "video") {
      const Json& frames_s = field(s, "nb_frames");
      const Json& frames_t = field(t, "nb_frames");
      if (field(s, "codec_name") != field(t, "codec_name") || field(s, "width") != field(t, "width") ||
          field(s, "height") != field(t, "height") || (!frames_s.is_null() && !frames_t.is_null() && frames_s != frames_t))
        throw Error("Изменился видеопоток.");
      const double source_start = number(s, "start_time") - number_or_zero(source_format, "start_time");
      const double output_start = number(t, "start_time") - number_or_zero(out_format, "start_time");
      if (std::abs(source_start - output_start) > .10 || std::abs(number(s, "duration") - number(t, "duration")) > .10)
        throw Error("Изменилась временная шкала видео.");
    }
    if (type == "audio" && !speaks(s, language)) {
      if (std::abs(number(t, "start_time") - number_or_zero(out_format, "start_time")) > .10)
        throw Error("Изменилось начало дорожки озвучки.");
      if (!field(t, "duration").is_null() && std::abs(number(t, "duration") - number(source_format, "duration")) > .15)
        throw Error("Неверная длина звука.");
    }
  }
  if (std::abs(number(source_format, "duration") - number(out_format, "duration")) > .15)
    throw Error("Неверная длина результата.");
}

void prepare(const Tools& tools, const fs::path& source, const Json& stream, const Json& info, const fs::path& target,
             CancelToken* cancel) {
  const Json& format = field(info, "format");
  const long long offset_ms = std::llround(1000 * (number_or_zero(stream, "start_time") - number_or_zero(format, "start_time")));
  std::string align;
  if (offset_ms > 0) align = ",adelay=" + std::to_string(offset_ms) + ":all=1";
  if (offset_ms < 0) align = ",atrim=start=" + decimal(double(-offset_ms) / 1000) + ",asetpts=PTS-STARTPTS";
  ffmpeg(tools,
         {"-i", to_utf8(source), "-f", "lavfi", "-i", "color=black:s=128x72:r=10", "-map", "1:v:0", "-map",
          "0:" + std::to_string(stream.at("index").get<int>()), "-map_metadata", "-1", "-map_chapters", "-1", "-af",
          "asetpts=PTS-STARTPTS,aresample=async=1:first_pts=0" + align + ",apad", "-c:v", "libx264", "-preset", "ultrafast",
          "-threads:v", "1", "-c:a", "aac", "-ac", "1", "-ar", "24000", "-b:a", "40k", "-t", text(format, "duration"),
          "-movflags", "+faststart", to_utf8(target)},
         cancel);
}

std::vector<double> choose_cuts(const std::vector<Pause>& pauses, double seconds) {
  const int count = int(std::ceil(seconds / 520));
  std::vector<double> cuts{0};
  for (int i = 1; i < count; i++) {
    const double ideal = seconds * i / count;
    double point = ideal, best = 0;
    bool found = false;
    for (const Pause& pause : pauses) {
      if (!(std::abs(pause.middle - ideal) < 70)) continue;
      // Чем ближе пауза к ровной границе и чем она длиннее (до 3 с), тем лучше.
      const double score = std::abs(pause.middle - ideal) - 8 * std::min(3.0, pause.duration);
      if (!found || score < best) {
        found = true;
        best = score;
        point = pause.middle;
      }
    }
    cuts.push_back(std::round(1000 * point) / 1000);
  }
  cuts.push_back(seconds);
  return cuts;
}

std::vector<Pause> find_pauses(const Tools& tools, const fs::path& media, CancelToken* cancel) {
  const auto result = platform::run(tools.ffmpeg,
                                    {"-nostdin", "-hide_banner", "-nostats", "-i", to_utf8(media), "-vn", "-af",
                                     "silencedetect=n=-35dB:d=0.25", "-f", "null", "-"},
                                    cancel, 1 << 16, 16 * 1024 * 1024);
  if (result.exit_code != 0) throw Error("FFmpeg не смог найти паузы в дорожке.");
  std::vector<Pause> pauses;
  static const char kEnd[] = "silence_end: ", kDuration[] = " | silence_duration: ";
  for (size_t at = 0; (at = result.err.find(kEnd, at)) != std::string::npos;) {
    at += sizeof kEnd - 1;
    char* rest = nullptr;
    const double end = std::strtod(result.err.c_str() + at, &rest);
    if (std::string_view(rest).substr(0, sizeof kDuration - 1) != kDuration) continue;
    const double duration = std::strtod(rest + sizeof kDuration - 1, nullptr);
    pauses.push_back({end - duration / 2, duration});
  }
  return pauses;
}

void cut_piece(const Tools& tools, const fs::path& media, double start, double duration, const fs::path& target,
               CancelToken* cancel) {
  ffmpeg(tools,
         {"-ss", decimal(start), "-i", to_utf8(media), "-t", decimal(duration), "-map", "0:v:0", "-map", "0:a:0", "-vf",
          "setpts=PTS-STARTPTS", "-af", "asetpts=PTS-STARTPTS", "-c:v", "libx264", "-preset", "ultrafast", "-threads:v", "1",
          "-c:a", "aac", "-b:a", "48k", "-movflags", "+faststart", to_utf8(target)},
         cancel);
}

void join_parts(const Tools& tools, const std::vector<Part>& parts, const fs::path& output, CancelToken* cancel) {
  std::vector<std::string> args;
  std::string filters, labels;
  for (size_t i = 0; i < parts.size(); i++) {
    args.insert(args.end(), {"-i", to_utf8(parts[i].audio)});
    const long long samples = std::llround(parts[i].end * 48000) - std::llround(parts[i].start * 48000);
    const std::string label = "[a" + std::to_string(i) + "]";
    filters += "[" + std::to_string(i) + ":a]aresample=48000,aformat=channel_layouts=mono,apad,atrim=end_sample=" +
               std::to_string(samples) + ",asetpts=N/SR/TB" + label + ";";
    labels += label;
  }
  filters += labels + "concat=n=" + std::to_string(parts.size()) + ":v=0:a=1[dub]";
  args.insert(args.end(), {"-filter_complex", filters, "-map", "[dub]", "-c:a", "flac", "-f", "flac", to_utf8(output)});
  ffmpeg(tools, std::move(args), cancel);
}

}  // namespace vot::media
