// Публикация подготовленного звука: локальный сервер на loopback и временный HTTPS-адрес через cloudflared.
#pragma once

#include <atomic>
#include <thread>

#include "../core/platform.hpp"

namespace vot::network {

// HTTP-сервер на 127.0.0.1 со случайным портом. Отдаёт только зарегистрированные файлы по случайным
// адресам, методами GET и HEAD, с поддержкой Range. Отозванный адрес сразу перестаёт отвечать.
class FileServer {
 public:
  FileServer();
  ~FileServer();
  int port() const { return port_; }
  std::string publish(const fs::path& file);  // возвращает путь вида /<случайные 64 знака>.mp4
  void revoke(const std::string& path);
  uint64_t served_bytes() const { return shared_->served.load(); }

 private:
  struct Shared {
    std::mutex mutex;
    std::map<std::string, fs::path> routes;
    std::atomic<uint64_t> served{0};
    std::atomic<int> active{0};
    std::atomic<bool> stopping{false};
  };
  std::shared_ptr<Shared> shared_ = std::make_shared<Shared>();
  intptr_t listener_ = -1;
  int port_ = 0;
  std::thread acceptor_;
};

// Cloudflare Quick Tunnel к локальному порту. Конструктор ждёт регистрации адреса (до 90 с) и бросает Error
// при неудаче. Уничтожение объекта закрывает туннель.
class Tunnel {
 public:
  Tunnel(const fs::path& cloudflared, int port, CancelToken* cancel);
  const std::string& base_url() const { return base_; }
  bool alive() { return process_ && process_->running(); }

 private:
  struct Output {
    std::mutex mutex;
    std::string log;
  };
  std::shared_ptr<Output> output_ = std::make_shared<Output>();
  std::unique_ptr<platform::Process> process_;
  std::string base_;
};

}  // namespace vot::network
