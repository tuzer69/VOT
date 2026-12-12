#include "accounts.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <thread>

namespace vot::accounts {

namespace {

const char kBuiltInClient[] = "1666fbe22f3749c581002a4f97b2592d";
const char kRedirect[] = "https://oauth.yandex.ru/verification_code";
const char kTokenUrl[] = "https://oauth.yandex.ru/token";
const char kInfoUrl[] = "https://login.yandex.ru/info?format=json";
const int64_t kDay = 86400;
const int64_t kWarnBefore = 30 * kDay;        // за сколько до конца срока просить войти снова
const int64_t kRenewEvery = 90 * kDay;        // периодичность продления, рекомендованная Яндексом
const int64_t kFirstRetry = 60, kMaxRetry = 3600;

// Пробелы и переводы строк пропускаются. Пустой результат — в тексте есть не шестнадцатеричные знаки.
std::string hex_decode(std::string_view text) {
  std::string out;
  int high = -1;
  for (const char c : text) {
    if (c == ' ' || c == '\r' || c == '\n' || c == '\t') continue;
    const int value = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
    if (value < 0) return {};
    if (high < 0) high = value;
    else {
      out += char(high << 4 | value);
      high = -1;
    }
  }
  return high < 0 ? out : std::string();
}

std::string base64url(std::string_view bytes) {
  static const char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  std::string out;
  for (size_t i = 0; i < bytes.size(); i += 3) {
    const unsigned a = static_cast<unsigned char>(bytes[i]);
    const unsigned b = i + 1 < bytes.size() ? static_cast<unsigned char>(bytes[i + 1]) : 0;
    const unsigned c = i + 2 < bytes.size() ? static_cast<unsigned char>(bytes[i + 2]) : 0;
    out += table[a >> 2];
    out += table[(a & 3) << 4 | b >> 4];
    if (i + 1 < bytes.size()) out += table[(b & 15) << 2 | c >> 6];
    if (i + 2 < bytes.size()) out += table[c & 63];
  }
  return out;
}

std::string text_field(const Json& object, const char* key) {
  if (!object.is_object()) return {};
  const auto it = object.find(key);
  if (it == object.end()) return {};
  if (it->is_string()) return it->get<std::string>();
  if (it->is_number_integer() || it->is_number_unsigned()) return std::to_string(it->get<int64_t>());
  return {};
}

struct Identity {
  std::string id, login;
};

Identity parse_identity(const std::string& body) {
  const Json profile = Json::parse(body, nullptr, false);
  return {text_field(profile, "id"), text_field(profile, "login")};
}

int64_t number_field(const Json& object, const char* key) {
  if (!object.is_object()) return 0;
  const auto it = object.find(key);
  return it != object.end() && it->is_number() ? int64_t(it->get<double>()) : 0;
}

// Имя файла записи. Идентификатор Яндекса состоит из цифр; всё прочее заменяется хешем.
std::string file_stem(const std::string& id) {
  const bool plain = !id.empty() && id.size() <= 40 && std::all_of(id.begin(), id.end(), [](unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
  });
  return plain ? id : sha256_hex(id).substr(0, 32);
}

}  // namespace

int64_t SystemClock::now() const {
  return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// Одна запись аккаунта: токены, идентификатор клиента и срок меняются вместе.
struct Accounts::Record {
  std::string id, login, client_id, access, refresh;
  int64_t issued_at = 0, expires_at = 0;
  uint64_t generation = 0;  // растёт при каждой замене учётных данных
  bool needs_login = false;

  Access credentials() const { return {id, access, generation}; }
  // После удаления и повторного добавления аккаунта номер поколения может совпасть.
  bool matches(const Access& checked) const {
    return id == checked.account_id && generation == checked.generation && access == checked.token;
  }

  Json to_json() const {
    return Json{{"version", 1},        {"id", id},                 {"login", login},         {"clientId", client_id},
                {"accessToken", access}, {"refreshToken", refresh}, {"issuedAt", issued_at}, {"expiresAt", expires_at},
                {"generation", generation}, {"needsLogin", needs_login}};
  }
  static std::optional<Record> from_json(const Json& value) {
    Record record;
    record.id = text_field(value, "id");
    record.access = text_field(value, "accessToken");
    if (record.id.empty() || record.access.empty()) return std::nullopt;
    record.login = text_field(value, "login");
    record.client_id = text_field(value, "clientId");
    record.refresh = text_field(value, "refreshToken");
    record.issued_at = number_field(value, "issuedAt");
    record.expires_at = number_field(value, "expiresAt");
    record.generation = uint64_t(number_field(value, "generation"));
    const auto flag = value.find("needsLogin");
    record.needs_login = flag != value.end() && flag->is_boolean() && flag->get<bool>();
    return record;
  }
};

struct Accounts::Pending {
  std::string verifier;
  std::string client_id;
};

// Состояние продления одного аккаунта в этом процессе.
struct Accounts::Gate {
  std::mutex flight;            // один обмен одновременно
  int failures = 0;
  int64_t retry_not_before = 0;
  std::string note;
};

struct Accounts::Impl {
  fs::path directory;
  network::Transport& transport;
  const Clock& clock;

  std::mutex mutex;  // защищает три таблицы ниже
  std::map<std::string, Pending> pending;
  std::map<std::string, Record> other_users;  // входы под другим пользователем, ожидающие решения
  std::map<std::string, std::shared_ptr<Gate>> gates;

  Impl(fs::path dir, network::Transport& t, const Clock& c) : directory(std::move(dir)), transport(t), clock(c) {}

  fs::path record_file(const std::string& id) const { return directory / (file_stem(id) + ".account"); }
  std::unique_ptr<platform::OutputLock> lock(const std::string& id) const {
    return platform::lock_named("account-" + sha256_hex(to_utf8(directory) + "|" + id).substr(0, 32));
  }

  std::optional<Record> load_file(const fs::path& file) const {
    try {
      const Json value = Json::parse(platform::unprotect(read_text(file)), nullptr, false);
      return value.is_discarded() ? std::nullopt : Record::from_json(value);
    } catch (const Error&) {
      return std::nullopt;  // нет файла, чужой пользователь Windows или повреждённая запись
    }
  }
  std::optional<Record> load(const std::string& id) const {
    auto record = load_file(record_file(id));
    // Запись под чужим именем не должна выдавать доступ или менять другой аккаунт.
    if (record && record->id != id) return std::nullopt;
    return record;
  }
  Record require(const std::string& id) const {
    auto record = load(id);
    if (!record) throw Error("Аккаунт не найден. Войдите в Яндекс заново.");
    return *record;
  }
  void save(const Record& record) const {
    fs::create_directories(directory);
    write_file_atomic(record_file(record.id), platform::protect(record.to_json().dump()));
  }

  std::optional<OwnClient> own_client() const {
    try {
      const Json value = Json::parse(platform::unprotect(read_text(directory / "oauth-client.secret")), nullptr, false);
      OwnClient client{text_field(value, "id"), text_field(value, "secret")};
      if (client.id.empty() || client.secret.empty()) return std::nullopt;
      return client;
    } catch (const Error&) {
      return std::nullopt;
    }
  }

  // Идентификатор этой установки: вход привязывается к устройству и не вытесняет входы других программ.
  std::string device_id() const {
    const fs::path file = directory / "device.json";
    if (const auto saved = try_read_json(file)) {
      const std::string id = text_field(*saved, "deviceId");
      if (is_uuid(id)) return id;
    }
    const std::string id = new_uuid();
    fs::create_directories(directory);
    write_json_atomic(file, Json{{"deviceId", id}});
    return id;
  }

  bool renewable(const Record& record, const std::optional<OwnClient>& own) const {
    return own && !record.refresh.empty() && record.client_id == own->id;
  }
  static int64_t renewal_due(const Record& record) {
    const int64_t lifetime = record.expires_at - record.issued_at;
    if (!record.expires_at || lifetime <= 0) return 0;
    const int64_t margin = std::clamp<int64_t>(lifetime / 10, 60, kDay);
    return std::min(record.issued_at + kRenewEvery, record.expires_at - margin);
  }
  bool expired(const Record& record) const { return record.expires_at && clock.now() >= record.expires_at; }

  std::shared_ptr<Gate> gate(const std::string& id) {
    std::lock_guard guard(mutex);
    auto& entry = gates[id];
    if (!entry) entry = std::make_shared<Gate>();
    return entry;
  }

  Account describe(const Record& record, const std::optional<OwnClient>& own) {
    Account account;
    account.id = record.id;
    account.login = record.login;
    account.expires_at = record.expires_at;
    account.renewable = renewable(record, own);
    account.next_renewal_at = account.renewable ? renewal_due(record) : 0;
    const int64_t now = clock.now();
    if (record.needs_login || (record.expires_at && now >= record.expires_at)) account.state = State::needs_login;
    else if (!account.renewable && record.expires_at && record.expires_at - now < kWarnBefore) account.state = State::expiring_soon;
    {
      std::lock_guard guard(mutex);
      if (const auto it = gates.find(record.id); it != gates.end()) account.note = it->second->note;
    }
    return account;
  }

  [[noreturn]] void demand_login(const std::string& id) const {
    throw NeedsLogin(id, "Яндекс просит войти снова. Очередь продолжит работу после входа в этот аккаунт.");
  }

  struct CredentialUpdate {
    std::optional<Record> current;
    bool matched;
  };

  // Сетевой ответ может менять только совпадающие незаблокированные учётные данные.
  template <typename Change>
  CredentialUpdate update_credentials_if_current(const Access& expected, Change change) const {
    const auto guard = lock(expected.account_id);
    auto current = load(expected.account_id);
    const bool matched = current && current->matches(expected);
    if (matched && !current->needs_login && change(*current)) save(*current);
    return {std::move(current), matched};
  }

  // Устаревший ответ не должен ни подтверждать, ни блокировать новый вход.
  std::optional<Record> finish_check(const Access& checked, bool rejected) const {
    auto result = update_credentials_if_current(checked, [rejected](Record& current) {
      if (!rejected) return false;
      current.needs_login = true;
      return true;
    });
    if (!result.matched) return std::nullopt;
    return std::move(result.current);
  }

  network::Response post_token(network::Fields form, CancelToken* cancel) const {
    network::Request request;
    request.method = "POST";
    request.url = kTokenUrl;
    request.headers = {{"Content-Type", "application/x-www-form-urlencoded"}};
    request.body = network::form_encode(form);
    return transport.send(request, cancel);
  }
  network::Response get_identity(const std::string& access, CancelToken* cancel) const {
    network::Request request;
    request.url = kInfoUrl;
    request.headers = {{"Authorization", "OAuth " + access}};
    return transport.send(request, cancel);
  }

  // Только 401 и 403 допускают восстановление. Другие сбои не свидетельствуют об отзыве доступа.
  std::optional<Identity> checked_profile(const std::string& token, CancelToken* cancel) const {
    const auto response = get_identity(token, cancel);
    if (response.status == 401 || response.status == 403) return std::nullopt;
    if (response.status != 200)
      throw network::NetworkError("Не удалось проверить вход в Яндекс: HTTP " + std::to_string(response.status) + ".");
    auto profile = parse_identity(response.body);
    if (profile.id.empty() || profile.id.find_first_of(" \t\r\n") != std::string::npos)
      throw network::NetworkError("Яндекс ID вернул некорректный профиль. Повторите проверку позже.");
    return profile;
  }

  // Сохраняет новый вход. Поколение продолжает счёт существующей записи того же пользователя.
  Record store_login(Record record) const {
    const auto guard = lock(record.id);
    const auto existing = load(record.id);
    record.generation = existing ? existing->generation + 1 : 1;
    record.needs_login = false;
    save(record);
    return record;
  }

  // Один обмен refresh-токена. force — продлевать, даже если срок планового продления не подошёл.
  Access renew(const Access& seen, bool force, CancelToken* cancel) {
    const auto& id = seen.account_id;
    const std::shared_ptr<Gate> gate_ptr = gate(id);
    std::lock_guard flight(gate_ptr->flight);
    const Record record = require(id);
    const auto own = own_client();
    const int64_t now = clock.now();
    if (record.needs_login) demand_login(id);
    // Пока этот поток ждал, вход уже продлил другой поток или другой экземпляр программы.
    if (!record.matches(seen)) return record.credentials();
    if (!renewable(record, own)) {
      if (!force && !expired(record)) return seen;
      finish_check(seen, true);
      demand_login(id);
    }
    if (!force && now < gate_ptr->retry_not_before && !expired(record)) return seen;

    // После сетевого ожидания прежний доступ уже мог быть заблокирован в другом окне.
    const auto still_valid = [&]() -> std::optional<Access> {
      if (force) return std::nullopt;
      const auto latest = require(id);
      if (latest.needs_login) demand_login(id);
      if (expired(latest)) return std::nullopt;
      return latest.credentials();
    };
    const auto failed = [&](const std::string& reason) {
      gate_ptr->failures++;
      const int64_t delay = std::min<int64_t>(kMaxRetry, kFirstRetry << std::min(gate_ptr->failures - 1, 6));
      gate_ptr->retry_not_before = now + delay;
      std::lock_guard guard(mutex);  // note читает describe из других потоков
      gate_ptr->note = reason;
    };
    network::Response response;
    try {
      response = post_token({{"grant_type", "refresh_token"},
                             {"refresh_token", record.refresh},
                             {"client_id", own->id},
                             {"client_secret", own->secret}},
                            cancel);
    } catch (const network::NetworkError& failure) {
      failed(failure.what());
      // Ещё действующий доступ можно использовать до конца его срока.
      if (auto valid = still_valid()) return *valid;
      throw;
    }
    const Json reply = Json::parse(response.body, nullptr, false);
    const std::string access = text_field(reply, "access_token");
    if (response.status == 200 && !access.empty()) {
      Record renewed = record;
      renewed.access = access;
      if (const std::string refresh = text_field(reply, "refresh_token"); !refresh.empty()) renewed.refresh = refresh;
      renewed.issued_at = now;
      const int64_t lifetime = number_field(reply, "expires_in");
      renewed.expires_at = lifetime > 0 ? now + lifetime : 0;
      renewed.generation = record.generation + 1;
      const auto result = update_credentials_if_current(seen, [&](Record& current) {
        current = std::move(renewed);
        return true;
      });
      if (!result.current) throw Error("Аккаунт удалён.");
      if (result.current->needs_login) demand_login(id);
      if (result.matched) {
        gate_ptr->failures = 0;
        gate_ptr->retry_not_before = 0;
        std::lock_guard guard(mutex);
        gate_ptr->note.clear();
      }
      return result.current->credentials();
    }
    const std::string error = text_field(reply, "error");
    if (error == "invalid_grant") {
      // Refresh-токен мог только что использовать другой экземпляр программы. Его результат появится
      // на диске с небольшой задержкой, поэтому отказ не считается окончательным сразу.
      for (int attempt = 0; attempt < 15; attempt++) {
        if (const auto disk = load(id); disk && !disk->matches(seen) && !disk->needs_login)
          return disk->credentials();
        if (cancel) cancel->check();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
      finish_check(seen, true);
      demand_login(id);
    }
    const std::string reason = error == "invalid_client"
                                   ? "Яндекс отклонил секрет своей регистрации OAuth. Проверьте ID и секрет приложения."
                                   : "Яндекс не продлил вход: HTTP " + std::to_string(response.status) +
                                         (error.empty() ? "" : " " + error) + ".";
    failed(reason);
    if (auto valid = still_valid()) return *valid;
    if (error == "invalid_client") throw Error(reason);
    throw network::NetworkError(reason);
  }
};

Accounts::Accounts(fs::path directory, network::Transport& transport, const Clock& clock)
    : impl_(std::make_shared<Impl>(std::move(directory), transport, clock)) {}

std::vector<Account> Accounts::list() const {
  std::vector<Account> accounts;
  const auto own = impl_->own_client();
  std::error_code error;
  for (fs::directory_iterator it(impl_->directory, error), end; !error && it != end; it.increment(error)) {
    if (it->path().extension() != ".account") continue;
    if (const auto record = impl_->load_file(it->path())) accounts.push_back(impl_->describe(*record, own));
  }
  std::sort(accounts.begin(), accounts.end(), [](const Account& a, const Account& b) { return a.login < b.login; });
  return accounts;
}

std::optional<Account> Accounts::find(const std::string& id) const {
  const auto record = impl_->load(id);
  if (!record) return std::nullopt;
  return impl_->describe(*record, impl_->own_client());
}

Accounts::LoginRequest Accounts::begin_login() {
  const auto own = impl_->own_client();
  Pending pending{base64url(platform::random_bytes(32)), own ? own->id : kBuiltInClient};
  const std::string state = new_uuid();
  const std::string challenge = base64url(hex_decode(sha256_hex(pending.verifier)));
  const std::string url = "https://oauth.yandex.ru/authorize?" +
                          network::form_encode({{"client_id", pending.client_id},
                                                {"response_type", "code"},
                                                {"redirect_uri", kRedirect},
                                                {"force_confirm", "1"},
                                                {"state", state},
                                                {"code_challenge", challenge},
                                                {"code_challenge_method", "S256"},
                                                {"device_id", impl_->device_id()},
                                                {"device_name", "VOT"}});
  std::lock_guard guard(impl_->mutex);
  impl_->pending[state] = std::move(pending);
  return {state, url};
}

Accounts::LoginResult Accounts::complete_login(const std::string& state, const std::string& code,
                                               const std::string& expected_id, CancelToken* cancel) {
  Pending pending;
  {
    std::lock_guard guard(impl_->mutex);
    const auto it = impl_->pending.find(state);
    if (it == impl_->pending.end()) throw Error("Запрос входа уже закрыт. Начните вход заново.");
    pending = it->second;
  }
  if (code.empty() || code.size() > 512 || code.find_first_of(" \t\r\n") != std::string::npos)
    throw Error("Введите код подтверждения, показанный Яндексом.");

  const auto own = impl_->own_client();
  network::Fields form{{"client_id", pending.client_id},
                       {"grant_type", "authorization_code"},
                       {"code", code},
                       {"code_verifier", pending.verifier},
                       {"redirect_uri", kRedirect},
                       {"device_id", impl_->device_id()},
                       {"device_name", "VOT"}};
  if (own && own->id == pending.client_id) form.push_back({"client_secret", own->secret});
  const int64_t now = impl_->clock.now();
  const network::Response response = impl_->post_token(form, cancel);
  const Json reply = Json::parse(response.body, nullptr, false);
  Record record;
  record.access = text_field(reply, "access_token");
  if (response.status != 200 || record.access.empty()) {
    const std::string error = text_field(reply, "error");
    throw Error("Яндекс не принял код" + (error.empty() ? " (HTTP " + std::to_string(response.status) + ")" : ": " + error) +
                ". Получите новый код и повторите.");
  }
  record.refresh = text_field(reply, "refresh_token");
  record.client_id = pending.client_id;
  record.issued_at = now;
  const int64_t lifetime = number_field(reply, "expires_in");
  record.expires_at = lifetime > 0 ? now + lifetime : 0;

  const network::Response who = impl_->get_identity(record.access, cancel);
  const auto identity = parse_identity(who.body);
  record.id = identity.id;
  record.login = identity.login;
  if (who.status != 200 || record.id.empty())
    throw Error("Яндекс ID не подтвердил вход (HTTP " + std::to_string(who.status) + "). Повторите вход.");

  {
    std::lock_guard guard(impl_->mutex);
    impl_->pending.erase(state);
    if (!expected_id.empty() && record.id != expected_id) {
      // Вошёл другой пользователь: исходный аккаунт и его задания остаются как были.
      impl_->other_users[state] = record;
      Account preview;
      preview.id = record.id;
      preview.login = record.login;
      preview.expires_at = record.expires_at;
      return {LoginOutcome::other_user, preview};
    }
  }
  const bool existed = impl_->load(record.id).has_value();
  const Record stored = impl_->store_login(record);
  {
    std::lock_guard guard(impl_->mutex);
    impl_->gates.erase(stored.id);  // прежние неудачи продления к новому входу не относятся
  }
  return {existed ? LoginOutcome::updated : LoginOutcome::added, impl_->describe(stored, own)};
}

Account Accounts::accept_other_user(const std::string& state) {
  Record record;
  {
    std::lock_guard guard(impl_->mutex);
    const auto it = impl_->other_users.find(state);
    if (it == impl_->other_users.end()) throw Error("Этот вход уже обработан.");
    record = it->second;
    impl_->other_users.erase(it);
  }
  return impl_->describe(impl_->store_login(record), impl_->own_client());
}

void Accounts::cancel_login(const std::string& state) {
  std::lock_guard guard(impl_->mutex);
  impl_->pending.erase(state);
  impl_->other_users.erase(state);
}

void Accounts::remove(const std::string& id) {
  {
    const auto guard = impl_->lock(id);
    std::error_code ignored;
    fs::remove(impl_->record_file(id), ignored);
  }
  std::lock_guard guard(impl_->mutex);
  impl_->gates.erase(id);
}

Access Accounts::acquire(const std::string& id, CancelToken* cancel) {
  const Record record = impl_->require(id);
  if (record.needs_login) impl_->demand_login(id);
  const auto own = impl_->own_client();
  if (impl_->renewable(record, own)) {
    const int64_t due = Impl::renewal_due(record);
    if (due && impl_->clock.now() >= due) return impl_->renew(record.credentials(), false, cancel);
  }
  if (impl_->expired(record)) {
    impl_->finish_check(record.credentials(), true);
    impl_->demand_login(id);
  }
  return record.credentials();
}

Access Accounts::recover(const Access& rejected, CancelToken* cancel) {
  return impl_->renew(rejected, true, cancel);
}

void Accounts::maintain(CancelToken* cancel) {
  const auto own = impl_->own_client();
  std::vector<Record> due;
  std::error_code error;
  for (fs::directory_iterator it(impl_->directory, error), end; !error && it != end; it.increment(error)) {
    if (it->path().extension() != ".account") continue;
    const auto record = impl_->load_file(it->path());
    if (!record || record->needs_login || !impl_->renewable(*record, own)) continue;
    const int64_t when = Impl::renewal_due(*record);
    if (when && impl_->clock.now() >= when) due.push_back(*record);
  }
  for (const Record& record : due) {
    try {
      impl_->renew(record.credentials(), false, cancel);
    } catch (const Cancelled&) {
      throw;
    } catch (const std::exception&) {
      // Причина остаётся в note аккаунта; следующая попытка — по расписанию повторов.
    }
  }
}

Account Accounts::check(const std::string& id, CancelToken* cancel) {
  std::optional<Record> checked;
  try {
    Access access = acquire(id, cancel);
    auto profile = impl_->checked_profile(access.token, cancel);
    if (!profile) {
      access = recover(access, cancel);
      profile = impl_->checked_profile(access.token, cancel);
    }
    checked = impl_->finish_check(access, !profile || profile->id != id);
  } catch (const NeedsLogin&) {
    // Успешный вход в другом окне мог уже снять пометку. Его мы не проверяли.
    auto current = impl_->require(id);
    if (current.needs_login) checked = std::move(current);
  }
  if (!checked) throw Error("Вход изменился во время проверки. Повторите проверку.");
  return impl_->describe(*checked, impl_->own_client());
}

void Accounts::set_own_client(const std::optional<OwnClient>& client) {
  const fs::path file = impl_->directory / "oauth-client.secret";
  if (!client) {
    std::error_code ignored;
    fs::remove(file, ignored);
    return;
  }
  const auto clean = [](std::string text) {
    const auto first = text.find_first_not_of(" \t\r\n"), last = text.find_last_not_of(" \t\r\n");
    return first == std::string::npos ? std::string() : text.substr(first, last - first + 1);
  };
  const OwnClient value{clean(client->id), clean(client->secret)};
  if (value.id.empty() || value.secret.empty()) throw Error("Укажите ID и секрет приложения из кабинета Яндекс OAuth.");
  fs::create_directories(impl_->directory);
  write_file_atomic(file, platform::protect(Json{{"id", value.id}, {"secret", value.secret}}.dump()));
}

std::string Accounts::own_client_id() const {
  const auto own = impl_->own_client();
  return own ? own->id : std::string();
}

static std::string date_text(int64_t time) {
  const std::time_t seconds = std::time_t(time);
  std::tm utc{};
#ifdef _WIN32
  gmtime_s(&utc, &seconds);
#else
  gmtime_r(&seconds, &utc);
#endif
  char text[32];
  std::snprintf(text, sizeof text, "%02d.%02d.%04d", utc.tm_mday, utc.tm_mon + 1, utc.tm_year + 1900);
  return text;
}

std::string describe_state(const Account& account, int64_t now) {
  std::string text;
  if (account.state == State::needs_login) {
    text = "нужен вход";
  } else if (!account.expires_at) {
    text = "доступ действует, срок неизвестен (вход перенесён из прежней версии)";
  } else if (account.renewable) {
    text = "действует до " + date_text(account.expires_at) + ", продлевается автоматически";
    if (account.next_renewal_at) text += ", следующее продление " + date_text(std::max(account.next_renewal_at, now));
  } else if (account.state == State::expiring_soon) {
    text = "истекает через " + std::to_string(std::max<int64_t>(1, (account.expires_at - now + kDay - 1) / kDay)) +
           " дн. Войдите заново заранее, чтобы партия не остановилась";
  } else {
    text = "действует до " + date_text(account.expires_at);
  }
  if (!account.note.empty()) text += ". " + account.note;
  return text;
}

}  // namespace vot::accounts
