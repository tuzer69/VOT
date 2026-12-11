// Связывает аккаунты с контрактом очереди: партия получает доступ по ID закреплённого аккаунта.
#pragma once

#include <functional>
#include <mutex>

#include "../jobs/batch.hpp"
#include "accounts.hpp"

namespace vot::accounts {

class BatchGateway : public jobs::AccountGateway {
 public:
  explicit BatchGateway(Accounts& store) : store_(store) {}

  // Запасной аккаунт. Если закреплённый за партией аккаунт требует входа, партия продолжает с другим
  // действительным аккаунтом, а когда в закреплённый войдут снова — возвращается к нему.
  // Работает только при отказе во входе: ограничение частоты остаётся общим для всех аккаунтов.
  // on_switch(прежний, новый) вызывается из рабочих потоков при каждой смене.
  void allow_fallback(bool allowed, std::function<void(const std::string&, const std::string&)> on_switch = {}) {
    std::lock_guard lock(mutex_);
    allowed_ = allowed;
    on_switch_ = std::move(on_switch);
    pinned_.clear();
    current_.clear();
  }

  jobs::AccountAccess acquire(const std::string& account, CancelToken& cancel) override {
    const std::string owner = current(account);
    try {
      return from(account, store_.acquire(owner, &cancel));
    } catch (const NeedsLogin& failure) {
      return fall_back(account, owner, failure, cancel);
    }
  }
  jobs::AccountAccess recover(const std::string& account, const jobs::AccountAccess& rejected, CancelToken& cancel) override {
    const std::string owner = rejected.account.empty() ? account : rejected.account;
    try {
      return from(account, store_.recover({owner, rejected.token, rejected.generation}, &cancel));
    } catch (const NeedsLogin& failure) {
      return fall_back(account, owner, failure, cancel);
    }
  }

 private:
  static jobs::AccountAccess from(const std::string& pinned, const Access& access) {
    return {access.token, access.generation, access.account_id == pinned ? std::string() : access.account_id};
  }
  std::string current(const std::string& pinned) {
    std::lock_guard lock(mutex_);
    return allowed_ && pinned_ == pinned && !current_.empty() ? current_ : pinned;
  }
  jobs::AccountAccess fall_back(const std::string& pinned, const std::string& failed, const NeedsLogin& failure,
                                CancelToken& cancel) {
    {
      std::lock_guard lock(mutex_);
      if (!allowed_) throw jobs::LoginRequired(failure.what());
    }
    // Сначала закреплённый аккаунт (в него могли войти заново), затем остальные по списку.
    std::vector<std::string> candidates;
    if (failed != pinned) candidates.push_back(pinned);
    for (const Account& account : store_.list())
      if (account.id != failed && account.id != pinned && account.state != State::needs_login) candidates.push_back(account.id);
    for (const std::string& id : candidates) {
      try {
        const Access access = store_.acquire(id, &cancel);
        std::function<void(const std::string&, const std::string&)> notify;
        {
          std::lock_guard lock(mutex_);
          const std::string before = pinned_ == pinned && !current_.empty() ? current_ : pinned;
          pinned_ = pinned;
          current_ = id;
          if (before != id) notify = on_switch_;
        }
        if (notify) notify(failed, id);
        return from(pinned, access);
      } catch (const NeedsLogin&) {
        // Этот тоже требует входа: пробуем следующий.
      }
    }
    throw jobs::LoginRequired(failure.what());
  }

  Accounts& store_;
  std::mutex mutex_;
  bool allowed_ = false;
  std::function<void(const std::string&, const std::string&)> on_switch_;
  std::string pinned_, current_;
};

}  // namespace vot::accounts
