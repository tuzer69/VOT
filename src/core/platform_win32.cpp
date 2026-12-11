// Win32-реализация границы с ОС.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <bcrypt.h>
#include <shellapi.h>
#include <wincrypt.h>

#include <algorithm>
#include <thread>

#include "platform.hpp"

namespace vot::platform {

namespace {

std::wstring widen(std::string_view text) {
  if (text.empty()) return {};
  const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0);
  std::wstring wide(size_t(size), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), wide.data(), size);
  return wide;
}

std::string narrow(std::wstring_view text) {
  if (text.empty()) return {};
  const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0, nullptr, nullptr);
  std::string utf8(size_t(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), utf8.data(), size, nullptr, nullptr);
  return utf8;
}

// Правила разбора командной строки CommandLineToArgvW / CRT.
void append_quoted(std::wstring& command, const std::wstring& arg) {
  if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
    command += arg;
    return;
  }
  command += L'"';
  for (auto it = arg.begin();; ++it) {
    size_t slashes = 0;
    while (it != arg.end() && *it == L'\\') {
      ++it;
      ++slashes;
    }
    if (it == arg.end()) {
      command.append(slashes * 2, L'\\');
      break;
    }
    command.append(*it == L'"' ? slashes * 2 + 1 : slashes, L'\\');
    command += *it;
  }
  command += L'"';
}

// Дочерние процессы завершаются вместе с приложением, даже если оно упало.
HANDLE children_job() {
  static const HANDLE job = [] {
    HANDLE handle = CreateJobObjectW(nullptr, nullptr);
    if (handle) {
      JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
      info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
      SetInformationJobObject(handle, JobObjectExtendedLimitInformation, &info, sizeof info);
    }
    return handle;
  }();
  return job;
}

std::mutex spawn_mutex;  // наследуемые концы каналов не должны попасть в чужой процесс

// Запускает приостановленный процесс без окна. Ему достаются только три стандартных дескриптора из startup:
// остальные наследуемые дескрипторы программы (сокеты локального сервера и сети, каналы других процессов)
// в него не попадают, иначе долго живущий cloudflared удерживал бы их открытыми.
BOOL start_process(const fs::path& exe, std::wstring& command, STARTUPINFOW& startup, PROCESS_INFORMATION& process) {
  std::vector<HANDLE> handles;
  for (HANDLE handle : {startup.hStdInput, startup.hStdOutput, startup.hStdError})
    if (handle && handle != INVALID_HANDLE_VALUE && std::find(handles.begin(), handles.end(), handle) == handles.end())
      handles.push_back(handle);
  SIZE_T size = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
  std::vector<char> storage(size);
  const auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
  const DWORD flags = CREATE_NO_WINDOW | CREATE_SUSPENDED;
  if (!handles.empty() && size && InitializeProcThreadAttributeList(attributes, 1, 0, &size)) {
    BOOL started = FALSE;
    if (UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles.data(),
                                  handles.size() * sizeof(HANDLE), nullptr, nullptr)) {
      STARTUPINFOEXW extended{};
      extended.StartupInfo = startup;
      extended.StartupInfo.cb = sizeof extended;
      extended.lpAttributeList = attributes;
      started = CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE, flags | EXTENDED_STARTUPINFO_PRESENT, nullptr,
                               nullptr, &extended.StartupInfo, &process);
    }
    DeleteProcThreadAttributeList(attributes);
    if (started) return TRUE;
  }
  // Запасной путь для систем без списка дескрипторов: прежнее наследование под общей блокировкой.
  return CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE, flags, nullptr, nullptr, &startup, &process);
}

class PipeLock : public OutputLock {
 public:
  explicit PipeLock(HANDLE pipe) : pipe_(pipe) {}
  ~PipeLock() override { CloseHandle(pipe_); }

 private:
  HANDLE pipe_;
};

}  // namespace

fs::path executable_dir() {
  std::wstring buffer(MAX_PATH, L'\0');
  for (;;) {
    const DWORD size = GetModuleFileNameW(nullptr, buffer.data(), DWORD(buffer.size()));
    if (size && size < buffer.size()) {
      buffer.resize(size);
      return fs::path(buffer).parent_path();
    }
    if (!size || buffer.size() > 65536) throw Error("Не удалось определить каталог приложения.");
    buffer.resize(buffer.size() * 2);
  }
}

fs::path physical_path(const fs::path& path) {
  fs::path absolute = fs::absolute(path).lexically_normal();
  if (!absolute.has_filename() && absolute.has_relative_path()) absolute = absolute.parent_path();
  const HANDLE handle = CreateFileW(absolute.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    const DWORD error = GetLastError();
    const bool missing = error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
    if (!missing || absolute.parent_path() == absolute || absolute.parent_path().empty())
      throw Error("Не удалось определить путь " + to_utf8(path) + ".");
    return physical_path(absolute.parent_path()) / absolute.filename();
  }
  std::wstring buffer(32768, L'\0');
  const DWORD size =
      GetFinalPathNameByHandleW(handle, buffer.data(), DWORD(buffer.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
  CloseHandle(handle);
  if (!size || size >= buffer.size()) throw Error("Не удалось определить путь " + to_utf8(path) + ".");
  buffer.resize(size);
  if (buffer.rfind(L"\\\\?\\UNC\\", 0) == 0) buffer = L"\\\\" + buffer.substr(8);
  else if (buffer.rfind(L"\\\\?\\", 0) == 0) buffer = buffer.substr(4);
  return fs::path(buffer);
}

std::string lower(std::string_view utf8) {
  std::wstring wide = widen(utf8);
  if (wide.empty()) return {};
  std::wstring out(wide.size(), L'\0');
  if (!LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, wide.data(), int(wide.size()), out.data(), int(out.size()),
                     nullptr, nullptr, 0))
    return std::string(utf8);
  return narrow(out);
}

bool case_insensitive_paths() { return true; }

std::string tool_name(std::string_view name) { return std::string(name) + ".exe"; }

std::string environment(const char* name) {
  const std::wstring key = widen(name);
  std::wstring value(512, L'\0');
  for (;;) {
    const DWORD size = GetEnvironmentVariableW(key.c_str(), value.data(), DWORD(value.size()));
    if (!size) return {};
    if (size < value.size()) {
      value.resize(size);
      return narrow(value);
    }
    value.resize(size + 1);
  }
}

void set_environment(const char* name, std::string_view value) {
  SetEnvironmentVariableW(widen(name).c_str(), value.empty() ? nullptr : widen(value).c_str());
}

ProcessResult run(const fs::path& exe, const std::vector<std::string>& args, CancelToken* cancel, size_t max_out,
                  size_t max_err) {
  if (cancel) cancel->check();
  std::wstring command;
  append_quoted(command, exe.wstring());
  for (const auto& arg : args) {
    command += L' ';
    append_quoted(command, widen(arg));
  }
  HANDLE out_read = nullptr, out_write = nullptr, err_read = nullptr, err_write = nullptr;
  PROCESS_INFORMATION process{};
  {
    std::lock_guard lock(spawn_mutex);
    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    if (!CreatePipe(&out_read, &out_write, &inherit, 1 << 16)) throw Error("Не удалось создать канал процесса.");
    if (!CreatePipe(&err_read, &err_write, &inherit, 1 << 16)) {
      CloseHandle(out_read);
      CloseHandle(out_write);
      throw Error("Не удалось создать канал процесса.");
    }
    SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(err_read, HANDLE_FLAG_INHERIT, 0);
    const HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0,
                                   nullptr);
    STARTUPINFOW startup{};
    startup.cb = sizeof startup;
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = nul;
    startup.hStdOutput = out_write;
    startup.hStdError = err_write;
    const BOOL started = start_process(exe, command, startup, process);
    CloseHandle(out_write);
    CloseHandle(err_write);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!started) {
      CloseHandle(out_read);
      CloseHandle(err_read);
      throw Error("Не удалось запустить " + to_utf8(exe.filename()) + ".");
    }
  }
  if (HANDLE job = children_job()) AssignProcessToJobObject(job, process.hProcess);
  ResumeThread(process.hThread);
  CloseHandle(process.hThread);
  const int subscription =
      cancel ? cancel->subscribe([handle = process.hProcess] { TerminateProcess(handle, 1); }) : 0;

  ProcessResult result;
  std::thread errors([&] {
    char buffer[8192];
    DWORD got = 0;
    while (ReadFile(err_read, buffer, sizeof buffer, &got, nullptr) && got) {
      result.err.append(buffer, got);
      if (result.err.size() > max_err) result.err.erase(0, result.err.size() - max_err);
    }
  });
  {
    std::vector<char> buffer(65536);
    DWORD got = 0;
    while (ReadFile(out_read, buffer.data(), DWORD(buffer.size()), &got, nullptr) && got)
      if (result.out.size() < max_out) result.out.append(buffer.data(), std::min<size_t>(got, max_out - result.out.size()));
  }
  errors.join();
  WaitForSingleObject(process.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(process.hProcess, &code);
  if (cancel) cancel->unsubscribe(subscription);
  CloseHandle(process.hProcess);
  CloseHandle(out_read);
  CloseHandle(err_read);
  if (cancel) cancel->check();
  result.exit_code = int(code);
  return result;
}

namespace {
class ChildProcess : public Process {
 public:
  ChildProcess(HANDLE process, HANDLE output, std::function<void(std::string_view)> on_output)
      : process_(process), output_(output) {
    reader_ = std::thread([this, on_output = std::move(on_output)] {
      char buffer[4096];
      DWORD got = 0;
      while (ReadFile(output_, buffer, sizeof buffer, &got, nullptr) && got) on_output(std::string_view(buffer, got));
    });
  }
  ~ChildProcess() override {
    TerminateProcess(process_, 1);
    WaitForSingleObject(process_, 5000);
    reader_.join();
    CloseHandle(output_);
    CloseHandle(process_);
  }
  bool running() override { return WaitForSingleObject(process_, 0) == WAIT_TIMEOUT; }

 private:
  HANDLE process_, output_;
  std::thread reader_;
};
}  // namespace

std::unique_ptr<Process> spawn(const fs::path& exe, const std::vector<std::string>& args,
                               std::function<void(std::string_view)> on_output) {
  std::wstring command;
  append_quoted(command, exe.wstring());
  for (const auto& arg : args) {
    command += L' ';
    append_quoted(command, widen(arg));
  }
  HANDLE read_end = nullptr, write_end = nullptr;
  PROCESS_INFORMATION process{};
  {
    std::lock_guard lock(spawn_mutex);
    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    if (!CreatePipe(&read_end, &write_end, &inherit, 1 << 16)) throw Error("Не удалось создать канал процесса.");
    SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);
    const HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr);
    STARTUPINFOW startup{};
    startup.cb = sizeof startup;
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = nul;
    startup.hStdOutput = write_end;
    startup.hStdError = write_end;
    const BOOL started = start_process(exe, command, startup, process);
    CloseHandle(write_end);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!started) {
      CloseHandle(read_end);
      throw Error("Не удалось запустить " + to_utf8(exe.filename()) + ".");
    }
  }
  if (HANDLE job = children_job()) AssignProcessToJobObject(job, process.hProcess);
  ResumeThread(process.hThread);
  CloseHandle(process.hThread);
  return std::make_unique<ChildProcess>(process.hProcess, read_end, std::move(on_output));
}

std::unique_ptr<OutputLock> lock_output(const std::string& key) {
  // Пока один запуск держит канал, второй получает отказ.
  const std::wstring name = L"\\\\.\\pipe\\vot-" + widen(key);
  // Один экземпляр и FILE_FLAG_FIRST_PIPE_INSTANCE: второе создание канала отклоняется,
  // кем бы ни был создан первый.
  SetLastError(ERROR_SUCCESS);
  const HANDLE pipe = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
                                       PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, 4096,
                                       4096, 0, nullptr);
  const DWORD error = GetLastError();
  if (pipe != INVALID_HANDLE_VALUE) {
    if (error != ERROR_ALREADY_EXISTS) return std::make_unique<PipeLock>(pipe);
    CloseHandle(pipe);  // канал уже существовал: папка занята
    return nullptr;
  }
  if (error == ERROR_ACCESS_DENIED || error == ERROR_PIPE_BUSY) return nullptr;
  throw Error("Не удалось создать блокировку папки результата (код " + std::to_string(error) + ").");
}

bool publish_new(const fs::path& temp, const fs::path& target) {
  const auto occupied = [](DWORD error) { return error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS; };
  if (CreateHardLinkW(target.c_str(), temp.c_str(), nullptr)) return true;
  if (occupied(GetLastError())) return false;
  // FAT/exFAT и часть сетевых томов не умеют жёсткие ссылки. Перемещение внутри тома без флага замены
  // тоже атомарно и отказывает, если имя занято.
  if (MoveFileExW(temp.c_str(), target.c_str(), 0)) return true;
  const DWORD error = GetLastError();
  if (occupied(error)) return false;
  throw Error("Не удалось опубликовать готовое видео (код " + std::to_string(error) + ").");
}

namespace {

// Абсолютный путь в форме \\?\, для которой предел в 260 знаков не действует.
std::wstring extended(const fs::path& path) {
  fs::path absolute = fs::absolute(path).lexically_normal();
  if (!absolute.has_filename() && absolute.has_relative_path()) absolute = absolute.parent_path();
  const std::wstring& text = absolute.native();
  if (text.rfind(L"\\\\?\\", 0) == 0) return text;
  if (text.rfind(L"\\\\", 0) == 0) return L"\\\\?\\UNC\\" + text.substr(2);
  return L"\\\\?\\" + text;
}

void remove_tree_extended(const std::wstring& directory) {
  WIN32_FIND_DATAW found;
  const HANDLE search = FindFirstFileW((directory + L"\\*").c_str(), &found);
  if (search != INVALID_HANDLE_VALUE) {
    do {
      const std::wstring name = found.cFileName;
      if (name == L"." || name == L"..") continue;
      const std::wstring child = directory + L"\\" + name;
      const bool is_directory = (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
      const bool is_link = (found.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
      if (is_directory && !is_link) {
        remove_tree_extended(child);
      } else if (is_directory) {
        RemoveDirectoryW(child.c_str());  // сама ссылка, без её цели
      } else {
        if (found.dwFileAttributes & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(child.c_str(), FILE_ATTRIBUTE_NORMAL);
        DeleteFileW(child.c_str());
      }
    } while (FindNextFileW(search, &found));
    FindClose(search);
  }
  RemoveDirectoryW(directory.c_str());
}

}  // namespace

fs::path long_path(const fs::path& path) {
  // Запас до 260 оставлен для имён, которые система добавляет сама.
  if (fs::absolute(path).native().size() < 240) return path;
  return fs::path(extended(path));
}

void remove_tree(const fs::path& directory) noexcept {
  try {
    remove_tree_extended(extended(directory));
  } catch (...) {
    // Уборка не должна ронять вызывающего.
  }
}

void replace_file(const fs::path& temp_file, const fs::path& target_file) {
  const fs::path temp = long_path(temp_file), target = long_path(target_file);
  for (int attempt = 0;; attempt++) {
    if (MoveFileExW(temp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return;
    const DWORD error = GetLastError();
    // Антивирус или индексатор могут на мгновение держать прежний файл открытым.
    if (attempt < 20 && (error == ERROR_ACCESS_DENIED || error == ERROR_SHARING_VIOLATION)) {
      Sleep(50);
      continue;
    }
    throw Error("Не удалось заменить " + to_utf8(target_file.filename()) + " (код " + std::to_string(error) + ").");
  }
}

std::string protect(std::string_view data) {
  DATA_BLOB in{DWORD(data.size()), reinterpret_cast<BYTE*>(const_cast<char*>(data.data()))}, out{};
  if (!CryptProtectData(&in, L"VOT", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out))
    throw Error("Не удалось зашифровать данные средствами Windows (код " + std::to_string(GetLastError()) + ").");
  std::string blob(reinterpret_cast<const char*>(out.pbData), out.cbData);
  LocalFree(out.pbData);
  return blob;
}

std::string unprotect(std::string_view blob) {
  DATA_BLOB in{DWORD(blob.size()), reinterpret_cast<BYTE*>(const_cast<char*>(blob.data()))}, out{};
  if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out))
    throw Error("Не удалось расшифровать сохранённые данные: они записаны другим пользователем Windows или повреждены.");
  std::string data(reinterpret_cast<const char*>(out.pbData), out.cbData);
  SecureZeroMemory(out.pbData, out.cbData);
  LocalFree(out.pbData);
  return data;
}

std::string random_bytes(size_t count) {
  std::string out(count, '\0');
  if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(out.data()), ULONG(count), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
    throw Error("Не удалось получить случайные данные.");
  return out;
}

namespace {
class MutexLock : public OutputLock {
 public:
  explicit MutexLock(HANDLE mutex) : mutex_(mutex) {}
  ~MutexLock() override {
    ReleaseMutex(mutex_);
    CloseHandle(mutex_);
  }

 private:
  HANDLE mutex_;
};
}  // namespace

std::unique_ptr<OutputLock> lock_named(const std::string& name) {
  const HANDLE mutex = CreateMutexW(nullptr, FALSE, (L"Local\\vot-" + widen(name)).c_str());
  if (!mutex) throw Error("Не удалось получить блокировку " + name + ".");
  const DWORD waited = WaitForSingleObject(mutex, INFINITE);
  // WAIT_ABANDONED: прежний владелец завершился, не освободив блокировку; она наша.
  if (waited != WAIT_OBJECT_0 && waited != WAIT_ABANDONED) {
    CloseHandle(mutex);
    throw Error("Не удалось получить блокировку " + name + ".");
  }
  return std::make_unique<MutexLock>(mutex);
}

namespace {
class Module : public Library {
 public:
  explicit Module(HMODULE handle) : handle_(handle) {}
  ~Module() override { FreeLibrary(handle_); }
  void* symbol(const char* name) override { return reinterpret_cast<void*>(GetProcAddress(handle_, name)); }

 private:
  HMODULE handle_;
};
}  // namespace

std::unique_ptr<Library> load_library(const fs::path& file) {
  // Полный путь и LOAD_WITH_ALTERED_SEARCH_PATH: модуль берётся только из указанного места.
  const HMODULE handle = LoadLibraryExW(fs::absolute(file).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
  if (!handle)
    throw Error("Не удалось загрузить модуль " + to_utf8(file.filename()) + " (код " + std::to_string(GetLastError()) + ").");
  return std::make_unique<Module>(handle);
}

std::string library_name(std::string_view base) { return std::string(base) + ".dll"; }

void open_url(const std::string& url) {
  if (url.rfind("https://", 0) != 0) return;
  ShellExecuteW(nullptr, L"open", widen(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

std::string sha256_file(const fs::path& file, CancelToken* cancel) {
  const HANDLE handle = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  if (handle == INVALID_HANDLE_VALUE) throw Error("Не удалось прочитать " + to_utf8(file.filename()) + ".");
  BCRYPT_ALG_HANDLE algorithm = nullptr;
  BCRYPT_HASH_HANDLE hash = nullptr;
  const bool native = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0 &&
                      BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) >= 0;
  Sha256 portable;
  std::vector<unsigned char> buffer(1 << 20);
  std::string result;
  try {
    for (;;) {
      if (cancel) cancel->check();
      DWORD got = 0;
      if (!ReadFile(handle, buffer.data(), DWORD(buffer.size()), &got, nullptr))
        throw Error("Ошибка чтения " + to_utf8(file.filename()) + ".");
      if (!got) break;
      if (native) {
        if (BCryptHashData(hash, buffer.data(), got, 0) < 0) throw Error("Не удалось вычислить SHA-256.");
      } else {
        portable.update(buffer.data(), got);
      }
    }
    if (native) {
      unsigned char digest[32];
      if (BCryptFinishHash(hash, digest, sizeof digest, 0) < 0) throw Error("Не удалось вычислить SHA-256.");
      static const char digits[] = "0123456789abcdef";
      for (unsigned char byte : digest) {
        result += digits[byte >> 4];
        result += digits[byte & 15];
      }
    } else {
      result = portable.hex();
    }
  } catch (...) {
    if (hash) BCryptDestroyHash(hash);
    if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    CloseHandle(handle);
    throw;
  }
  if (hash) BCryptDestroyHash(hash);
  if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
  CloseHandle(handle);
  return result;
}

}  // namespace vot::platform
