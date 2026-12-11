#include "catalog.hpp"

#include <algorithm>

namespace vot::i18n {

const std::vector<LanguageInfo>& languages() {
  static const std::vector<LanguageInfo> all{
      {"ru", "Русский", false},        {"en", "English", false},          {"zh", "简体中文", false},
      {"hi", "हिन्दी", false},           {"es", "Español", false},          {"fr", "Français", false},
      {"ar", "العربية", true},          {"bn", "বাংলা", false},            {"pt", "Português", false},
      {"ur", "اردو", true},             {"id", "Bahasa Indonesia", false}, {"de", "Deutsch", false},
      {"ja", "日本語", false},           {"tr", "Türkçe", false},           {"ko", "한국어", false},
      {"vi", "Tiếng Việt", false},      {"it", "Italiano", false},         {"fa", "فارسی", true},
      {"pl", "Polski", false},          {"uk", "Українська", false}};
  return all;
}

const LanguageInfo* find_language(std::string_view code) {
  for (const LanguageInfo& language : languages())
    if (code == language.code) return &language;
  return nullptr;
}

std::map<std::string, std::string> parse(std::string_view text) {
  std::map<std::string, std::string> entries;
  if (text.substr(0, 3) == "\xEF\xBB\xBF") text.remove_prefix(3);
  while (!text.empty()) {
    const size_t end = std::min(text.find('\n'), text.size());
    std::string_view line = text.substr(0, end);
    text.remove_prefix(std::min(end + 1, text.size()));
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    const size_t equals = line.find('=');
    if (line.empty() || line.front() == '#' || equals == std::string_view::npos || equals == 0) continue;
    std::string value;
    for (size_t i = equals + 1; i < line.size(); i++) {
      if (line[i] == '\\' && i + 1 < line.size() && line[i + 1] == 'n') {
        value += '\n';
        i++;
      } else {
        value += line[i];
      }
    }
    entries.emplace(std::string(line.substr(0, equals)), std::move(value));
  }
  return entries;
}

namespace {

// Подстановка в позиции at: «{цифры}». Возвращает её длину или 0.
size_t placeholder_at(std::string_view text, size_t at, int& number) {
  if (at >= text.size() || text[at] != '{') return 0;
  size_t i = at + 1;
  int value = 0;
  while (i < text.size() && text[i] >= '0' && text[i] <= '9' && i - at < 4) value = value * 10 + (text[i++] - '0');
  if (i == at + 1 || i >= text.size() || text[i] != '}') return 0;
  number = value;
  return i - at + 1;
}

}  // namespace

std::vector<int> placeholders(std::string_view text) {
  std::vector<int> found;
  for (size_t i = 0; i < text.size(); i++) {
    int number = 0;
    if (const size_t length = placeholder_at(text, i, number)) {
      found.push_back(number);
      i += length - 1;
    }
  }
  std::sort(found.begin(), found.end());
  found.erase(std::unique(found.begin(), found.end()), found.end());
  return found;
}

std::string format(std::string_view pattern, const std::vector<std::string>& arguments) {
  std::string out;
  for (size_t i = 0; i < pattern.size(); i++) {
    int number = 0;
    const size_t length = placeholder_at(pattern, i, number);
    if (length && size_t(number) < arguments.size()) {
      out += arguments[size_t(number)];
      i += length - 1;
    } else {
      out += pattern[i];
    }
  }
  return out;
}

void Catalog::set_master(std::string_view text) {
  master_ = parse(text);
  by_text_.clear();
  templates_.clear();
  for (const auto& [key, russian] : master_) {
    by_text_.emplace(russian, key);
    Template pattern;
    pattern.key = key;
    std::string piece;
    for (size_t i = 0; i < russian.size(); i++) {
      int number = 0;
      if (const size_t length = placeholder_at(russian, i, number)) {
        pattern.pieces.push_back(std::move(piece));
        piece.clear();
        pattern.order.push_back(number);
        i += length - 1;
      } else {
        piece += russian[i];
      }
    }
    pattern.pieces.push_back(std::move(piece));
    if (pattern.order.empty()) continue;
    // Две подстановки подряд сверить нельзя: границу между значениями ничто не задаёт.
    bool adjacent = false;
    for (size_t i = 1; i + 1 < pattern.pieces.size(); i++) adjacent = adjacent || pattern.pieces[i].empty();
    for (const std::string& part : pattern.pieces) pattern.weight += part.size();
    if (!adjacent && pattern.weight >= 6) templates_.push_back(std::move(pattern));
  }
  std::stable_sort(templates_.begin(), templates_.end(),
                   [](const Template& a, const Template& b) { return a.weight > b.weight; });
}

void Catalog::set_language(std::string_view text) {
  current_ = parse(text);
  translated_ = !current_.empty();
}

bool Catalog::match(const Template& pattern, std::string_view text, std::vector<std::string>& arguments) {
  const std::string& head = pattern.pieces.front();
  const std::string& tail = pattern.pieces.back();
  if (text.size() < head.size() + tail.size() || text.substr(0, head.size()) != head ||
      text.substr(text.size() - tail.size()) != tail)
    return false;
  arguments.assign(size_t(*std::max_element(pattern.order.begin(), pattern.order.end())) + 1, std::string());
  size_t at = head.size();
  const size_t stop = text.size() - tail.size();
  for (size_t i = 0; i < pattern.order.size(); i++) {
    size_t next = stop;
    if (i + 1 < pattern.order.size()) {
      next = text.find(pattern.pieces[i + 1], at);
      if (next == std::string_view::npos || next + pattern.pieces[i + 1].size() > stop) return false;
    }
    arguments[size_t(pattern.order[i])] = std::string(text.substr(at, next - at));
    at = next + (i + 1 < pattern.order.size() ? pattern.pieces[i + 1].size() : 0);
  }
  return true;
}

std::string Catalog::translate(std::string_view russian) const { return translate(russian, 0); }

std::string Catalog::translate(std::string_view russian, int depth) const {
  if (!translated_ || russian.empty()) return std::string(russian);
  if (const auto known = by_text_.find(russian); known != by_text_.end()) {
    const auto translation = current_.find(known->second);
    return translation == current_.end() ? std::string(russian) : translation->second;
  }
  if (depth >= 3) return std::string(russian);
  std::vector<std::string> arguments;
  for (const Template& pattern : templates_) {
    const auto translation = current_.find(pattern.key);
    if (translation == current_.end() || !match(pattern, russian, arguments)) continue;
    for (std::string& argument : arguments) argument = translate(argument, depth + 1);
    return format(translation->second, arguments);
  }
  return std::string(russian);
}

}  // namespace vot::i18n
