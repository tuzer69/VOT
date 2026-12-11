// Партия: выбранный набор видео, который обрабатывается вне потока окна.
// Окно и консольный запуск пользуются одним исполнителем через команды start/pause/resume/stop
// и получают события через BatchObserver.
#pragma once

#include <condition_variable>
#include <thread>

#include "../results/results.hpp"
#include "journal.hpp"

namespace vot::jobs {

using results::Voice;

struct BatchRequest {
  fs::path input;                   // файл или папка
  std::optional<fs::path> output;   // пусто — папка по умолчанию внутри источника (results::default_output_name)
  // Язык исходной дорожки. auto — программа определяет его сама: по метке дорожки, а дорожку без метки
  // распознаёт сервис перевода. Двухбуквенный код задаёт язык дорожек без метки явно (консоль, --lang).
  std::string language = "auto";
  std::string target = "ru";        // язык перевода: ru, en или kk
  Voice voice = Voice::live;
  int jobs = 4;                     // 1–12 одновременных заданий
  std::optional<uint64_t> limit;    // первые N видео по пути и имени
  std::string account;              // ID аккаунта Яндекса, закреплённого за партией; пусто — без аккаунта
};
// Бросает Error с объяснением, если параметры вне допустимых значений.
void validate(const BatchRequest& request);

struct Plan {
  fs::path root;
  fs::path output;
  std::vector<std::string> files;  // пути относительно root, UTF-8
  Voice voice = Voice::live;
  int jobs = 0;
};

struct ItemResult {
  std::string file;
  std::string status;  // done — создан, verified — проверен готовый, error, stopped
  int audio = 0;
  int confirmed_live_tracks = 0;
  std::string error;
  fs::path output;  // готовое видео для done и verified
};

// waiting_login: часть заданий ждёт входа в аккаунт партии; остальные продолжают работу.
enum class BatchState { preparing, running, paused, stopping, finished, waiting_login };

struct Summary {
  bool planned = false;  // партия дошла до обработки файлов
  bool stopped = false;  // остановлена командой
  std::string error;     // причина, по которой партия не началась
  int total = 0, done = 0, verified = 0, failed = 0;
  fs::path report;
};

// События приходят из рабочих потоков партии.
class BatchObserver {
 public:
  virtual ~BatchObserver() = default;
  virtual void planned(const Plan&) {}
  virtual void item_started(size_t /*index*/) {}
  virtual void item_note(size_t /*index*/, const std::string& /*message*/) {}
  virtual void item_finished(size_t /*index*/, const ItemResult&, int /*finished*/) {}
  virtual void state_changed(BatchState) {}
  // Яндекс требует участия пользователя. После входа окно вызывает Batch::account_updated.
  virtual void login_required(const std::string& /*account*/) {}
  virtual void finished(const Summary&) {}
};

// Контракт аккаунта для очереди. Реализацию даёт модуль accounts; очередь о токенах и сроках не знает.
struct AccountAccess {
  std::string token;
  uint64_t generation = 0;
  std::string account;  // чей это доступ; пусто — закреплённого за партией аккаунта
};
struct LoginRequired : Error {
  using Error::Error;
};
class AccountGateway {
 public:
  virtual ~AccountGateway() = default;
  // Действительный доступ или LoginRequired. Ошибка сети передаётся вызывающему как есть.
  virtual AccountAccess acquire(const std::string& account, CancelToken& cancel) = 0;
  // Сервер отверг rejected: более свежий доступ или LoginRequired.
  virtual AccountAccess recover(const std::string& account, const AccountAccess& rejected, CancelToken& cancel) = 0;
};

// Доступ к аккаунту партии для поставщика перевода. Если нужен вход, вызов ждёт, пока пользователь
// войдёт в том же окне, и возвращает новый доступ: задание остаётся на той же части.
// При остановке партии бросает Cancelled.
class BatchAccess {
 public:
  virtual ~BatchAccess() = default;
  virtual AccountAccess get() = 0;
  virtual AccountAccess replace(const AccountAccess& rejected) = 0;
};

// Контракт перевода дорожки. Этап 1 работает без поставщика: файлам, которым нужен перевод,
// сообщается понятная ошибка, русскоязычные проходят весь путь без сети.
struct DubRequest {
  fs::path source;
  Json stream;
  Json info;
  std::string language;
  Voice voice = Voice::live;
  std::string source_hash;
  BatchAccess* access = nullptr;  // аккаунт партии; nullptr, если партия идёт без аккаунта
  std::function<void(const std::string&)> note;  // что происходит с дорожкой; вызывается из разных потоков
  // Допуск следующей части. Поставщик вызывает его перед отправкой каждой новой части: на паузе вызов ждёт
  // команды «Продолжить», при остановке бросает Cancelled. Уже отправленные части допуска не ждут.
  std::function<void()> admit;
  std::string target = "ru";  // язык озвучки
};
class DubProvider {
 public:
  virtual ~DubProvider() = default;
  // Возвращает проверенный файл русской озвучки для дорожки.
  virtual fs::path obtain(const DubRequest& request, CancelToken& cancel) = 0;
  // Сведения для отчёта партии: трафик и версия движка.
  virtual Json usage() { return Json::object(); }
};

class Batch {
 public:
  Batch(results::Layout layout, BatchRequest request, BatchObserver& observer, Journal* journal = nullptr,
        DubProvider* dubs = nullptr, AccountGateway* accounts = nullptr);
  ~Batch();  // останавливает партию и дожидается потоков

  void start();
  void pause();   // новые файлы и новые части не выдаются, уже отправленные части завершаются
  void resume();
  void stop();    // отменяет ожидания и процессы; подтверждённые результаты остаются
  void wait();    // блокирует до события finished
  // Пользователь вошёл в аккаунт: ожидающие задания повторяют запрос доступа.
  void account_updated();

  // Только для тестов: вызывается в названных точках публикации и может бросить исключение.
  std::function<void(std::string_view)> fault;

 private:
  void run();
  void prepare();
  void worker();
  ItemResult process(size_t index);
  void set_state(BatchState state);
  void refresh_state();
  void admit_part();
  void note(size_t index, const std::string& message);
  AccountAccess access_with_wait(const std::function<AccountAccess()>& attempt);
  class Access;

  results::Layout layout_;
  BatchRequest request_;
  BatchObserver& observer_;
  Journal* journal_;
  DubProvider* dubs_;
  AccountGateway* accounts_;

  CancelToken cancel_;
  std::thread thread_;
  std::mutex mutex_;
  std::condition_variable wake_;
  bool paused_ = false;
  bool stop_requested_ = false;
  BatchState state_ = BatchState::preparing;
  size_t next_ = 0;
  int finished_ = 0;
  int interrupted_ = 0;  // файлы, прерванные командой «Остановить»
  int waiting_logins_ = 0;   // задания, ожидающие входа
  uint64_t login_epoch_ = 0; // растёт при каждом сообщении о входе

  Plan plan_;
  std::vector<fs::path> sources_;
  std::vector<fs::path> reserved_;
  std::unique_ptr<platform::OutputLock> lock_;
  std::unique_ptr<results::Staging> staging_;
  std::unique_ptr<results::Report> report_;
  Summary summary_;
};

}  // namespace vot::jobs
