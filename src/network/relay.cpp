#include "relay.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <fstream>
#include <regex>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using socket_t = SOCKET;
#define VOT_CLOSE closesocket
constexpr auto send_flags = 0;
constexpr auto stop_writing = SD_SEND, stop_both = SD_BOTH;
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
using socket_t = int;
#define VOT_CLOSE ::close
constexpr auto send_flags = MSG_NOSIGNAL;
constexpr auto stop_writing = SHUT_WR, stop_both = SHUT_RDWR;
#endif

namespace vot::network {

namespace {

// Сокет не должен достаться дочерним процессам (FFmpeg, cloudflared).
void keep_private(socket_t socket) {
#ifdef _WIN32
  SetHandleInformation(reinterpret_cast<HANDLE>(socket), HANDLE_FLAG_INHERIT, 0);
#else
  fcntl(socket, F_SETFD, FD_CLOEXEC);
#endif
}

using Clock = std::chrono::steady_clock;
constexpr auto idle_limit = std::chrono::seconds(30);
constexpr auto stop_interval = std::chrono::milliseconds(100);

void set_nonblocking(socket_t client) {
#ifdef _WIN32
  u_long enabled = 1;
  const int result = ioctlsocket(client, FIONBIO, &enabled);
#else
  const int flags = fcntl(client, F_GETFL);
  const int result = flags < 0 ? flags : fcntl(client, F_SETFL, flags | O_NONBLOCK);
#endif
  if (result < 0) throw Error("не удалось включить неблокирующий режим сокета");
}

bool would_block() {
#ifdef _WIN32
  return WSAGetLastError() == WSAEWOULDBLOCK;
#else
  return errno == EAGAIN || errno == EWOULDBLOCK;
#endif
}

// Winsock может оставить recv и WSAPoll в ожидании после shutdown из другого потока.
bool wait_for_socket(socket_t client, short events, Clock::time_point deadline, const CancelToken& stopping) {
  using namespace std::chrono;
  while (!stopping.cancelled()) {
    const auto left = ceil<milliseconds>(deadline - Clock::now());
    if (left.count() <= 0) break;
    const auto timeout = int(std::min(left, stop_interval).count());
    pollfd descriptor{client, events, 0};
#ifdef _WIN32
    const int ready = WSAPoll(&descriptor, 1, timeout);
#else
    const int ready = poll(&descriptor, 1, timeout);
#endif
    if (ready < 0) throw Error("ошибка ожидания клиента");
    if (ready) return !stopping.cancelled();
  }
  return false;
}

template <class Operation>
int client_io(socket_t client, short events, const CancelToken& stopping, Operation operation) {
  const auto deadline = Clock::now() + idle_limit;
  while (!stopping.cancelled()) {
    const int count = int(operation());
    if (count >= 0 || !would_block()) return count;
    if (!wait_for_socket(client, events, deadline, stopping)) break;
  }
  return -1;
}

void send_all(socket_t client, const char* data, size_t size, const CancelToken& stopping) {
  while (size) {
    const int sent = client_io(client, POLLOUT, stopping, [&] {
      return send(client, data, int(std::min<size_t>(size, 1 << 20)), send_flags);
    });
    if (sent <= 0) throw Error("соединение закрыто");
    data += sent;
    size -= size_t(sent);
  }
}

// У всех ответов есть Content-Length. Даём клиенту дочитать ответ и закрыться первым:
// на Windows даже shutdown(SD_SEND) сразу после send может оборвать чтение на loopback.
// Если клиент сам ждёт EOF или продолжает слать данные, срок не продлевается.
void finish_response(socket_t client, const CancelToken& stopping) {
  const auto deadline = Clock::now() + std::chrono::seconds(2);
  while (wait_for_socket(client, POLLIN, deadline, stopping)) {
    char extra[4096];
    const auto got = recv(client, extra, sizeof extra, 0);
    if (got < 0 && !would_block()) throw Error("соединение закрыто");
    if (!got) break;
  }
  if (!stopping.cancelled()) shutdown(client, stop_writing);
}

// Диапазон байтов по заголовку Range. false — диапазон некорректен.
bool byte_range(const std::string& header, uint64_t size, uint64_t& start, uint64_t& end) {
  start = 0;
  end = size ? size - 1 : 0;
  if (header.empty()) return true;
  static const std::regex shape("^bytes=(\\d*)-(\\d*)$");
  std::smatch match;
  if (!std::regex_match(header, match, shape) || (match[1].length() == 0 && match[2].length() == 0)) return false;
  if (match[1].length()) {
    start = std::stoull(match[1].str());
    if (match[2].length()) end = std::min<uint64_t>(std::stoull(match[2].str()), size - 1);
  } else {
    const uint64_t tail = std::stoull(match[2].str());
    start = tail >= size ? 0 : size - tail;
  }
  return start <= end && start < size;
}

}  // namespace

FileServer::FileServer() {
#ifdef _WIN32
  WSADATA data;
  WSAStartup(MAKEWORD(2, 2), &data);
#endif
  const socket_t listener = socket(AF_INET, SOCK_STREAM, 0);
  keep_private(listener);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // только этот компьютер
  address.sin_port = 0;
  socklen_t length = sizeof address;
  if (bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof address) || listen(listener, 64) ||
      getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length)) {
    VOT_CLOSE(listener);
    throw Error("Не удалось открыть локальный сервер для публикации звука.");
  }
  listener_ = intptr_t(listener);
  port_ = ntohs(address.sin_port);
  acceptor_ = std::thread([listener, shared = shared_] {
    for (;;) {
      const socket_t client = accept(listener, nullptr, nullptr);
      if (shared->stopping.cancelled()) {
        if (client != socket_t(-1)) VOT_CLOSE(client);
        return;
      }
      if (client == socket_t(-1)) continue;
      keep_private(client);
      shared->active++;
      std::thread([client, shared] {
        try {
          set_nonblocking(client);
          std::string request;
          char buffer[4096];
          while (request.find("\r\n\r\n") == std::string::npos && request.size() < 16384) {
            const int got = client_io(client, POLLIN, shared->stopping, [&] {
              return recv(client, buffer, sizeof buffer, 0);
            });
            if (got <= 0) throw Error("нет запроса");
            request.append(buffer, size_t(got));
          }
          std::smatch line;
          static const std::regex first("^(GET|HEAD) (\\S+) HTTP/1\\.[01]\r\n");
          fs::path file;
          const bool known_method = std::regex_search(request, line, first);
          if (known_method) {
            std::lock_guard lock(shared->mutex);
            const auto it = shared->routes.find(line[2].str());
            if (it != shared->routes.end()) file = it->second;
          }
          std::error_code error;
          const uint64_t size = file.empty() ? 0 : fs::file_size(file, error);
          if (file.empty() || error || !size) {
            const char reply[] = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            send_all(client, reply, sizeof reply - 1, shared->stopping);
          } else {
            static const std::regex range_header("\r\nrange:[ \t]*([^\r\n]*)\r\n", std::regex::icase);
            std::smatch range;
            const std::string wanted = std::regex_search(request, range, range_header) ? range[1].str() : std::string();
            uint64_t start = 0, end = 0;
            if (!byte_range(wanted, size, start, end)) {
              const std::string reply = "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */" + std::to_string(size) +
                                        "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
              send_all(client, reply.data(), reply.size(), shared->stopping);
            } else {
              std::string head = wanted.empty() ? "HTTP/1.1 200 OK\r\n" : "HTTP/1.1 206 Partial Content\r\n";
              head += "Content-Type: video/mp4\r\nAccept-Ranges: bytes\r\nCache-Control: private, no-store\r\nConnection: close\r\n";
              head += "Content-Length: " + std::to_string(end - start + 1) + "\r\n";
              if (!wanted.empty())
                head += "Content-Range: bytes " + std::to_string(start) + "-" + std::to_string(end) + "/" + std::to_string(size) + "\r\n";
              head += "\r\n";
              send_all(client, head.data(), head.size(), shared->stopping);
              if (line[1].str() == "GET") {
                std::ifstream in(file, std::ios::binary);
                in.seekg(std::streamoff(start));
                std::vector<char> chunk(1 << 16);
                for (uint64_t left = end - start + 1; left && in && !shared->stopping.cancelled();) {
                  in.read(chunk.data(), std::streamsize(std::min<uint64_t>(left, chunk.size())));
                  const size_t got = size_t(in.gcount());
                  if (!got) break;
                  shared->served += got;  // до отправки: получатель не увидит данные раньше счётчика
                  send_all(client, chunk.data(), got, shared->stopping);
                  left -= got;
                }
              }
            }
          }
          finish_response(client, shared->stopping);
        } catch (const std::exception&) {
          // Клиент оборвал соединение: это его право.
        }
        if (shared->stopping.cancelled()) shutdown(client, stop_both);
        VOT_CLOSE(client);
        shared->active--;
      }).detach();
    }
  });
}

FileServer::~FileServer() {
  shared_->stopping.cancel();
  {
    std::lock_guard lock(shared_->mutex);
    shared_->routes.clear();
  }
  // Соединение с самим собой будит поток accept, после чего слушающий сокет закрывается.
  const socket_t wake = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = htons(uint16_t(port_));
  connect(wake, reinterpret_cast<sockaddr*>(&address), sizeof address);
  VOT_CLOSE(wake);
  acceptor_.join();
  VOT_CLOSE(socket_t(listener_));
  for (int i = 0; i < 100 && shared_->active > 0; i++) std::this_thread::sleep_for(std::chrono::milliseconds(20));
}

std::string FileServer::publish(const fs::path& file) {
  static const char digits[] = "0123456789abcdef";
  std::string path = "/";
  for (const unsigned char byte : platform::random_bytes(32)) {
    path += digits[byte >> 4];
    path += digits[byte & 15];
  }
  path += ".mp4";
  std::lock_guard lock(shared_->mutex);
  shared_->routes[path] = file;
  return path;
}

void FileServer::revoke(const std::string& path) {
  std::lock_guard lock(shared_->mutex);
  shared_->routes.erase(path);
}

Tunnel::Tunnel(const fs::path& cloudflared, int port, CancelToken* cancel) {
  process_ = platform::spawn(cloudflared,
                             {"tunnel", "--no-autoupdate", "--protocol", "http2", "--metrics", "127.0.0.1:0", "--url",
                              "http://127.0.0.1:" + std::to_string(port)},
                             [output = output_](std::string_view text) {
                               std::lock_guard lock(output->mutex);
                               output->log.append(text);
                               if (output->log.size() > 24000) output->log.erase(0, output->log.size() - 24000);
                             });
  static const std::regex address("https://[a-z0-9-]+\\.trycloudflare\\.com", std::regex::icase);
  static const std::regex registered("Registered tunnel connection", std::regex::icase);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(90);
  for (;;) {
    if (cancel) cancel->check();
    std::string log;
    {
      std::lock_guard lock(output_->mutex);
      log = output_->log;
    }
    std::smatch match;
    if (std::regex_search(log, match, address) && std::regex_search(log, registered)) {
      base_ = match[0].str();
      return;
    }
    const bool exited = !process_->running();
    if (exited || std::chrono::steady_clock::now() > deadline) {
      process_.reset();
      throw Error(exited ? "Cloudflare завершился, не открыв временную ссылку." : "Cloudflare не подключился за 90 с.");
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
}

}  // namespace vot::network
