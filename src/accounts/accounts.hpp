// Аккаунты Яндекс ID: вход через системный браузер с PKCE, хранение под DPAPI, сроки и продление.
// Потребитель (окно, очередь) видит только имя, состояние и получает действительный доступ по ID аккаунта.
//
// Проба 10.12.2026 показала: встроенная регистрация OAuth выдаёт вход на 365 дней, но обновление токена
// требует секрет приложения. Поэтому по умолчанию вход не продлевается автоматически: приложение следит
// за сроком и просит войти снова. Автопродление работает со своей регистрацией OAuth, секрет которой
// хранится только на этом компьютере (set_own_client).
#pragma once

#include "../core/platform.hpp"
#include "../network/transport.hpp"

namespace vot::accounts {

// Время в секундах UTC. Подменяется в тестах.
class Clock {
 public:
  virtual ~Clock() = default;
  virtual int64_t now() const = 0;
};
class SystemClock : public Clock {
 public:
  int64_t now() const override;
};

// Яндекс требует участия пользователя: вход отозван, истёк или не может быть продлён.
struct NeedsLogin : Error {
  NeedsLogin(std::string id, const std::string& message) : Error(message), account_id(std::move(id)) {}
  std::string account_id;
};

enum class State { ok, expiring_soon, needs_login };

struct Account {
  std::string id;     // идентификатор пользователя Яндекс ID; не меняется при повторном входе
  std::string login;
  State state = State::ok;
  int64_t expires_at = 0;       // 0 — срок неизвестен (вход перенесён из прежней версии)
  bool renewable = false;       // вход продлевается автоматически
  int64_t next_renewal_at = 0;  // когда запланировано продление; 0 — не запланировано
  std::string note;             // последняя причина, по которой продление не удалось
};

// Краткоживущий доступ для запроса. generation отличает более свежий вход от отвергнутого.
struct Access {
  std::string account_id;
  std::string token;
  uint64_t generation = 0;
};

struct OwnClient {
  std::string id;
  std::string secret;
};

class Accounts {
 public:
  // directory — каталог записей (state\accounts). Записи шифруются DPAPI и заменяются атомарно.
  Accounts(fs::path directory, network::Transport& transport, const Clock& clock);

  std::vector<Account> list() const;
  std::optional<Account> find(const std::string& id) const;

  // Вход. Каждый запрос получает свой state и свой PKCE-верификатор; запросы завершаются в любом порядке.
  struct LoginRequest {
    std::string state;
    std::string url;  // открыть в системном браузере
  };
  LoginRequest begin_login();
  enum class LoginOutcome { added, updated, other_user };
  struct LoginResult {
    LoginOutcome outcome;
    Account account;
  };
  // code — код, показанный Яндексом. expected_id задаётся при повторном входе в конкретный аккаунт:
  // если вошёл другой пользователь, записи не меняются (other_user), а accept_other_user добавляет его отдельно.
  // При отказе Яндекса бросает Error; запрос остаётся открытым для новой попытки.
  LoginResult complete_login(const std::string& state, const std::string& code, const std::string& expected_id = {},
                             CancelToken* cancel = nullptr);
  Account accept_other_user(const std::string& state);
  void cancel_login(const std::string& state);

  // Сверяет ID профиля с сохранённым аккаунтом. При 401/403 допускается одно восстановление.
  // Чужой ID или повторный отказ блокирует выдачу доступа до нового входа (needs_login).
  // При сбое сети или некорректном профиле бросает NetworkError без блокировки и отката продления.
  // Если во время проверки вход сменился, устаревший результат не применяется (Error).
  Account check(const std::string& id, CancelToken* cancel = nullptr);
  void remove(const std::string& id);

  // Действительный доступ. При необходимости продлевает вход; одновременные вызовы приводят к одному обмену.
  // Бросает NeedsLogin, когда нужен повторный вход, и NetworkError, когда срок истёк, а сеть недоступна.
  Access acquire(const std::string& id, CancelToken* cancel = nullptr);
  // Сервер отверг доступ rejected. Возвращает более свежий доступ, если он уже есть или получен одним
  // продлением; иначе помечает аккаунт и бросает NeedsLogin.
  Access recover(const Access& rejected, CancelToken* cancel = nullptr);
  // Плановое продление всех аккаунтов, которым пора. Вызывается по таймеру и после сна. Ошибок не бросает.
  void maintain(CancelToken* cancel = nullptr);

  // Своя регистрация OAuth. Новые входы идут через неё и продлеваются автоматически. nullopt — встроенная.
  void set_own_client(const std::optional<OwnClient>& client);
  std::string own_client_id() const;

 private:
  struct Record;
  struct Pending;
  struct Gate;
  struct Impl;
  std::shared_ptr<Impl> impl_;
};

// Состояние аккаунта одной строкой для окна и консоли: срок, продление, необходимость входа.
std::string describe_state(const Account& account, int64_t now);

}  // namespace vot::accounts
