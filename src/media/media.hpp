// Медиа: сведения о файле, сборка результата и проверка потоков комплектными FFmpeg и FFprobe.
// Правила и допуски подобраны на настоящих роликах и закреплены проверками.
#pragma once

#include "../core/core.hpp"

namespace vot::media {

struct Tools {
  fs::path ffmpeg;
  fs::path ffprobe;
};

// Вывод ffprobe -show_streams -show_format -show_chapters в виде JSON.
Json probe(const Tools& tools, const fs::path& file, CancelToken* cancel);

// Число по правилам JS Number(): отсутствующее или нечисловое значение даёт NaN.
double number(const Json& object, const char* key);
double duration_seconds(const Json& info);

// Языки, на которые сервис умеет озвучивать (availableTTS в @vot.js/shared): русский, английский, казахский.
struct Target {
  const char* code;   // двухбуквенный код для сервиса
  const char* tag;    // метка дорожки в готовом файле (ISO 639-2)
  const char* title;  // название дорожки озвучки
};
const std::vector<Target>& targets();
// nullptr, если на этот язык сервис не озвучивает.
const Target* find_target(std::string_view code);
// Дорожка уже на языке перевода target: по метке языка потока.
bool speaks(const Json& stream, std::string_view target);
bool is_russian(const Json& stream);
bool is_audio(const Json& stream);
// Обычный видеопоток, не обложка.
bool is_picture_track(const Json& stream);
// Язык дорожки для перевода: метка потока или fallback для неразмеченных.
std::string source_language(const Json& stream, const std::string& fallback);

// Озвучка декодируется и по длине отличается от исходника не более чем на 2 с.
void check_dub(const Tools& tools, const fs::path& file, double seconds, CancelToken* cancel);

// Собирает target: видео и русские дорожки копируются, дорожки из dubs (индекс потока → файл озвучки)
// заменяются озвучкой на языке language (по умолчанию русской). Метаданные, главы и порядок потоков сохраняются.
void mux(const Tools& tools, const fs::path& source, const Json& info, const std::map<int, fs::path>& dubs,
         const fs::path& target, CancelToken* cancel, std::string_view language = "ru");

// Проверяет готовый файл против исходника: число и порядок потоков, видео без перекодирования,
// метки языка перевода (по умолчанию русского), начало и длительность в прежних допусках. При расхождении бросает Error.
void verify(const Tools& tools, const Json& source_info, const fs::path& file, CancelToken* cancel,
            std::string_view language = "ru");

// Подготовка дорожки к отправке в VOT и сборка озвучки из частей. Перенесено из media.mjs и tracks.mjs.

// Делает из звуковой дорожки небольшой MP4: чёрный кадр 128x72 и моно AAC 24 кГц длиной с исходник.
// Сдвиг дорожки относительно начала файла сохраняется.
void prepare(const Tools& tools, const fs::path& source, const Json& stream, const Json& info, const fs::path& target,
             CancelToken* cancel);

// Дорожки длиннее этого предела переводятся частями.
inline constexpr double kWholeTrackLimit = 1200;

struct Pause {
  double middle = 0, duration = 0;
};
// Границы частей по паузам: около 520 с каждая, разрез ищется в паузе не дальше 70 с от ровной границы.
// Возвращает точки от 0 до seconds включительно, округлённые до миллисекунды.
std::vector<double> choose_cuts(const std::vector<Pause>& pauses, double seconds);
// Паузы подготовленной дорожки по silencedetect (тише −35 дБ дольше 0,25 с).
std::vector<Pause> find_pauses(const Tools& tools, const fs::path& media, CancelToken* cancel);

// Вырезает из подготовленной дорожки часть [start, start + duration) в отдельный MP4.
void cut_piece(const Tools& tools, const fs::path& media, double start, double duration, const fs::path& target,
               CancelToken* cancel);

struct Part {
  double start = 0, end = 0;
  fs::path audio;  // переведённая часть
};
// Склеивает переведённые части в одну дорожку FLAC. Каждая часть занимает ровно свой отрезок,
// посчитанный в отсчётах 48 кГц: ошибка округления не накапливается от части к части.
void join_parts(const Tools& tools, const std::vector<Part>& parts, const fs::path& output, CancelToken* cancel);

}  // namespace vot::media
