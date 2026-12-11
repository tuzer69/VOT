#include "batch.hpp"

#include <algorithm>

namespace vot::jobs {

namespace {

std::string describe(const std::exception& failure) {
  if (const auto* file_error = dynamic_cast<const fs::filesystem_error*>(&failure)) {
    // Системный текст приходит в кодировке ОС, поэтому показываем код и имя файла.
    std::string text = "Ошибка файловой операции (код " + std::to_string(file_error->code().value()) + ")";
    if (!file_error->path1().empty()) text += ": " + to_utf8(file_error->path1().filename());
    return text + ".";
  }
  return mask_secrets(failure.what());
}

// Видео в дереве каталогов в порядке путей. Каталоги из excluded не просматриваются;
// ссылки и junction не раскрываются.
void find_videos(const fs::path& directory, const std::set<std::string>& excluded, CancelToken& cancel,
                 std::vector<fs::path>& found) {
  cancel.check();
  for (const fs::directory_entry& entry : fs::directory_iterator(directory)) {
    const fs::file_status status = entry.symlink_status();
    if (fs::is_directory(status)) {
      if (!excluded.count(path_key(entry.path()))) find_videos(entry.path(), excluded, cancel, found);
    } else if (fs::is_regular_file(status) && results::is_video_file(entry.path())) {
      found.push_back(entry.path());
    }
  }
}

}  // namespace

void validate(const BatchRequest& request) {
  if (request.input.empty()) throw Error("Выберите видео или папку с видео.");
  if (request.jobs < 1 || request.jobs > 12) throw Error("Число одновременных заданий должно быть от 1 до 12.");
  if (request.limit && *request.limit < 1) throw Error("Лимит файлов должен быть положительным целым числом.");
  const std::string& lang = request.language;
  if (lang != "auto" && (lang.size() != 2 || lang[0] < 'a' || lang[0] > 'z' || lang[1] < 'a' || lang[1] > 'z'))
    throw Error("Укажите двухбуквенный код исходного языка.");
  if (request.output && to_utf8(*request.output).find_first_not_of(" \t") == std::string::npos)
    throw Error("Укажите папку результата.");
  if (!media::find_target(request.target)) throw Error("Выберите язык перевода: ru, en или kk.");
  // Перевод с языка на него же сервис не выполняет: останавливаемся до начала работы.
  if (request.language == request.target)
    throw Error("Исходный язык и язык перевода совпадают (" + request.target +
                "). Выберите другой язык перевода или другой язык исходника.");
}

Batch::Batch(results::Layout layout, BatchRequest request, BatchObserver& observer, Journal* journal, DubProvider* dubs,
             AccountGateway* accounts)
    : layout_(std::move(layout)),
      request_(std::move(request)),
      observer_(observer),
      journal_(journal),
      dubs_(dubs),
      accounts_(accounts) {}

// Доступ к аккаунту, закреплённому за партией при запуске. Смена аккаунта в окне на него не влияет.
class Batch::Access : public BatchAccess {
 public:
  explicit Access(Batch& batch) : batch_(batch) {}
  AccountAccess get() override {
    return batch_.access_with_wait([&] { return batch_.accounts_->acquire(batch_.request_.account, batch_.cancel_); });
  }
  AccountAccess replace(const AccountAccess& rejected) override {
    return batch_.access_with_wait(
        [&] { return batch_.accounts_->recover(batch_.request_.account, rejected, batch_.cancel_); });
  }

 private:
  Batch& batch_;
};

AccountAccess Batch::access_with_wait(const std::function<AccountAccess()>& attempt) {
  for (;;) {
    cancel_.check();
    uint64_t seen;
    {
      std::lock_guard lock(mutex_);
      seen = login_epoch_;
    }
    try {
      return attempt();
    } catch (const LoginRequired&) {
      // Ждём входа в том же окне; время ожидания в сроки задания не входит.
    }
    bool first;
    {
      std::lock_guard lock(mutex_);
      first = waiting_logins_++ == 0;
    }
    if (first) {
      refresh_state();
      observer_.login_required(request_.account);
    }
    {
      std::unique_lock lock(mutex_);
      wake_.wait(lock, [&] { return stop_requested_ || login_epoch_ != seen; });
      waiting_logins_--;
    }
    refresh_state();
  }
}

// Пауза действует и внутри файла: новая часть не отправляется, пока партию не продолжат.
void Batch::admit_part() {
  std::unique_lock lock(mutex_);
  wake_.wait(lock, [&] { return stop_requested_ || !paused_; });
  lock.unlock();
  cancel_.check();
}

// Ход работы над файлом: окну и консоли всегда, в журнал диагностики — когда он включён.
void Batch::note(size_t index, const std::string& message) {
  if (journal_ && journal_->enabled()) journal_->write("note", {{"file", plan_.files[index]}, {"message", message}});
  observer_.item_note(index, message);
}

void Batch::account_updated() {
  {
    std::lock_guard lock(mutex_);
    login_epoch_++;
  }
  wake_.notify_all();
}

// Состояние партии по её флагам: остановка важнее паузы, пауза важнее ожидания входа.
void Batch::refresh_state() {
  BatchState state;
  {
    std::lock_guard lock(mutex_);
    if (state_ == BatchState::preparing || state_ == BatchState::finished || stop_requested_) return;
    state = paused_ ? BatchState::paused : waiting_logins_ > 0 ? BatchState::waiting_login : BatchState::running;
  }
  set_state(state);
}

Batch::~Batch() {
  stop();
  wait();
}

void Batch::start() {
  if (thread_.joinable()) return;
  thread_ = std::thread([this] { run(); });
}

void Batch::wait() {
  if (thread_.joinable()) thread_.join();
}

void Batch::set_state(BatchState state) {
  {
    std::lock_guard lock(mutex_);
    if (state_ == state || state_ == BatchState::finished) return;
    // После команды «Остановить» партия не возвращается в рабочее состояние.
    if (state_ == BatchState::stopping && state != BatchState::finished) return;
    state_ = state;
  }
  if (journal_) {
    static const char* names[] = {"preparing", "running", "paused", "stopping", "finished", "waiting_login"};
    journal_->write("batch_state", {{"state", names[int(state)]}});
  }
  observer_.state_changed(state);
}

void Batch::pause() {
  {
    std::lock_guard lock(mutex_);
    if (stop_requested_ || paused_) return;
    paused_ = true;
  }
  refresh_state();  // пауза во время подготовки вступит в силу с первым файлом
}

void Batch::resume() {
  {
    std::lock_guard lock(mutex_);
    if (stop_requested_ || !paused_) return;
    paused_ = false;
  }
  wake_.notify_all();
  refresh_state();
}

void Batch::stop() {
  {
    std::lock_guard lock(mutex_);
    if (stop_requested_ || state_ == BatchState::finished) return;
    stop_requested_ = true;
  }
  set_state(BatchState::stopping);
  cancel_.cancel();
  wake_.notify_all();
}

void Batch::prepare() {
  validate(request_);
  const media::Tools tools = layout_.tools();
  for (const fs::path& tool : {tools.ffmpeg, tools.ffprobe})
    if (tool.has_parent_path() && !fs::exists(tool))
      throw Error("Не найден " + to_utf8(tool) + ". FFmpeg и FFprobe должны лежать в папке bin рядом с приложением.");
  const fs::path input = fs::absolute(request_.input);
  if (!fs::exists(input)) throw Error("Источник не найден: " + to_utf8(input) + ".");
  const fs::path selected = platform::physical_path(input);
  const bool folder = fs::is_directory(selected);
  const fs::path root = folder ? selected : selected.parent_path();
  const fs::path output =
      platform::physical_path(request_.output ? fs::absolute(*request_.output) : root / results::default_output_name());
  const fs::path app_home = platform::physical_path(layout_.home);

  std::set<std::string> excluded = results::previous_destinations(layout_);
  for (const std::string& previous : excluded)
    if (is_inside(from_utf8(previous), root)) throw Error("Выбрана папка готовых переводов.");
  reserved_ = {app_home / "state", app_home / "bin"};
  const bool reserved = std::any_of(reserved_.begin(), reserved_.end(),
                                    [&](const fs::path& directory) { return is_inside(directory, output); });
  if (path_key(output) == path_key(root) || reserved)
    throw Error("Выберите папку вывода, отличную от папки исходников и служебных каталогов приложения.");
  if (fs::exists(output) && !fs::is_directory(output)) throw Error("Папка результата должна быть папкой, а не файлом.");

  lock_ = platform::lock_output(results::folder_key(output));
  if (!lock_) throw Error("Эта папка уже обрабатывается.");

  for (const fs::path& directory : {app_home, output}) excluded.insert(path_key(directory));
  excluded.insert(path_key(root / results::default_output_name()));
  if (folder) {
    find_videos(root, excluded, cancel_, sources_);
    std::sort(sources_.begin(), sources_.end(),
              [](const fs::path& a, const fs::path& b) { return a.native() < b.native(); });
    if (request_.limit && sources_.size() > *request_.limit) sources_.resize(size_t(*request_.limit));
  } else {
    sources_ = {selected};
  }
  if (sources_.empty()) throw Error("Видеофайлы не найдены.");

  fs::create_directories(output);
  staging_ = std::make_unique<results::Staging>(layout_, output);
  staging_->recover();

  plan_.root = root;
  plan_.output = output;
  plan_.voice = request_.voice;
  plan_.jobs = request_.jobs;
  for (const fs::path& source : sources_) plan_.files.push_back(to_utf8(source.lexically_relative(root)));

  const fs::path from_app = output.lexically_relative(app_home);
  report_ = std::make_unique<results::Report>(
      layout_, Json{{"format", 2},
                    {"started", iso_now()},
                    {"input", to_utf8(selected)},
                    {"inputRoot", to_utf8(root)},
                    {"output", to_utf8(output)},
                    {"outputFromApp", to_utf8(from_app.empty() ? output : from_app)},
                    {"outputContainsSources", is_inside(output, root) || is_inside(output, app_home)},
                    {"voice", results::voice_name(request_.voice)},
                    {"target", request_.target},
                    {"total", sources_.size()}});
  summary_.report = report_->file();
}

ItemResult Batch::process(size_t index) {
  const fs::path& source = sources_[index];
  const fs::path& root = plan_.root;
  const fs::path& output = plan_.output;
  const media::Tools tools = layout_.tools();
  ItemResult item;
  item.file = plan_.files[index];

  const auto size_before = fs::file_size(source);
  const auto time_before = fs::last_write_time(source);
  const Json info = media::probe(tools, source, &cancel_);
  std::vector<const Json*> audios;
  bool picture = false;
  for (const Json& stream : info["streams"]) {
    if (media::is_audio(stream)) audios.push_back(&stream);
    picture = picture || media::is_picture_track(stream);
  }
  if (audios.empty() || !picture) throw Error("Нужны видео и звуковая дорожка.");
  const double seconds = media::duration_seconds(info);
  if (!(seconds > 0) || seconds > 4 * 3600) throw Error("Длительность вне диапазона VOT (до 4 ч).");

  const fs::path relative = source.lexically_relative(root);
  fs::path target = output / relative;
  if (!results::keeps_container(source)) target += ".mkv";
  const fs::path target_directory = platform::physical_path(target.parent_path());
  const bool reserved = std::any_of(reserved_.begin(), reserved_.end(), [&](const fs::path& directory) {
    return is_inside(directory, target_directory);
  });
  if (!is_inside(output, target_directory) || (is_inside(output, root) && is_inside(root, target_directory)) || reserved)
    throw Error("Путь готового видео пересекается с исходниками или выходит за выбранную папку вывода.");
  fs::create_directories(target.parent_path());

  note(index, "Контрольная сумма исходника");
  const std::string fingerprint = platform::sha256_file(source, &cancel_);
  int foreign = 0;
  for (const Json* stream : audios) foreign += media::speaks(*stream, request_.target) ? 0 : 1;
  item.audio = int(audios.size());
  item.confirmed_live_tracks = request_.voice == Voice::live ? foreign : 0;

  if (fs::exists(target)) {
    note(index, "Проверка готового файла");
    const std::string output_hash = platform::sha256_file(target, &cancel_);
    results::confirm_existing(layout_, request_.voice, fingerprint, request_.language, output_hash,
                              item.confirmed_live_tracks, request_.target);
    media::verify(tools, info, target, &cancel_, request_.target);
    item.status = "verified";
    item.output = target;
    return item;
  }

  if (!foreign) note(index, "Все дорожки уже на языке перевода: перевод не нужен");
  std::map<int, fs::path> dubs;
  for (const Json* stream : audios) {
    if (media::speaks(*stream, request_.target)) continue;
    const int stream_index = stream->at("index").get<int>();
    // Язык дорожки известен по метке или задан для неразмеченных; с языком перевода он уже не совпадает.
    if (!dubs_)
      throw Error("Дорожке " + std::to_string(stream_index) +
                  " нужен перевод, а модуль движка перевода не загружен. Положите vot-engine рядом с программой.");
    // Язык исходника программа определяет сама: по метке дорожки. Дорожку без метки распознаёт сервис перевода.
    const std::string language = media::source_language(*stream, request_.language);
    note(index, language == "auto"
                    ? "Перевод дорожки " + std::to_string(stream_index) + ": язык не указан, его распознает сервис перевода"
                    : "Перевод дорожки " + std::to_string(stream_index) + ": язык исходника — " + language);
    Access access(*this);
    const std::string prefix = foreign > 1 ? "Дорожка " + std::to_string(stream_index) + ": " : std::string();
    dubs[stream_index] = dubs_->obtain({source, *stream, info, language,
                                        request_.voice, fingerprint,
                                        accounts_ && !request_.account.empty() ? &access : nullptr,
                                        [this, index, prefix](const std::string& text) { note(index, prefix + text); },
                                        [this] { admit_part(); }, request_.target},
                                       cancel_);
  }

  const results::Staging::Slot slot = staging_->begin(target);
  struct Cleanup {
    results::Staging& staging;
    const results::Staging::Slot& slot;
    ~Cleanup() { staging.end(slot); }
  } cleanup{*staging_, slot};

  note(index, "Сборка видео");
  media::mux(tools, source, info, dubs, slot.temp, &cancel_, request_.target);
  if (fs::file_size(source) != size_before || fs::last_write_time(source) != time_before)
    throw Error("Исходник изменился во время перевода. Повторите запуск.");
  note(index, "Проверка результата");
  media::verify(tools, info, slot.temp, &cancel_, request_.target);
  results::Receipt receipt;
  receipt.target = request_.target;
  receipt.source_hash = fingerprint;
  receipt.language = request_.language;
  receipt.output_hash = platform::sha256_file(slot.temp, &cancel_);
  receipt.voice = request_.voice;
  receipt.seconds = seconds;
  receipt.audio = item.audio;
  receipt.confirmed_live_tracks = item.confirmed_live_tracks;
  results::write_receipt(layout_, receipt);
  if (fault) fault("before_publish");
  cancel_.check();
  if (!platform::publish_new(slot.temp, target))
    throw Error("Имя готового файла уже занято другим файлом. Существующий файл сохранён.");
  item.status = "done";
  item.output = target;
  return item;
}

void Batch::worker() {
  for (;;) {
    size_t index;
    {
      std::unique_lock lock(mutex_);
      wake_.wait(lock, [&] { return stop_requested_ || !paused_ || next_ >= sources_.size(); });
      if (stop_requested_ || next_ >= sources_.size()) return;
      index = next_++;
    }
    observer_.item_started(index);
    ItemResult item;
    try {
      item = process(index);
    } catch (const Cancelled&) {
      item.status = "stopped";
    } catch (const std::exception& failure) {
      item.status = "error";
      item.error = describe(failure);
    }
    item.file = plan_.files[index];
    Json record = {{"file", item.file}, {"status", item.status}};
    if (item.status == "error") record["error"] = item.error;
    else if (item.status != "stopped") {
      record["audio"] = item.audio;
      record["confirmedLiveTracks"] = item.confirmed_live_tracks;
    }
    int finished;
    {
      std::lock_guard lock(mutex_);
      finished = ++finished_;
      if (item.status == "done") summary_.done++;
      else if (item.status == "verified") summary_.verified++;
      else if (item.status == "error") summary_.failed++;
      else interrupted_++;
    }
    try {
      report_->add(record);
    } catch (const std::exception&) {
      // Отчёт — вспомогательная запись; результат файла уже определён.
    }
    if (journal_) journal_->write("item", record);
    observer_.item_finished(index, item, finished);
  }
}

void Batch::run() {
  set_state(BatchState::preparing);
  try {
    prepare();
    summary_.planned = true;
    summary_.total = int(sources_.size());
    if (journal_)
      journal_->write("batch_started", {{"voice", results::voice_name(request_.voice)},
                                         {"jobs", request_.jobs},
                                         {"total", summary_.total}});
    observer_.planned(plan_);
    set_state(BatchState::running);
    refresh_state();  // пауза могла прийти во время подготовки
    std::vector<std::thread> workers;
    const size_t count = std::min<size_t>(size_t(request_.jobs), sources_.size());
    for (size_t i = 0; i < count; i++) workers.emplace_back([this] { worker(); });
    for (std::thread& thread : workers) thread.join();
  } catch (const Cancelled&) {
  } catch (const std::exception& failure) {
    summary_.error = describe(failure);
  }
  {
    // Команда «Остановить», пришедшая после последнего файла, ничего не прервала.
    std::lock_guard lock(mutex_);
    summary_.stopped = stop_requested_ && (!summary_.planned || next_ < sources_.size() || interrupted_ > 0);
  }
  if (report_) {
    try {
      report_->finish(summary_.stopped, dubs_ ? dubs_->usage() : Json::object());
    } catch (const std::exception&) {
    }
  }
  if (staging_) staging_->close();
  lock_.reset();
  if (journal_)
    journal_->write("batch_finished", {{"done", summary_.done},
                                        {"verified", summary_.verified},
                                        {"failed", summary_.failed},
                                        {"stopped", summary_.stopped},
                                        {"error", summary_.error}});
  set_state(BatchState::finished);
  observer_.finished(summary_);
}

}  // namespace vot::jobs
