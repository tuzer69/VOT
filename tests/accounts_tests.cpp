// Проверки этапа 2: аккаунты, сроки и продление входа. Яндекс и часы подменены, сеть не нужна.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <functional>
#include <thread>

#include "../src/accounts/batch_gateway.hpp"
#include "../src/accounts/accounts.hpp"
#include "fake_yandex.hpp"
#include "harness.hpp"

using namespace vot;
using namespace vot::testing;
using accounts::Accounts;
using accounts::State;

namespace {

struct Bench {
  fs::path root;
  FakeYandex yandex;
  FakeClock clock;
  Bench() {
    root = fs::temp_directory_path() / from_utf8("vot-а-" + new_uuid().substr(0, 8));
    fs::create_directories(root);
  }
  ~Bench() { platform::remove_tree(root); }
  fs::path directory() const { return root / "accounts"; }
  Accounts open() { return Accounts(directory(), yandex, clock); }
  Accounts open_renewable() {
    Accounts store = open();
    yandex.secret = "test-secret";
    store.set_own_client(accounts::OwnClient{"test-client", yandex.secret});
    return store;
  }
  accounts::Account login(Accounts& store, const std::string& user, const std::string& name) {
    const auto request = store.begin_login();
    return store.complete_login(request.state, yandex.authorize(request.url, user, name)).account;
  }
  std::string all_bytes() const {
    std::string bytes;
    for (const auto& entry : fs::recursive_directory_iterator(directory()))
      if (entry.is_regular_file()) bytes += read_text(entry.path());
    return bytes;
  }
};

template <typename Exception, typename Action>
bool throws(Action action) {
  try {
    action();
  } catch (const Exception&) {
    return true;
  }
  return false;
}

TEST(identity_mismatch_blocks_access_until_relogin_even_after_reopening) {
  Bench b;
  Accounts store = b.open_renewable();
  b.login(store, "1001", "anna");
  const auto access = store.acquire("1001");
  b.yandex.on_profile = [](network::Response) {
    return FakeYandex::json(200, Json{{"id", "2002"}, {"login", "anna"}});
  };
  CHECK(store.check("1001").state == State::needs_login);
  Accounts reopened = b.open();
  CHECK_EQ(reopened.list().size(), 1u);
  CHECK(!reopened.find("2002"));
  CHECK(throws<accounts::NeedsLogin>([&] { reopened.acquire("1001"); }));
  CHECK(throws<accounts::NeedsLogin>([&] { reopened.recover(access); }));
  CHECK_EQ(b.yandex.refresh_calls.load(), 0);

  b.yandex.on_profile = {};
  b.login(reopened, "1001", "anna");
  CHECK(reopened.check("1001").state == State::ok);
  CHECK(reopened.acquire("1001").token != access.token);
}

TEST(identity_mismatch_after_recovery_blocks_only_the_renewed_account) {
  Bench b;
  Accounts store = b.open_renewable();
  b.login(store, "1001", "anna");
  b.login(store, "1002", "boris");
  const auto backup = store.acquire("1002");
  b.yandex.revoke_access(store.acquire("1001").token);
  b.yandex.on_profile = [](network::Response reply) {
    if (reply.status != 200) return reply;
    return FakeYandex::json(200, Json{{"id", "1002"}, {"login", "boris"}});
  };
  CHECK(store.check("1001").state == State::needs_login);
  CHECK(throws<accounts::NeedsLogin>([&] { store.acquire("1001"); }));
  CHECK_EQ(b.yandex.refresh_calls.load(), 1);

  accounts::BatchGateway gateway(store);
  CancelToken cancel;
  CHECK(throws<jobs::LoginRequired>([&] { gateway.acquire("1001", cancel); }));
  gateway.allow_fallback(true);
  const auto used = gateway.acquire("1001", cancel);
  CHECK_EQ(used.account, "1002");
  CHECK(used.token == backup.token);
  CHECK_EQ(b.yandex.refresh_calls.load(), 1);
}

TEST(identity_bad_profile_does_not_block_the_saved_account) {
  Bench b;
  Accounts store = b.open();
  b.login(store, "1001", "anna");
  const auto access = store.acquire("1001");
  for (const char* body : {"{", "{}", R"({"id":""})", R"({"id":false})", R"({"id":"  "})"}) {
    b.yandex.on_profile = [body](network::Response reply) {
      reply.body = body;
      return reply;
    };
    CHECK(throws<network::NetworkError>([&] { store.check("1001"); }));
    CHECK(b.open().acquire("1001").token == access.token);
  }
  b.yandex.on_profile = [](network::Response) {
    return FakeYandex::json(200, Json{{"id", 1001}, {"login", "renamed"}});
  };
  CHECK(store.check("1001").state == State::ok);
}

TEST(identity_unavailable_never_confirms_or_blocks_access) {
  for (bool after_renewal : {false, true}) {
    Bench b;
    Accounts store = b.open_renewable();
    b.login(store, "1001", "anna");
    for (int status : {429, 503}) {
      const auto first = store.acquire("1001");
      if (after_renewal) b.yandex.revoke_access(first.token);
      b.yandex.on_profile = [status](network::Response reply) {
        return reply.status == 200 ? FakeYandex::json(status, Json::object()) : reply;
      };
      CHECK(throws<network::NetworkError>([&] { store.check("1001"); }));
      CHECK_EQ(b.open().acquire("1001").generation, first.generation + (after_renewal ? 1 : 0));
    }
    CHECK_EQ(b.yandex.refresh_calls.load(), after_renewal ? 2 : 0);
  }
}

TEST(identity_only_retries_once_on_rejection) {
  for (int status : {200, 403}) {
    Bench b;
    Accounts store = b.open_renewable();
    b.login(store, "1001", "anna");
    int checks = 0;
    b.yandex.on_profile = [&](network::Response reply) {
      if (++checks == 1 || status == 403) return FakeYandex::json(403, Json::object());
      return reply;
    };
    const auto expected = status == 200 ? State::ok : State::needs_login;
    CHECK(store.check("1001").state == expected);
    CHECK(b.open().find("1001").value().state == expected);
    CHECK_EQ(checks, 2);
    CHECK_EQ(b.yandex.refresh_calls.load(), 1);
  }
}

TEST(identity_interrupted_recheck_preserves_renewal) {
  for (bool cancelled : {false, true}) {
    Bench b;
    Accounts store = b.open_renewable();
    b.login(store, "1001", "anna");
    const auto first = store.acquire("1001");
    b.yandex.revoke_access(first.token);
    CancelToken cancel;
    b.yandex.on_profile = [&](network::Response reply) {
      if (reply.status != 200) return reply;
      if (cancelled) {
        cancel.cancel();
        cancel.check();
      }
      throw network::NetworkError("Связь прервана.");
    };
    const auto check = [&] { store.check("1001", &cancel); };
    if (cancelled) CHECK(throws<Cancelled>(check));
    else CHECK(throws<network::NetworkError>(check));
    CHECK(b.open().acquire("1001").generation > first.generation);
    CHECK_EQ(b.yandex.refresh_calls.load(), 1);
  }
}

TEST(identity_misplaced_record_cannot_block_another_account) {
  Bench b;
  Accounts store = b.open();
  b.login(store, "1001", "anna");
  b.login(store, "1002", "boris");
  const auto other = store.acquire("1002");
  // После восстановления из копии под именем первого аккаунта оказалась запись второго.
  fs::copy_file(b.directory() / "1002.account", b.directory() / "1001.account", fs::copy_options::overwrite_existing);
  CHECK(throws<Error>([&] { store.check("1001"); }));
  CHECK(store.acquire("1002").token == other.token);
}

TEST(identity_late_mismatch_cannot_block_or_confirm_a_new_login) {
  for (bool remove_first : {false, true}) {
    Bench b;
    Accounts store = b.open();
    b.login(store, "1001", "anna");
    const auto original = store.acquire("1001");
    bool replaced = false;
    b.yandex.on_profile = [&](network::Response reply) {
      if (replaced) return reply;
      replaced = true;
      auto other = b.open();
      if (remove_first) other.remove("1001");
      b.login(other, "1001", "anna");
      return FakeYandex::json(200, Json{{"id", "2002"}});
    };
    // Устаревший ответ не даёт оснований подтвердить вход, который не проверялся.
    CHECK(throws<Error>([&] { store.check("1001"); }));
    CHECK(replaced);
    CHECK(store.acquire("1001").token != original.token);
    CHECK(store.check("1001").state == State::ok);
  }
}

TEST(identity_late_rejection_rechecks_the_recreated_login) {
  Bench b;
  Accounts store = b.open();
  b.login(store, "1001", "anna");
  bool signing_in = false;
  int checks = 0;
  b.yandex.on_profile = [&](network::Response reply) {
    if (signing_in || ++checks > 1) return reply;
    auto other = b.open();
    other.remove("1001");
    signing_in = true;
    b.login(other, "1001", "anna");
    signing_in = false;
    // У новой записи снова первое поколение. Отказ относится к прежнему токену.
    return FakeYandex::json(401, Json::object());
  };
  CHECK(store.check("1001").state == State::ok);
  CHECK_EQ(checks, 2);
  CHECK_EQ(b.yandex.refresh_calls.load(), 0);
}

TEST(identity_block_survives_an_inflight_refresh) {
  Bench b;
  Accounts store = b.open_renewable(), other = b.open();
  b.login(store, "1001", "anna");
  const auto first = store.acquire("1001");
  b.yandex.on_profile = [](network::Response) {
    return FakeYandex::json(200, Json{{"id", "2002"}});
  };
  // Другое окно завершает проверку между отправкой запроса продления и его ответом.
  b.yandex.before_refresh_reply = [&] {
    CHECK(other.check("1001").state == State::needs_login);
  };
  CHECK(throws<accounts::NeedsLogin>([&] { store.recover(first); }));
  CHECK(throws<accounts::NeedsLogin>([&] { b.open().acquire("1001"); }));
  CHECK_EQ(b.yandex.refresh_calls.load(), 1);
}

TEST(blocked_new_login_cannot_supply_access_to_an_inflight_refresh) {
  Bench b;
  Accounts store = b.open_renewable(), other = b.open();
  b.login(store, "1001", "anna");
  const auto original = store.acquire("1001");

  b.yandex.before_refresh_reply = [&] {
    b.login(other, "1001", "anna");
    const auto current = other.acquire("1001");
    CHECK(current.token != original.token);
    CHECK(current.generation > original.generation);
    b.yandex.on_profile = [](network::Response) {
      return FakeYandex::json(200, Json{{"id", "2002"}});
    };
    CHECK(other.check("1001").state == State::needs_login);
  };

  CHECK(throws<accounts::NeedsLogin>([&] { store.recover(original); }));
  Accounts reopened = b.open();
  CHECK(reopened.find("1001").value().state == State::needs_login);
  CHECK(throws<accounts::NeedsLogin>([&] { reopened.acquire("1001"); }));
  CHECK_EQ(b.yandex.refresh_calls.load(), 1);
}

TEST(inflight_refresh_returns_the_newer_login) {
  Bench b;
  Accounts store = b.open_renewable(), other = b.open();
  b.login(store, "1001", "anna");
  const auto original = store.acquire("1001");
  accounts::Access newer;

  b.yandex.before_refresh_reply = [&] {
    b.login(other, "1001", "anna");
    newer = other.acquire("1001");
    CHECK(newer.token != original.token);
    CHECK(newer.generation > original.generation);
  };

  const auto recovered = store.recover(original);
  CHECK_EQ(recovered.account_id, newer.account_id);
  CHECK(recovered.token == newer.token);
  CHECK_EQ(recovered.generation, newer.generation);
  const auto saved = b.open().acquire("1001");
  CHECK(saved.token == newer.token);
  CHECK_EQ(saved.generation, newer.generation);
  CHECK_EQ(b.yandex.refresh_calls.load(), 1);
}

TEST(identity_block_survives_failed_scheduled_renewal) {
  Bench b;
  Accounts store = b.open_renewable();
  FakeClock earlier;
  Accounts other(b.directory(), b.yandex, earlier);
  b.login(store, "1001", "anna");
  b.clock.time = kStart + 91 * kDay;
  b.yandex.refresh_error = "temporarily_unavailable";
  b.yandex.on_profile = [](network::Response) {
    return FakeYandex::json(200, Json{{"id", "2002"}});
  };
  b.yandex.before_refresh_reply = [&] {
    CHECK(other.check("1001").state == State::needs_login);
  };
  // При сбое продления нельзя возвращать прежний доступ, даже если его срок ещё не вышел.
  CHECK(throws<accounts::NeedsLogin>([&] { store.acquire("1001"); }));
  CHECK(throws<accounts::NeedsLogin>([&] { b.open().acquire("1001"); }));
  CHECK_EQ(b.yandex.refresh_calls.load(), 1);
}

TEST(two_logins_complete_in_any_order_and_survive_restart) {
  Bench b;
  {
    Accounts store = b.open();
    const auto first = store.begin_login(), second = store.begin_login();
    CHECK(first.state != second.state);
    CHECK(contains(first.url, "code_challenge_method=S256"));
    CHECK(contains(first.url, "device_id="));
    const std::string code_a = b.yandex.authorize(first.url, "1001", "anna");
    const std::string code_b = b.yandex.authorize(second.url, "1002", "boris");
    // Второй запрос завершается первым.
    CHECK(store.complete_login(second.state, code_b).outcome == Accounts::LoginOutcome::added);
    const std::string before = b.all_bytes();
    // Чужой код не подходит к верификатору и не меняет ничьих данных.
    CHECK(throws<Error>([&] { store.complete_login(first.state, "wrongcode"); }));
    CHECK(throws<Error>([&] { store.complete_login(first.state, "with space"); }));
    CHECK_EQ(b.all_bytes(), before);
    const auto added = store.complete_login(first.state, code_a);
    CHECK(added.outcome == Accounts::LoginOutcome::added);
    CHECK_EQ(added.account.login, "anna");
    CHECK_EQ(added.account.expires_at, kStart + 365 * kDay);
    CHECK(throws<Error>([&] { store.complete_login(first.state, code_a); }));  // запрос закрыт
  }
  // Записи зашифрованы и переживают перезапуск.
  CHECK(!contains(b.all_bytes(), "access-"));
  CHECK(!contains(b.all_bytes(), "refresh-"));
  Accounts reopened = b.open();
  const auto list = reopened.list();
  CHECK_EQ(list.size(), 2u);
  CHECK_EQ(list[0].login, "anna");
  CHECK_EQ(list[1].login, "boris");
  CHECK(contains(reopened.acquire("1001").token, "access-"));
  CHECK(reopened.acquire("1001").token != reopened.acquire("1002").token);
  // Удаление одного аккаунта не трогает другой.
  reopened.remove("1001");
  CHECK_EQ(reopened.list().size(), 1u);
  CHECK(throws<Error>([&] { reopened.acquire("1001"); }));
  CHECK(contains(reopened.acquire("1002").token, "access-"));
}

TEST(relogin_updates_the_same_account_and_another_user_is_offered_separately) {
  Bench b;
  Accounts store = b.open();
  b.login(store, "1001", "anna");
  const accounts::Access old_access = store.acquire("1001");
  // Повторный вход того же пользователя обновляет его запись.
  auto again = store.begin_login();
  const auto updated = store.complete_login(again.state, b.yandex.authorize(again.url, "1001", "anna"), "1001");
  CHECK(updated.outcome == Accounts::LoginOutcome::updated);
  CHECK_EQ(store.list().size(), 1u);
  const accounts::Access new_access = store.acquire("1001");
  CHECK(new_access.token != old_access.token);
  CHECK(new_access.generation > old_access.generation);
  // Вместо anna вошёл boris: запись anna не меняется, boris предлагается отдельным аккаунтом.
  auto other = store.begin_login();
  const auto mismatch = store.complete_login(other.state, b.yandex.authorize(other.url, "1002", "boris"), "1001");
  CHECK(mismatch.outcome == Accounts::LoginOutcome::other_user);
  CHECK_EQ(mismatch.account.login, "boris");
  CHECK_EQ(store.list().size(), 1u);
  CHECK_EQ(store.acquire("1001").token, new_access.token);
  CHECK_EQ(store.accept_other_user(other.state).login, "boris");
  CHECK_EQ(store.list().size(), 2u);
  CHECK(throws<Error>([&] { store.accept_other_user(other.state); }));
  // Отказ от такого входа ничего не добавляет.
  auto third = store.begin_login();
  store.complete_login(third.state, b.yandex.authorize(third.url, "1003", "vera"), "1001");
  store.cancel_login(third.state);
  CHECK_EQ(store.list().size(), 2u);
}

TEST(builtin_registration_tracks_the_term_and_waits_for_a_new_login) {
  Bench b;
  Accounts store = b.open();
  const auto account = b.login(store, "1001", "anna");
  CHECK(account.state == State::ok);
  CHECK(!account.renewable);
  CHECK_EQ(account.next_renewal_at, 0);
  // Встроенная регистрация не обновляет токен: запросов на обновление нет и после долгого сна.
  b.clock.time = kStart + 340 * kDay;
  CHECK(store.find("1001")->state == State::expiring_soon);
  CHECK(contains(store.acquire("1001").token, "access-"));
  store.maintain();
  CHECK_EQ(b.yandex.refresh_calls.load(), 0);
  b.clock.time = kStart + 366 * kDay;
  CHECK(throws<accounts::NeedsLogin>([&] { store.acquire("1001"); }));
  CHECK(store.find("1001")->state == State::needs_login);
  // Состояние «нужен вход» переживает перезапуск, а вход того же пользователя возвращает аккаунт в работу.
  Accounts reopened = b.open();
  CHECK(throws<accounts::NeedsLogin>([&] { reopened.acquire("1001"); }));
  auto request = reopened.begin_login();
  CHECK(reopened.complete_login(request.state, b.yandex.authorize(request.url, "1001", "anna"), "1001").outcome ==
        Accounts::LoginOutcome::updated);
  CHECK(reopened.find("1001")->state == State::ok);
  const accounts::Access access = reopened.acquire("1001");
  // Сервер отверг доступ раньше срока: без возможности продления остаётся ждать входа.
  b.yandex.revoke_access(access.token);
  CHECK(reopened.check("1001").state == State::needs_login);
  CHECK(throws<accounts::NeedsLogin>([&] { reopened.recover(access); }));
  CHECK_EQ(b.yandex.refresh_calls.load(), 0);
}

TEST(fallback_account_takes_over_only_when_the_pinned_one_needs_login) {
  Bench b;
  Accounts store = b.open();
  b.login(store, "1001", "anna");
  b.login(store, "1002", "boris");
  accounts::BatchGateway gateway(store);
  CancelToken cancel;
  const jobs::AccountAccess anna = gateway.acquire("1001", cancel);
  CHECK(anna.account.empty());
  b.yandex.revoke_access(anna.token);
  // Без разрешения партия ждёт входа в закреплённый аккаунт, как и раньше.
  CHECK(throws<jobs::LoginRequired>([&] { gateway.recover("1001", anna, cancel); }));

  // С разрешением она продолжает с другим действительным аккаунтом и сообщает об этом один раз.
  std::vector<std::pair<std::string, std::string>> switches;
  gateway.allow_fallback(true, [&](const std::string& from, const std::string& to) { switches.emplace_back(from, to); });
  const jobs::AccountAccess boris = gateway.recover("1001", anna, cancel);
  CHECK_EQ(boris.account, "1002");
  CHECK(boris.token != anna.token);
  CHECK_EQ(switches.size(), 1u);
  CHECK(switches[0] == std::make_pair(std::string("1001"), std::string("1002")));
  CHECK_EQ(gateway.acquire("1001", cancel).account, "1002");
  CHECK_EQ(switches.size(), 1u);

  // Запасной тоже отвергнут, действительных аккаунтов не осталось: нужен вход.
  b.yandex.revoke_access(boris.token);
  CHECK(throws<jobs::LoginRequired>([&] { gateway.recover("1001", boris, cancel); }));
  CHECK(throws<jobs::LoginRequired>([&] { gateway.acquire("1001", cancel); }));

  // Вход в закреплённый аккаунт возвращает партию к нему.
  const auto request = store.begin_login();
  store.complete_login(request.state, b.yandex.authorize(request.url, "1001", "anna"), "1001");
  const jobs::AccountAccess back = gateway.recover("1001", boris, cancel);
  CHECK(back.account.empty());
  CHECK(back.token != anna.token);
  CHECK_EQ(switches.size(), 2u);
  CHECK_EQ(switches[1].second, "1001");

  // Новая партия начинает с закреплённого аккаунта.
  gateway.allow_fallback(true);
  CHECK(gateway.acquire("1001", cancel).account.empty());
}

TEST(own_registration_renews_once_for_concurrent_requests) {
  Bench b;
  b.yandex.secret = "own-secret";
  Accounts store = b.open();
  store.set_own_client(accounts::OwnClient{" own-client ", "own-secret"});
  CHECK_EQ(store.own_client_id(), "own-client");
  CHECK(!contains(b.all_bytes(), "own-secret"));
  const auto account = b.login(store, "1001", "anna");
  CHECK(account.renewable);
  CHECK_EQ(account.next_renewal_at, kStart + 90 * kDay);  // рекомендованная Яндексом периодичность
  const std::string first = store.acquire("1001").token;
  CHECK_EQ(b.yandex.refresh_calls.load(), 0);
  // Сон компьютера: срок продления прошёл. Четыре опроса на границе срока дают один обмен.
  b.clock.time = kStart + 91 * kDay;
  std::vector<std::string> tokens(4);
  std::vector<std::thread> workers;
  for (int i = 0; i < 4; i++) workers.emplace_back([&, i] { tokens[size_t(i)] = store.acquire("1001").token; });
  for (auto& worker : workers) worker.join();
  CHECK_EQ(b.yandex.refresh_calls.load(), 1);
  for (const std::string& token : tokens) {
    CHECK_EQ(token, tokens[0]);
    CHECK(token != first);
  }
  // Новая пара уже на диске: другой экземпляр видит её без своего обмена.
  Accounts second = b.open();
  CHECK_EQ(second.acquire("1001").token, tokens[0]);
  CHECK_EQ(b.yandex.refresh_calls.load(), 1);
  CHECK_EQ(second.find("1001")->next_renewal_at, kStart + 181 * kDay);
  // Плановое продление по таймеру.
  b.clock.time = kStart + 182 * kDay;
  second.maintain();
  CHECK_EQ(b.yandex.refresh_calls.load(), 2);
  second.maintain();
  CHECK_EQ(b.yandex.refresh_calls.load(), 2);
  // Короткий срок: продление с запасом до истечения.
  b.yandex.lifetime = 3600;
  b.clock.time = kStart + 273 * kDay;
  const auto short_lived = second.acquire("1001");
  CHECK_EQ(second.find("1001")->next_renewal_at, b.clock.now() + 3600 - 360);
  // Сервер отверг доступ раньше срока: один цикл восстановления продлевает вход.
  b.yandex.revoke_access(short_lived.token);
  const auto recovered = second.recover(short_lived);
  CHECK(recovered.token != short_lived.token);
  CHECK(recovered.generation > short_lived.generation);
  // Повторное обращение с тем же отвергнутым доступом не делает нового обмена.
  const int calls = b.yandex.refresh_calls.load();
  CHECK_EQ(second.recover(short_lived).token, recovered.token);
  CHECK_EQ(b.yandex.refresh_calls.load(), calls);
}

TEST(renewal_failure_keeps_valid_access_and_retries_later) {
  Bench b;
  b.yandex.secret = "own-secret";
  b.yandex.lifetime = 10 * kDay;
  Accounts store = b.open();
  store.set_own_client(accounts::OwnClient{"own-client", "own-secret"});
  b.login(store, "1001", "anna");
  const std::string first = store.acquire("1001").token;
  b.clock.time = kStart + 9 * kDay + 1;  // срок продления: за сутки до истечения
  b.yandex.offline = true;
  CHECK_EQ(store.acquire("1001").token, first);  // доступ ещё действует
  CHECK(contains(store.find("1001")->note, "Сеть недоступна"));
  b.yandex.offline = false;
  // До времени повтора новых попыток нет.
  CHECK_EQ(store.acquire("1001").token, first);
  CHECK_EQ(b.yandex.refresh_calls.load(), 0);
  b.clock.time = b.clock.now() + 61;
  const std::string renewed = store.acquire("1001").token;
  CHECK(renewed != first);
  CHECK_EQ(store.find("1001")->note, "");
  // Срок истёк, а сети нет: это ошибка сети, а не требование входа.
  b.clock.time = b.clock.now() + 11 * kDay;
  b.yandex.offline = true;
  CHECK(throws<network::NetworkError>([&] { store.acquire("1001"); }));
  b.yandex.offline = false;
  // Неверный секрет своей регистрации назван прямо и не отбирает действующий доступ.
  Bench wrong;
  wrong.yandex.secret = "real-secret";
  Accounts misconfigured = wrong.open();
  misconfigured.set_own_client(accounts::OwnClient{"own-client", "typo"});
  wrong.yandex.secret = "typo";
  wrong.login(misconfigured, "1001", "anna");
  wrong.yandex.secret = "real-secret";
  wrong.clock.time = kStart + 91 * kDay;
  CHECK(contains(misconfigured.acquire("1001").token, "access-"));
  CHECK(contains(misconfigured.find("1001")->note, "секрет"));
}

TEST(revoked_refresh_token_asks_for_login_and_late_reply_cannot_restore_a_removed_account) {
  Bench b;
  b.yandex.secret = "own-secret";
  Accounts store = b.open();
  store.set_own_client(accounts::OwnClient{"own-client", "own-secret"});
  b.login(store, "1001", "anna");
  b.login(store, "1002", "boris");
  b.clock.time = kStart + 91 * kDay;
  // Яндекс отозвал вход anna: её запросы ждут входа, boris работает.
  b.yandex.refresh_error = "invalid_grant";
  CHECK(throws<accounts::NeedsLogin>([&] { store.acquire("1001"); }));
  CHECK(store.find("1001")->state == State::needs_login);
  b.yandex.refresh_error.clear();
  CHECK(contains(store.acquire("1002").token, "access-"));
  CHECK(store.find("1002")->state == State::ok);
  // Аккаунт удалён, пока шёл обмен: поздний ответ не создаёт запись заново.
  b.clock.time = kStart + 182 * kDay;
  std::mutex gate_mutex;
  std::condition_variable gate;
  bool arrived = false, release = false;
  b.yandex.before_refresh_reply = [&] {
    std::unique_lock lock(gate_mutex);
    arrived = true;
    gate.notify_all();
    gate.wait(lock, [&] { return release; });
  };
  bool failed = false;
  std::thread renewal([&] { failed = throws<Error>([&] { store.acquire("1002"); }); });
  {
    std::unique_lock lock(gate_mutex);
    gate.wait(lock, [&] { return arrived; });
  }
  store.remove("1002");
  {
    std::lock_guard lock(gate_mutex);
    release = true;
  }
  gate.notify_all();
  renewal.join();
  b.yandex.before_refresh_reply = nullptr;
  CHECK(failed);
  CHECK(!store.find("1002").has_value());
  CHECK_EQ(store.list().size(), 1u);
}

TEST(second_instance_keeps_the_fresher_login_when_both_renew) {
  Bench b;
  b.yandex.secret = "own-secret";
  Accounts first = b.open(), second = b.open();
  first.set_own_client(accounts::OwnClient{"own-client", "own-secret"});
  b.login(first, "1001", "anna");
  b.clock.time = kStart + 91 * kDay;
  // Оба экземпляра начали продление с одним refresh-токеном. Второй получает invalid_grant,
  // потому что первый уже использовал токен, и берёт результат первого с диска.
  std::mutex gate_mutex;
  std::condition_variable gate;
  int waiting = 0;
  b.yandex.before_refresh_reply = [&] {
    std::unique_lock lock(gate_mutex);
    waiting++;
    gate.notify_all();
    gate.wait_for(lock, std::chrono::seconds(5), [&] { return waiting >= 2; });
  };
  std::string token_a, token_b;
  std::thread a([&] { token_a = first.acquire("1001").token; });
  std::thread c([&] { token_b = second.acquire("1001").token; });
  a.join();
  c.join();
  b.yandex.before_refresh_reply = nullptr;
  CHECK_EQ(b.yandex.refresh_calls.load(), 2);
  CHECK_EQ(token_a, token_b);
  CHECK(first.find("1001")->state == State::ok);
  CHECK_EQ(first.check("1001").login, "anna");
}

TEST(proxy_address_is_normalized_and_secrets_are_protected_at_rest) {
  CHECK_EQ(network::normalize_proxy(""), "");
  CHECK_EQ(network::normalize_proxy("  "), "");
  CHECK_EQ(network::normalize_proxy("socks5://user:password@host.example:1080"), "socks5h://user:password@host.example:1080");
  CHECK_EQ(network::normalize_proxy("SOCKS5H://10.0.0.1:9050/"), "socks5h://10.0.0.1:9050");
  CHECK_EQ(network::normalize_proxy("socks5://u:p@mob.example:5000:Mob Москва https://change.example/ip?key=1"),
           "socks5h://u:p@mob.example:5000");
  CHECK(throws<Error>([] { network::normalize_proxy("http://host:8080"); }));
  CHECK(throws<Error>([] { network::normalize_proxy("host:1080"); }));
  CHECK_EQ(network::form_encode({{"a b", "я&="}, {"code", "x-_.~"}}), "a%20b=%D1%8F%26%3D&code=x-_.~");
  const std::string secret = "токен y0_AgAAAA";
  const std::string blob = platform::protect(secret);
  CHECK(!contains(blob, "y0_AgAAAA"));
  CHECK_EQ(platform::unprotect(blob), secret);
  CHECK(throws<Error>([&] { platform::unprotect("не наши данные"); }));
  CHECK(platform::random_bytes(32) != platform::random_bytes(32));
}

// Сетевой слой на libcurl против локальных серверов из net_fixture.py. Без них тест пропускается.
TEST(network_transport_reaches_servers_directly_and_through_socks5) {
  const char* http_base = std::getenv("VOT_TEST_HTTP");
  const char* socks = std::getenv("VOT_TEST_SOCKS");
  if (!http_base || !socks) throw Skipped("нужны локальные серверы: python3 tests/net_fixture.py");
  const std::string base = http_base;
  const std::string port = base.substr(base.rfind(':'));
  // Прокси из окружения не должен влиять на маршрут.
#ifdef _WIN32
  _putenv("http_proxy=http://127.0.0.1:9");
  _putenv("ALL_PROXY=socks5://127.0.0.1:9");
#else
  setenv("http_proxy", "http://127.0.0.1:9", 1);
  setenv("ALL_PROXY", "socks5://127.0.0.1:9", 1);
#endif
  const auto direct = network::make_transport("", true);
  network::Request get;
  get.url = base + "/hello";
  get.headers = {{"Authorization", "OAuth t0ken"}};
  const network::Response hello = direct->send(get);
  CHECK_EQ(hello.status, 200);
  CHECK_EQ(hello.body, "hello OAuth t0ken");
  network::Request post;
  post.method = "POST";
  post.url = base + "/token";
  post.headers = {{"Content-Type", "application/x-www-form-urlencoded"}};
  post.body = network::form_encode({{"grant_type", "authorization_code"}, {"code", "a b"}});
  CHECK_EQ(direct->send(post).body, "application/x-www-form-urlencoded|grant_type=authorization_code&code=a%20b");
  network::Request limited;
  limited.url = base + "/limited";
  const network::Response too_many = direct->send(limited);
  CHECK_EQ(too_many.status, 429);
  CHECK_EQ(too_many.retry_after, "45");
  network::Request big;
  big.url = base + "/big";
  CHECK(throws<network::NetworkError>([&] { direct->send(big); }));
  network::Request slow;
  slow.url = base + "/slow";
  slow.timeout_seconds = 1;
  try {
    direct->send(slow);
    CHECK(false);
  } catch (const network::NetworkError& failure) {
    CHECK(contains(failure.what(), "не ответил вовремя"));
  }
  network::Request closed;
  closed.url = "http://127.0.0.1:9/hello";
  CHECK(throws<network::NetworkError>([&] { direct->send(closed); }));
  // Отмена прерывает ожидание ответа.
  CancelToken cancel;
  std::thread stopper([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    cancel.cancel();
  });
  network::Request waiting;
  waiting.url = base + "/slow";
  const auto began = std::chrono::steady_clock::now();
  CHECK(throws<Cancelled>([&] { direct->send(waiting, &cancel); }));
  stopper.join();
  CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds(3));
  // Без разрешения проверок обычный HTTP запрещён.
  CHECK(throws<Error>([&] { network::make_transport("")->send(get); }));

  // SOCKS5 с логином и паролем; имя узла разрешает прокси.
  const auto proxied = network::make_transport(network::normalize_proxy(socks), true);
  network::Request named;
  named.url = "http://fixture.invalid" + port + "/hello";
  CHECK_EQ(proxied->send(named).body, "hello ");
  CHECK(throws<network::NetworkError>([&] { direct->send(named); }));  // напрямую такого имени нет
  std::string wrong = network::normalize_proxy(socks);
  wrong.replace(wrong.find("p%40ss"), 6, "wrong");
  try {
    network::make_transport(wrong, true)->send(named);
    CHECK(false);
  } catch (const network::NetworkError& failure) {
    CHECK(contains(failure.what(), "SOCKS5"));
    CHECK(!contains(failure.what(), "wrong"));  // пароль прокси в сообщение не попадает
  }
}

}  // namespace
