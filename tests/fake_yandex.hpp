// Подмена Яндекс OAuth и Яндекс ID для проверок аккаунтов: те же правила, что у настоящих сервисов.
// Общая для accounts_tests.cpp и stage4_tests.cpp.
#pragma once

#include <atomic>
#include <functional>
#include <map>
#include <mutex>

#include "../src/accounts/accounts.hpp"
#include "harness.hpp"

namespace vot::testing {

inline constexpr int64_t kDay = 86400;
inline constexpr int64_t kStart = 1800000000;

struct FakeClock : accounts::Clock {
  std::atomic<int64_t> time{kStart};
  int64_t now() const override { return time.load(); }
};

inline std::string base64url(const std::string& bytes) {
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

inline std::string challenge_of(const std::string& verifier) {
  const std::string hex = sha256_hex(verifier);
  std::string raw;
  for (size_t i = 0; i < hex.size(); i += 2) raw += char(std::stoi(hex.substr(i, 2), nullptr, 16));
  return base64url(raw);
}

inline std::map<std::string, std::string> parse_form(const std::string& text) {
  std::map<std::string, std::string> fields;
  size_t start = 0;
  while (start <= text.size()) {
    const size_t end = std::min(text.find('&', start), text.size());
    const std::string pair = text.substr(start, end - start);
    const size_t equals = pair.find('=');
    if (equals != std::string::npos) {
      std::string value;
      for (size_t i = equals + 1; i < pair.size(); i++) {
        if (pair[i] == '%' && i + 2 < pair.size()) {
          value += char(std::stoi(pair.substr(i + 1, 2), nullptr, 16));
          i += 2;
        } else {
          value += pair[i] == '+' ? ' ' : pair[i];
        }
      }
      fields[pair.substr(0, equals)] = value;
    }
    start = end + 1;
  }
  return fields;
}

// Подмена Яндекс OAuth и Яндекс ID с теми же правилами: PKCE, одноразовый код, секрет для обновления.
struct FakeYandex : network::Transport {
  struct Grant {
    std::string challenge, client, user;
  };
  std::mutex mutex;
  std::map<std::string, Grant> codes;
  std::map<std::string, std::string> access_user, refresh_user, logins;
  int serial = 0;
  int64_t lifetime = 365 * kDay;
  std::string secret;                  // секрет своей регистрации; пусто — обновление всегда отклоняется
  std::atomic<int> refresh_calls{0};
  std::atomic<bool> offline{false};
  std::string refresh_error;           // принудительный ответ на обновление, например invalid_grant
  std::function<void()> before_refresh_reply;
  std::function<network::Response(network::Response)> on_profile;

  // Пользователь открыл ссылку, вошёл как user и получил код.
  std::string authorize(const std::string& url, const std::string& user, const std::string& login) {
    const size_t question = url.find('?');
    const auto query = parse_form(url.substr(question + 1));
    std::lock_guard lock(mutex);
    const std::string code = "code" + std::to_string(++serial) + "abc";
    codes[code] = {query.at("code_challenge"), query.at("client_id"), user};
    logins[user] = login;
    return code;
  }
  void revoke_access(const std::string& token) {
    std::lock_guard lock(mutex);
    access_user.erase(token);
  }

  static network::Response json(int status, const Json& body) {
    network::Response response;
    response.status = status;
    response.body = body.dump();
    return response;
  }

  network::Response send(const network::Request& request, CancelToken*) override {
    if (offline) throw network::NetworkError("Сеть недоступна: проверка");
    if (request.url.rfind("https://login.yandex.ru/info", 0) == 0) {
      std::string token;
      for (const auto& [name, value] : request.headers)
        if (name == "Authorization") token = value.substr(6);
      network::Response reply;
      {
        std::lock_guard lock(mutex);
        const auto it = access_user.find(token);
        reply = it == access_user.end() ? json(401, Json{{"error", "invalid_token"}})
                                       : json(200, Json{{"id", it->second}, {"login", logins[it->second]}});
      }
      // Тест может завершить новый вход до доставки старого ответа.
      if (on_profile) return on_profile(std::move(reply));
      return reply;
    }
    if (request.url != "https://oauth.yandex.ru/token" || request.method != "POST") throw Failure("неожиданный запрос " + request.url);
    const auto form = parse_form(request.body);
    const auto field = [&](const char* name) {
      const auto it = form.find(name);
      return it == form.end() ? std::string() : it->second;
    };
    if (field("grant_type") == "authorization_code") {
      std::lock_guard lock(mutex);
      const auto it = codes.find(field("code"));
      if (it == codes.end() || it->second.challenge != challenge_of(field("code_verifier")) || it->second.client != field("client_id"))
        return json(400, Json{{"error", "invalid_grant"}});
      const Grant grant = it->second;
      codes.erase(it);
      const std::string n = std::to_string(++serial);
      access_user["access-" + n] = grant.user;
      refresh_user["refresh-" + n] = grant.user;
      return json(200, Json{{"token_type", "bearer"}, {"access_token", "access-" + n}, {"refresh_token", "refresh-" + n}, {"expires_in", lifetime}});
    }
    refresh_calls++;
    if (before_refresh_reply) before_refresh_reply();
    std::lock_guard lock(mutex);
    if (secret.empty() || field("client_secret") != secret)
      return json(400, Json{{"error", "invalid_client"}, {"error_description", "Wrong client secret"}});
    if (!refresh_error.empty()) return json(400, Json{{"error", refresh_error}});
    const auto it = refresh_user.find(field("refresh_token"));
    if (it == refresh_user.end()) return json(400, Json{{"error", "invalid_grant"}});
    const std::string user = it->second;
    refresh_user.erase(it);  // refresh-токен одноразовый
    for (auto access = access_user.begin(); access != access_user.end();)
      access = access->second == user ? access_user.erase(access) : std::next(access);
    const std::string n = std::to_string(++serial);
    access_user["access-" + n] = user;
    refresh_user["refresh-" + n] = user;
    return json(200, Json{{"token_type", "bearer"}, {"access_token", "access-" + n}, {"refresh_token", "refresh-" + n}, {"expires_in", lifetime}});
  }
};

}  // namespace vot::testing
