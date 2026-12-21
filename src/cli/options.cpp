#include "options.hpp"

#include <cstdlib>
#include <set>

#include "../core/core.hpp"
#include "../network/transport.hpp"

namespace vot::cli {

const char kUsage[] =
    "VOT  |  vot-cli \"папка или видео\" [--output \"папка результата\"] [--voice standard] [--limit 5] "
    "[--jobs 4] [--lang auto] [--to ru] [--proxy URL] [--account ID]\n"
    "По умолчанию: Live Voice, перевод на русский и прямое соединение. Короткая форма --output: -o. "
    "Языки перевода --to: ru, en, kk.\n"
    "Аккаунты Яндекса:  vot-cli login [--account ID] [--proxy URL]  |  login --check  |  accounts  |  "
    "logout ID  |  oauth-client [--clear]\n"
    "Коды возврата: 0 — готово, 1 — ошибка или нужен вход, 2 — неверный вызов, 130 — остановлено.";

Options parse(const std::vector<std::string>& args) {
  static const std::set<std::string> known{"proxy", "jobs", "lang", "voice", "limit", "output", "account", "to"};
  Options options;
  for (size_t i = 0; i < args.size(); i++) {
    const std::string& arg = args[i];
    if (arg == "--help") {
      options.help = true;
    } else if (arg == "-o" || arg.rfind("--", 0) == 0) {
      std::string name = arg == "-o" ? "output" : arg.substr(2), value;
      const size_t equals = name.find('=');
      const bool inline_value = arg != "-o" && equals != std::string::npos;
      if (inline_value) {
        value = name.substr(equals + 1);
        name.resize(equals);
      }
      if (!known.count(name)) throw Error("Неизвестный параметр " + arg + ".");
      if (!inline_value) {
        if (i + 1 >= args.size()) throw Error("Параметру " + arg + " нужно значение.");
        value = args[++i];
      }
      options.values[name] = value;
    } else {
      options.positionals.push_back(arg);
    }
  }
  return options;
}

namespace {

uint64_t positive_integer(const std::string& text, const char* message) {
  if (text.empty() || text.size() > 15 || text.find_first_not_of("0123456789") != std::string::npos) throw Error(message);
  const uint64_t value = std::strtoull(text.c_str(), nullptr, 10);
  if (!value) throw Error(message);
  return value;
}

}  // namespace

const std::string* Options::value(const char* name) const {
  const auto it = values.find(name);
  return it == values.end() ? nullptr : &it->second;
}

jobs::BatchRequest Options::request() const {
  jobs::BatchRequest request;
  request.input = fs::absolute(from_utf8(positionals[0]));
  if (const auto* voice = value("voice")) {
    const auto parsed = results::parse_voice(*voice);
    if (!parsed) throw Error("Выберите --voice live или --voice standard.");
    request.voice = *parsed;
  }
  if (const auto* limit = value("limit"))
    request.limit = positive_integer(*limit, "--limit должен быть положительным целым числом.");
  if (const auto* count = value("jobs")) {
    const uint64_t parsed = positive_integer(*count, "--jobs должен быть целым числом от 1 до 12.");
    if (parsed > 12) throw Error("--jobs должен быть целым числом от 1 до 12.");
    request.jobs = int(parsed);
  }
  if (const auto* lang = value("lang")) request.language = *lang;
  if (const auto* target = value("to")) request.target = *target;
  if (const auto* output = value("output")) {
    if (output->find_first_not_of(" \t") == std::string::npos) throw Error("Укажите путь в --output.");
    request.output = fs::absolute(from_utf8(*output));
  }
  if (const auto* proxy = value("proxy"))
    if (proxy->find_first_not_of(" \t") == std::string::npos) throw Error("Укажите адрес SOCKS5 после --proxy.");
  jobs::validate(request);
  return request;
}

std::string resolve_proxy(const std::string* option) {
  if (!option) return {};
  if (option->find_first_not_of(" \t") == std::string::npos) throw Error("Укажите адрес SOCKS5 после --proxy.");
  return network::normalize_proxy(*option);
}

}  // namespace vot::cli
