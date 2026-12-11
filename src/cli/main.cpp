// Консольный запуск на том же исполнителе, что и окно: vot-cli "папка или видео" [параметры].
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <map>
#include <set>
#include <thread>

#include "../accounts/accounts.hpp"
#include "../accounts/batch_gateway.hpp"
#include "../jobs/batch.hpp"
#include "../jobs/settings.hpp"
#include "../provider/dubbing.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace vot;

namespace {

const char kUsage[] =
    "VOT  |  vot-cli \"папка или видео\" [--output \"папка результата\"] [--voice standard] [--limit 5] "
    "[--jobs 4] [--lang auto] [--to ru] [--proxy URL] [--account ID]\n"
    "По умолчанию: Live Voice, перевод на русский и прямое соединение. Короткая форма --output: -o. "
    "Языки перевода --to: ru, en, kk.\n"
    "Аккаунты Яндекса:  vot-cli login [--account ID] [--proxy URL]  |  login --check  |  accounts  |  "
    "logout ID  |  oauth-client [--clear]\n"
    "Коды возврата: 0 — готово, 1 — ошибка или нужен вход, 2 — неверный вызов, 130 — остановлено.";

std::mutex print_mutex;
void print(FILE* stream, const std::string& line) {
  std::lock_guard lock(print_mutex);
  std::fwrite(line.data(), 1, line.size(), stream);
  std::fputc('\n', stream);
  std::fflush(stream);
}

class ConsoleObserver : public jobs::BatchObserver {
 public:
  void planned(const jobs::Plan& plan) override {
    files_ = plan.files;
    total_ = plan.files.size();
    print(stdout, "Режим: " + results::voice_name(plan.voice) + ". Видео: " + std::to_string(plan.files.size()) +
                      ". Потоков: " + std::to_string(plan.jobs) + ".");
  }
  void item_finished(size_t, const jobs::ItemResult& item, int finished) override {
    print(stdout, std::to_string(finished) + "/" + std::to_string(total_) + " " + item.file + " | " +
                      (item.status == "error" ? item.error : item.status));
  }
  void item_note(size_t index, const std::string& message) override {
    if (index < files_.size()) print(stdout, files_[index] + " | " + message);
  }
  void login_required(const std::string&) override {
    // В консольном запуске войти негде: как и прежний клиент, останавливаемся с подсказкой.
    print(stderr, "Яндекс запросил повторный вход. Выполните vot-cli login и повторите перевод.");
    login_needed = true;
    if (on_login_required) on_login_required();
  }
  void finished(const jobs::Summary& summary) override { summary_ = summary; }

  jobs::Summary summary_;
  std::atomic<bool> login_needed{false};
  std::function<void()> on_login_required;

 private:
  std::vector<std::string> files_;
  size_t total_ = 0;
};

jobs::Batch* active = nullptr;
std::atomic<bool> interrupted{false};

#ifdef _WIN32
BOOL WINAPI on_console_event(DWORD) {
  interrupted = true;
  if (active) active->stop();
  return TRUE;
}
#else
void on_signal(int) { interrupted = true; }
#endif

struct Options {
  std::vector<std::string> positionals;
  std::map<std::string, std::string> values;
  bool help = false;
};

Options parse(const std::vector<std::string>& args) {
  static const std::set<std::string> known{"proxy", "jobs", "lang", "voice", "limit", "output", "account", "to"};
  Options options;
  for (size_t i = 0; i < args.size(); i++) {
    const std::string& arg = args[i];
    if (arg == "--help") {
      options.help = true;
    } else if (arg == "-o" || arg.rfind("--", 0) == 0) {
      std::string name = arg == "-o" ? "output" : arg.substr(2), value;
      const size_t equals = name.find('=');
      const bool inline_value = arg != "-o" && equals != std::string::npos;
      if (inline_value) {
        value = name.substr(equals + 1);
        name.resize(equals);
      }
      if (!known.count(name)) throw Error("Неизвестный параметр " + arg + ".");
      if (!inline_value) {
        if (i + 1 >= args.size()) throw Error("Параметру " + arg + " нужно значение.");
        value = args[++i];
      }
      options.values[name] = value;
    } else {
      options.positionals.push_back(arg);
    }
  }
  return options;
}

uint64_t positive_integer(const std::string& text, const char* message) {
  if (text.empty() || text.size() > 15 || text.find_first_not_of("0123456789") != std::string::npos) throw Error(message);
  const uint64_t value = std::strtoull(text.c_str(), nullptr, 10);
  if (!value) throw Error(message);
  return value;
}

// Каталог записей аккаунтов и маршрут служебных запросов для команд входа.
fs::path accounts_directory(const results::Layout& layout) { return layout.state() / "accounts"; }

std::string resolve_proxy(const std::string* option) {
  if (!option) return {};
  if (option->find_first_not_of(" \t") == std::string::npos) throw Error("Укажите адрес SOCKS5 после --proxy.");
  return network::normalize_proxy(*option);
}

std::string read_line(const std::string& prompt) {
  {
    std::lock_guard lock(print_mutex);
    std::fwrite(prompt.data(), 1, prompt.size(), stdout);
    std::fflush(stdout);
  }
  std::string line;
  std::getline(std::cin, line);
  const auto first = line.find_first_not_of(" \t\r\n"), last = line.find_last_not_of(" \t\r\n");
  return first == std::string::npos ? std::string() : line.substr(first, last - first + 1);
}

void print_account(const accounts::Account& account, int64_t now) {
  print(stdout, account.login + " (ID " + account.id + "): " + accounts::describe_state(account, now));
}

int run_accounts(const std::vector<std::string>& args) {
  const std::string command = args[0];
  std::map<std::string, std::string> values;
  bool check = false, clear = false;
  std::vector<std::string> positionals;
  for (size_t i = 1; i < args.size(); i++) {
    const std::string& arg = args[i];
    const size_t equals = arg.find('=');
    const std::string name = arg.substr(0, equals);
    if (arg == "--check") check = true;
    else if (arg == "--clear") clear = true;
    else if (arg == "--open") continue;  // прежний login.cmd передаёт его всегда; браузер открывается и без него
    else if (name == "--proxy" || name == "--account") {
      // Значение отдельным аргументом или через знак равенства, как принимал прежний клиент.
      if (equals != std::string::npos) values[name.substr(2)] = arg.substr(equals + 1);
      else if (i + 1 < args.size()) values[name.substr(2)] = args[++i];
      else throw Error("Параметру " + arg + " нужно значение.");
    } else if (name == "--link" || name == "--enter" || name == "--submit" || name == "--state")
      throw Error("Параметр " + name + " прежнего клиента не поддерживается: вход выполняется одной командой. "
                  "Запустите vot-cli login и введите код, показанный Яндексом.");
    else if (arg.rfind("--", 0) == 0) throw Error("Неизвестный параметр " + arg + ".");
    else positionals.push_back(arg);
  }
  const results::Layout layout = results::Layout::discover();
  const auto proxy_option = values.find("proxy");
  const std::string proxy = resolve_proxy(proxy_option == values.end() ? nullptr : &proxy_option->second);
  const auto transport = network::make_transport(proxy);
  const accounts::SystemClock clock;
  accounts::Accounts store(accounts_directory(layout), *transport, clock);
  const std::string route = proxy.empty() ? "напрямую" : "SOCKS5";

  if (command == "accounts") {
    const auto list = store.list();
    if (list.empty()) print(stdout, "Аккаунтов нет. Выполните: vot-cli login");
    for (const auto& account : list) print_account(account, clock.now());
    if (!store.own_client_id().empty()) print(stdout, "Своя регистрация OAuth: " + store.own_client_id());
    return 0;
  }
  if (command == "logout") {
    if (positionals.size() != 1) throw Error("Укажите ID аккаунта: vot-cli logout <ID>. Список: vot-cli accounts");
    if (!store.find(positionals[0])) throw Error("Аккаунт " + positionals[0] + " не найден.");
    store.remove(positionals[0]);
    print(stdout, "Аккаунт удалён с этого компьютера.");
    return 0;
  }
  if (command == "oauth-client") {
    if (clear) {
      store.set_own_client(std::nullopt);
      print(stdout, "Используется встроенная регистрация OAuth. Уже выполненные входы остаются.");
      return 0;
    }
    // Значения читаются из ввода, а не из параметров, чтобы секрет не остался в истории команд.
    print(stdout, "Своя регистрация OAuth: в кабинете oauth.yandex.ru у приложения должен быть указан Redirect URI\n"
                  "https://oauth.yandex.ru/verification_code. ID и секрет сохраняются только на этом компьютере (DPAPI).");
    const std::string id = read_line("ID приложения: ");
    const std::string secret = read_line("Секрет приложения: ");
    store.set_own_client(accounts::OwnClient{id, secret});
    print(stdout, "Сохранено. Новые входы пойдут через эту регистрацию и будут продлеваться автоматически.");
    return 0;
  }
  // login
  if (check) {
    print(stdout, "Служебные запросы: " + route + ".");
    // Как и прежний клиент, сначала проверяем временный токен запуска, если он задан.
    if (const char* temporary = std::getenv("VOT_YANDEX_TOKEN"); temporary && *temporary && !values.count("account")) {
      network::Request request;
      request.url = "https://login.yandex.ru/info?format=json";
      request.headers = {{"Authorization", std::string("OAuth ") + temporary}};
      const network::Response response = transport->send(request);
      if (response.status == 401 || response.status == 403) throw Error("Яндекс отклонил токен из VOT_YANDEX_TOKEN.");
      if (response.status != 200) throw Error("Не удалось проверить вход в Яндекс. HTTP " + std::to_string(response.status));
      print(stdout, "Яндекс ID подтвердил токен из VOT_YANDEX_TOKEN.");
      return 0;
    }
    const auto list = store.list();
    if (list.empty()) throw Error("Вход ещё не выполнен. Выполните: vot-cli login");
    // Код возврата отвечает на прежний вопрос «можно ли запускать перевод»: он относится к аккаунту, с которым
    // пойдёт перевод (указанный в --account, выбранный в окне или единственный). Если такого нет — ко всем.
    std::string subject = values.count("account") ? values["account"] : std::string();
    if (subject.empty()) {
      const std::string preferred = jobs::Settings::load(layout).account;
      if (!preferred.empty() && store.find(preferred)) subject = preferred;
      else if (list.size() == 1) subject = list[0].id;
    } else if (!store.find(subject)) {
      throw Error("Аккаунт " + subject + " не найден. Список: vot-cli accounts");
    }
    bool valid = true;
    for (const auto& account : list) {
      if (values.count("account") && subject != account.id) continue;
      const accounts::Account checked = store.check(account.id);
      print_account(checked, clock.now());
      if (subject.empty() || subject == account.id) valid = valid && checked.state != accounts::State::needs_login;
    }
    if (valid && (subject.empty() || list.size() == 1)) print(stdout, "Яндекс ID подтвердил сохранённый вход.");
    else if (valid) print(stdout, "Яндекс ID подтвердил вход аккаунта, с которым пойдёт перевод (ID " + subject + ").");
    return valid ? 0 : 1;
  }
  const std::string expected = values.count("account") ? values["account"] : std::string();
  if (!expected.empty() && !store.find(expected)) throw Error("Аккаунт " + expected + " не найден.");
  const auto request = store.begin_login();
  print(stdout, "Служебные запросы: " + route + ".\nОткройте ссылку, войдите в Яндекс и введите показанный код сюда:\n\n" + request.url + "\n");
  platform::open_url(request.url);
  const std::string code = read_line("Код: ");
  auto result = store.complete_login(request.state, code, expected);
  if (result.outcome == accounts::Accounts::LoginOutcome::other_user) {
    print(stdout, "Вы вошли как " + result.account.login + ", а не в аккаунт " + expected + ". Прежний аккаунт не изменён.");
    const std::string answer = read_line("Добавить " + result.account.login + " отдельным аккаунтом? (y/n): ");
    if (answer != "y" && answer != "Y" && answer != "д" && answer != "Д") {
      store.cancel_login(request.state);
      return 1;
    }
    result.account = store.accept_other_user(request.state);
  }
  print(stdout, std::string(result.outcome == accounts::Accounts::LoginOutcome::updated ? "Вход обновлён: " : "Вход выполнен: "));
  print_account(result.account, clock.now());
  return 0;
}

// Временный токен из переменной окружения VOT_YANDEX_TOKEN, как у прежнего клиента. На диск не попадает.
class TemporaryToken : public jobs::AccountGateway {
 public:
  explicit TemporaryToken(std::string token) : token_(std::move(token)) {}
  jobs::AccountAccess acquire(const std::string&, CancelToken&) override { return {token_, 1, {}}; }
  jobs::AccountAccess recover(const std::string&, const jobs::AccountAccess&, CancelToken&) override {
    throw jobs::LoginRequired("Яндекс не принял токен из VOT_YANDEX_TOKEN.");
  }

 private:
  std::string token_;
};

std::string megabytes(uint64_t bytes) {
  const uint64_t tenths = bytes * 10 / 1048576;
  return std::to_string(tenths / 10) + "," + std::to_string(tenths % 10) + " МБ";
}

int run(const std::vector<std::string>& args) {
  static const std::set<std::string> account_commands{"login", "accounts", "logout", "oauth-client"};
  if (!args.empty() && account_commands.count(args[0])) return run_accounts(args);
  const Options options = parse(args);
  if (options.help || options.positionals.size() != 1) {
    print(stdout, kUsage);
    return options.help ? 0 : 2;
  }
  const auto value = [&](const char* name) -> const std::string* {
    const auto it = options.values.find(name);
    return it == options.values.end() ? nullptr : &it->second;
  };
  jobs::BatchRequest request;
  request.input = fs::absolute(from_utf8(options.positionals[0]));
  if (const auto* voice = value("voice")) {
    const auto parsed = results::parse_voice(*voice);
    if (!parsed) throw Error("Выберите --voice live или --voice standard.");
    request.voice = *parsed;
  }
  if (const auto* limit = value("limit"))
    request.limit = positive_integer(*limit, "--limit должен быть положительным целым числом.");
  if (const auto* count = value("jobs")) {
    const uint64_t parsed = positive_integer(*count, "--jobs должен быть целым числом от 1 до 12.");
    if (parsed > 12) throw Error("--jobs должен быть целым числом от 1 до 12.");
    request.jobs = int(parsed);
  }
  if (const auto* lang = value("lang")) request.language = *lang;
  if (const auto* target = value("to")) request.target = *target;
  if (const auto* output = value("output")) {
    if (output->find_first_not_of(" \t") == std::string::npos) throw Error("Укажите путь в --output.");
    request.output = fs::absolute(from_utf8(*output));
  }
  if (const auto* proxy = value("proxy"))
    if (proxy->find_first_not_of(" \t") == std::string::npos) throw Error("Укажите адрес SOCKS5 после --proxy.");
  jobs::validate(request);

  const results::Layout layout = results::Layout::discover();
  const jobs::Settings settings = jobs::Settings::load(layout);
  jobs::Journal journal(settings.journal_directory(layout));
  journal.set_enabled(settings.journal);

  // Маршрут служебных запросов и аккаунт партии.
  const std::string proxy = resolve_proxy(value("proxy"));
  const auto transport = network::make_transport(proxy);
  const accounts::SystemClock clock;
  accounts::Accounts store(accounts_directory(layout), *transport, clock);
  accounts::BatchGateway saved_accounts(store);
  // Запасной аккаунт включается в окне программы (настройка сохраняется). Паузу Яндекса он не обходит.
  saved_accounts.allow_fallback(settings.fallback_account, [&store](const std::string& from, const std::string& to) {
    const auto name = [&store](const std::string& id) {
      const auto account = store.find(id);
      return account ? account->login : id;
    };
    print(stdout, "Аккаунт " + name(from) + " требует входа. Перевод продолжается с аккаунтом " + name(to) + ".");
  });
  std::unique_ptr<TemporaryToken> temporary;
  jobs::AccountGateway* gateway = &saved_accounts;
  const char* environment_token = std::getenv("VOT_YANDEX_TOKEN");
  if (const auto* account = value("account")) {
    if (!store.find(*account)) throw Error("Аккаунт " + *account + " не найден. Список: vot-cli accounts");
    request.account = *account;
  } else if (environment_token && *environment_token) {
    temporary = std::make_unique<TemporaryToken>(environment_token);
    gateway = temporary.get();
    request.account = "VOT_YANDEX_TOKEN";
  } else {
    const auto list = store.list();
    if (!settings.account.empty() && store.find(settings.account)) request.account = settings.account;
    else if (list.size() == 1) request.account = list[0].id;
    else if (request.voice == results::Voice::live)
      print(stderr, list.empty() ? "Аккаунта Яндекса нет: дорожки, которым нужен перевод Live Voice, останутся без него. "
                                   "Выполните vot-cli login."
                                 : "Аккаунтов несколько: укажите --account ID (список: vot-cli accounts). "
                                   "Без него дорожки, которым нужен перевод Live Voice, останутся без него.");
  }

  // Движок перевода лежит рядом с программой. Без него работает только сборка русскоязычных файлов.
  std::unique_ptr<provider::Dubbing> dubbing;
  try {
    provider::DubbingOptions dubbing_options;
    dubbing_options.layout = layout;
    dubbing_options.engine_module = platform::executable_dir() / platform::library_name("vot-engine");
    dubbing_options.cloudflared = layout.bin / platform::tool_name("cloudflared");
    dubbing_options.jobs = request.jobs;
    dubbing_options.audio_cache = settings.audio_cache;
    dubbing_options.cache_root = settings.cache_directory(layout);
    dubbing = std::make_unique<provider::Dubbing>(dubbing_options, *transport);
    print(stdout, "Служебные запросы: " + std::string(proxy.empty() ? "напрямую" : "SOCKS5") + ". Движок " +
                      dubbing->engine().engine_version + " (протокол SDK " + dubbing->engine().sdk_version + ").");
  } catch (const Error& failure) {
    print(stderr, std::string("Движок перевода не загружен: ") + failure.what());
  }

  ConsoleObserver observer;
  jobs::Batch batch(layout, request, observer, &journal, dubbing.get(), request.account.empty() ? nullptr : gateway);
  observer.on_login_required = [&batch] { batch.stop(); };
  active = &batch;
#ifdef _WIN32
  SetConsoleCtrlHandler(on_console_event, TRUE);
#else
  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);
#endif
  batch.start();
#ifndef _WIN32
  // Обработчик сигнала только ставит флаг; команду «Остановить» отдаёт отдельный поток.
  std::atomic<bool> done{false};
  std::thread watcher([&] {
    while (!done) {
      if (interrupted) batch.stop();
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
  });
  batch.wait();
  done = true;
  watcher.join();
#else
  batch.wait();
#endif
  active = nullptr;
  const jobs::Summary& summary = observer.summary_;
  if (!summary.error.empty()) print(stderr, summary.error);
  if (dubbing) {
    const provider::Traffic traffic = dubbing->traffic();
    if (traffic.control_calls)
      print(stdout, "Трафик: служебных запросов " + std::to_string(traffic.control_calls) + " (" +
                        std::to_string((traffic.control_sent + traffic.control_received + 1023) / 1024) +
                        " КБ), отдано через Cloudflare " + megabytes(traffic.served) + ", скачано озвучки " +
                        megabytes(traffic.downloaded) + ".");
  }
  if (!summary.report.empty()) print(stdout, "Отчёт: " + to_utf8(summary.report));
  if (observer.login_needed) return 1;
  if (summary.stopped || interrupted) return 130;
  return summary.error.empty() && summary.failed == 0 ? 0 : 1;
}

}  // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
  SetConsoleOutputCP(CP_UTF8);
  std::vector<std::string> args;
  for (int i = 1; i < argc; i++) args.push_back(to_utf8(fs::path(argv[i])));
#else
int main(int argc, char** argv) {
  std::vector<std::string> args(argv + 1, argv + argc);
#endif
  try {
    return run(args);
  } catch (const std::exception& failure) {
    print(stderr, failure.what());
    return 1;
  }
}
