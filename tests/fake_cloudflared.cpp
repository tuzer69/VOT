// Подмена cloudflared для проверок: ведёт себя как Quick Tunnel, но в сеть не выходит.
// Адрес «туннеля» содержит порт локального сервера, чтобы проверка могла обратиться к нему напрямую.
// Файлы-сигналы во временном каталоге: vot-fake-cloudflared.fail — завершиться с ошибкой при запуске,
// vot-fake-cloudflared.stop — завершиться во время работы (файл при этом удаляется).
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>

int main(int argc, char** argv) {
  namespace fs = std::filesystem;
  std::string port;
  for (int i = 1; i + 1 < argc; i++)
    if (std::string(argv[i]) == "--url") {
      const std::string url = argv[i + 1];
      port = url.substr(url.rfind(':') + 1);
    }
  const fs::path signals = fs::temp_directory_path();
  std::error_code error;
  if (port.empty() || fs::exists(signals / "vot-fake-cloudflared.fail", error)) {
    std::fprintf(stderr, "ERR failed to request quick Tunnel: error=\"no network\"\n");
    return 1;
  }
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count() % 1000000;
  std::fprintf(stderr, "INF Requesting new quick Tunnel on trycloudflare.com...\n");
  std::fprintf(stderr, "INF |  https://p%s-%lld.trycloudflare.com  |\n", port.c_str(), static_cast<long long>(stamp));
  std::fflush(stderr);
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  std::fprintf(stderr, "INF Registered tunnel connection connIndex=0 protocol=http2\n");
  std::fflush(stderr);
  const fs::path stop = signals / "vot-fake-cloudflared.stop";
  for (;;) {
    if (fs::exists(stop, error)) {
      fs::remove(stop, error);
      return 0;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
}
