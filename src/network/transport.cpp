#include "transport.hpp"

#include <regex>

namespace vot::network {

std::string url_encode(std::string_view text) {
  static const char digits[] = "0123456789ABCDEF";
  std::string out;
  for (const unsigned char c : text) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
        c == '~') {
      out += char(c);
    } else {
      out += '%';
      out += digits[c >> 4];
      out += digits[c & 15];
    }
  }
  return out;
}

std::string form_encode(const Fields& fields) {
  std::string out;
  for (const auto& [name, value] : fields) {
    if (!out.empty()) out += '&';
    out += url_encode(name) + "=" + url_encode(value);
  }
  return out;
}

std::string normalize_proxy(std::string_view address) {
  std::string text(address);
  const auto first = text.find_first_not_of(" \t\r\n"), last = text.find_last_not_of(" \t\r\n");
  if (first == std::string::npos) return {};
  text = text.substr(first, last - first + 1);
  // Некоторые мобильные провайдеры дописывают после порта метку места и ссылку обновления адреса.
  static const std::regex suffix("(@(?:\\[[0-9a-f:]+\\]|[\\w.-]+):\\d+):Mob[\\s\\S]*$", std::regex::icase);
  text = std::regex_replace(text, suffix, "$1");
  static const std::regex shape("^(socks5h?)://(?:([^\\s/@]*)@)?(\\[[0-9a-f:]+\\]|[\\w.-]+):(\\d{1,5})/?$", std::regex::icase);
  std::smatch match;
  if (!std::regex_match(text, match, shape)) {
    if (text.find("://") != std::string::npos && !std::regex_search(text, std::regex("^socks5h?://", std::regex::icase)))
      throw Error("Нужен прокси socks5:// или socks5h://.");
    throw Error("Некорректный адрес SOCKS5.");
  }
  const std::string credentials = match[2].matched ? match[2].str() + "@" : "";
  return "socks5h://" + credentials + match[3].str() + ":" + match[4].str();
}

}  // namespace vot::network
