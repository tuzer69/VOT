// POSIX-реализация границы с ОС. Нужна для сборки и тестов ядра вне Windows;
// целевая поставка использует platform_win32.cpp.
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <thread>

#include "platform.hpp"

extern char** environ;

namespace vot::platform {

fs::path executable_dir() {
  std::error_code error;
  fs::path self = fs::read_symlink("/proc/self/exe", error);
  return error ? fs::current_path() : self.parent_path();
}

fs::path physical_path(const fs::path& path) {
  std::error_code error;
  fs::path real = fs::canonical(path, error);
  if (!error) return real;
  if (error != std::errc::no_such_file_or_directory || path.parent_path() == path || path.parent_path().empty())
    throw Error("Не удалось определить путь " + to_utf8(path) + ".");
  return physical_path(path.parent_path()) / path.filename();
}

std::string lower(std::string_view utf8) {
  // Достаточно для латиницы и кириллицы; полную таблицу Unicode даёт Windows-реализация.
  std::string out;
  for (size_t i = 0; i < utf8.size();) {
    const unsigned char c = utf8[i];
    if (c < 0x80) {
      out += char(c >= 'A' && c <= 'Z' ? c + 32 : c);
      i++;
    } else if ((c & 0xe0) == 0xc0 && i + 1 < utf8.size()) {
      unsigned cp = (c & 0x1f) << 6 | (utf8[i + 1] & 0x3f);
      if (cp >= 0x410 && cp <= 0x42f) cp += 0x20;
      else if (cp >= 0x400 && cp <= 0x40f) cp += 0x50;
      else if (cp >= 0xc0 && cp <= 0xde && cp != 0xd7) cp += 0x20;
      out += char(0xc0 | cp >> 6);
      out += char(0x80 | (cp & 0x3f));
      i += 2;
    } else {
      out += char(c);
      i++;
    }
  }
  return out;
}

bool case_insensitive_paths() { return false; }

std::string tool_name(std::string_view name) { return std::string(name); }

std::string environment(const char* name) {
  const char* value = std::getenv(name);
  return value ? std::string(value) : std::string();
}

void set_environment(const char* name, std::string_view value) {
  if (value.empty()) unsetenv(name);
  else setenv(name, std::string(value).c_str(), 1);
}

ProcessResult run(const fs::path& exe, const std::vector<std::string>& args, CancelToken* cancel, size_t max_out,
                  size_t max_err) {
  if (cancel) cancel->check();
  int out[2], err[2];
  if (pipe2(out, O_CLOEXEC) || pipe2(err, O_CLOEXEC)) throw Error("Не удалось создать канал процесса.");
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_adddup2(&actions, out[1], 1);
  posix_spawn_file_actions_adddup2(&actions, err[1], 2);
  for (int fd : {out[0], out[1], err[0], err[1]}) posix_spawn_file_actions_addclose(&actions, fd);
  const std::string program = exe.string();
  std::vector<char*> argv{const_cast<char*>(program.c_str())};
  for (auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
  argv.push_back(nullptr);
  pid_t pid = 0;
  const int failed = posix_spawnp(&pid, program.c_str(), &actions, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&actions);
  close(out[1]);
  close(err[1]);
  if (failed) {
    close(out[0]);
    close(err[0]);
    throw Error("Не удалось запустить " + to_utf8(exe.filename()) + ".");
  }
  const int subscription = cancel ? cancel->subscribe([pid] { kill(pid, SIGKILL); }) : 0;
  ProcessResult result;
  pollfd fds[2] = {{out[0], POLLIN, 0}, {err[0], POLLIN, 0}};
  char buffer[65536];
  for (int open = 2; open;) {
    if (poll(fds, 2, -1) < 0 && errno != EINTR) break;
    for (int i = 0; i < 2; i++) {
      if (fds[i].fd < 0 || !(fds[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
      const ssize_t n = read(fds[i].fd, buffer, sizeof buffer);
      if (n <= 0) {
        close(fds[i].fd);
        fds[i].fd = -1;
        open--;
      } else if (i == 0) {
        if (result.out.size() < max_out) result.out.append(buffer, std::min(size_t(n), max_out - result.out.size()));
      } else {
        result.err.append(buffer, size_t(n));
        if (result.err.size() > max_err) result.err.erase(0, result.err.size() - max_err);
      }
    }
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  if (cancel) {
    cancel->unsubscribe(subscription);
    cancel->check();
  }
  result.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
  return result;
}

namespace {
class ChildProcess : public Process {
 public:
  ChildProcess(pid_t pid, int fd, std::function<void(std::string_view)> on_output) : pid_(pid), fd_(fd) {
    reader_ = std::thread([this, on_output = std::move(on_output)] {
      char buffer[4096];
      for (;;) {
        const ssize_t n = read(fd_, buffer, sizeof buffer);
        if (n <= 0) break;
        on_output(std::string_view(buffer, size_t(n)));
      }
      int status = 0;
      while (waitpid(pid_, &status, 0) < 0 && errno == EINTR) {}
      alive_ = false;
    });
  }
  ~ChildProcess() override {
    if (alive_) kill(pid_, SIGKILL);
    reader_.join();
    close(fd_);
  }
  bool running() override { return alive_; }

 private:
  pid_t pid_;
  int fd_;
  std::atomic<bool> alive_{true};
  std::thread reader_;
};
}  // namespace

std::unique_ptr<Process> spawn(const fs::path& exe, const std::vector<std::string>& args,
                               std::function<void(std::string_view)> on_output) {
  int out[2];
  if (pipe2(out, O_CLOEXEC)) throw Error("Не удалось создать канал процесса.");
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_adddup2(&actions, out[1], 1);
  posix_spawn_file_actions_adddup2(&actions, out[1], 2);
  posix_spawn_file_actions_addclose(&actions, out[0]);
  posix_spawn_file_actions_addclose(&actions, out[1]);
  const std::string program = exe.string();
  std::vector<char*> argv{const_cast<char*>(program.c_str())};
  for (auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
  argv.push_back(nullptr);
  pid_t pid = 0;
  const int failed = posix_spawnp(&pid, program.c_str(), &actions, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&actions);
  close(out[1]);
  if (failed) {
    close(out[0]);
    throw Error("Не удалось запустить " + to_utf8(exe.filename()) + ".");
  }
  return std::make_unique<ChildProcess>(pid, out[0], std::move(on_output));
}

namespace {
class FileLock : public OutputLock {
 public:
  explicit FileLock(int fd) : fd_(fd) {}
  ~FileLock() override { close(fd_); }

 private:
  int fd_;
};
}  // namespace

std::unique_ptr<OutputLock> lock_output(const std::string& key) {
  const fs::path file = fs::temp_directory_path() / ("vot-" + key + ".lock");
  const int fd = open(file.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
  if (fd < 0) throw Error("Не удалось создать блокировку папки результата.");
  if (flock(fd, LOCK_EX | LOCK_NB)) {
    close(fd);
    return nullptr;
  }
  return std::make_unique<FileLock>(fd);
}

bool publish_new(const fs::path& temp, const fs::path& target) {
  if (!link(temp.c_str(), target.c_str())) return true;
  if (errno == EEXIST) return false;
  throw Error("Не удалось опубликовать готовое видео: " + std::string(std::strerror(errno)));
}

fs::path long_path(const fs::path& path) { return path; }

void remove_tree(const fs::path& directory) noexcept {
  std::error_code ignored;
  fs::remove_all(directory, ignored);
}

void replace_file(const fs::path& temp, const fs::path& target) {
  if (rename(temp.c_str(), target.c_str()))
    throw Error("Не удалось заменить " + to_utf8(target.filename()) + ".");
}

// Вне Windows DPAPI нет. Эта замена нужна только тестам: она не защищает данные, а лишь не оставляет их открытым текстом.
static const char kTestProtectHeader[] = "VOT-TEST-PROTECT\n";

std::string protect(std::string_view data) {
  std::string out = kTestProtectHeader;
  for (const char c : data) out += char(c ^ 0x5a);
  return out;
}

std::string unprotect(std::string_view blob) {
  const std::string_view header = kTestProtectHeader;
  if (blob.substr(0, header.size()) != header) throw Error("Не удалось расшифровать сохранённые данные.");
  std::string out;
  for (const char c : blob.substr(header.size())) out += char(c ^ 0x5a);
  return out;
}

std::string random_bytes(size_t count) {
  std::string out(count, '\0');
  std::ifstream source("/dev/urandom", std::ios::binary);
  source.read(out.data(), std::streamsize(count));
  if (size_t(source.gcount()) != count) throw Error("Не удалось получить случайные данные.");
  return out;
}

std::unique_ptr<OutputLock> lock_named(const std::string& name) {
  const fs::path file = fs::temp_directory_path() / ("vot-" + name + ".lock");
  const int fd = open(file.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
  if (fd < 0 || flock(fd, LOCK_EX)) {
    if (fd >= 0) close(fd);
    throw Error("Не удалось получить блокировку " + name + ".");
  }
  return std::make_unique<FileLock>(fd);
}

void open_url(const std::string&) {}

namespace {
class SharedObject : public Library {
 public:
  explicit SharedObject(void* handle) : handle_(handle) {}
  ~SharedObject() override { dlclose(handle_); }
  void* symbol(const char* name) override { return dlsym(handle_, name); }

 private:
  void* handle_;
};
}  // namespace

std::unique_ptr<Library> load_library(const fs::path& file) {
  void* handle = dlopen(file.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!handle) throw Error("Не удалось загрузить модуль " + to_utf8(file.filename()) + ".");
  return std::make_unique<SharedObject>(handle);
}

std::string library_name(std::string_view base) { return std::string(base) + ".so"; }

std::string sha256_file(const fs::path& file, CancelToken* cancel) {
  std::ifstream in(file, std::ios::binary);
  if (!in) throw Error("Не удалось прочитать " + to_utf8(file.filename()) + ".");
  Sha256 hash;
  std::vector<char> buffer(1 << 20);
  while (in) {
    if (cancel) cancel->check();
    in.read(buffer.data(), std::streamsize(buffer.size()));
    hash.update(buffer.data(), size_t(in.gcount()));
  }
  if (in.bad()) throw Error("Ошибка чтения " + to_utf8(file.filename()) + ".");
  return hash.hex();
}

}  // namespace vot::platform
