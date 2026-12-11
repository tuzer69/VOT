// Переводы интерфейса. Строки программы написаны по-русски; каталог подставляет вместо них перевод
// на выбранный язык. Файлы языков — текст UTF-8 со строками «ключ=перевод» (src/desktop/lang).
// Здесь нет Win32: каталог одинаково работает в окне и в проверках.
#pragma once

#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace vot::i18n {

struct LanguageInfo {
  const char* code;  // двухбуквенный код, он же имя файла и код флага
  const char* name;  // название на самом языке
  bool rtl;          // письмо справа налево
};
// Языки интерфейса; первый — русский, язык исходных строк.
const std::vector<LanguageInfo>& languages();
const LanguageInfo* find_language(std::string_view code);

// Разбор файла языка. Пустые строки и строки с # в начале пропускаются; \n в значении — перевод строки.
std::map<std::string, std::string> parse(std::string_view text);
// Номера подстановок {0}, {1}… в порядке возрастания, без повторов.
std::vector<int> placeholders(std::string_view text);

class Catalog {
 public:
  // Русские строки по ключам (ru.txt). Задаются один раз.
  void set_master(std::string_view text);
  // Переводы выбранного языка. Пустой текст возвращает русский.
  void set_language(std::string_view text);

  // Перевод русской строки. Строка, которой нет в каталоге, сверяется с шаблонами вида
  // «Часть {0} из {1} отправлена в VOT»: подставленные значения переводятся тем же способом.
  // Если перевода нет, возвращается исходная строка.
  std::string translate(std::string_view russian) const;

  const std::map<std::string, std::string>& master() const { return master_; }

 private:
  struct Template {
    std::string key;
    std::vector<std::string> pieces;  // текст между подстановками: pieces.size() == order.size() + 1
    std::vector<int> order;           // номера подстановок в порядке появления
    size_t weight = 0;                // длина постоянного текста: более точный шаблон сверяется раньше
  };
  std::string translate(std::string_view russian, int depth) const;
  static bool match(const Template& pattern, std::string_view text, std::vector<std::string>& arguments);

  std::map<std::string, std::string> master_, current_;
  std::map<std::string, std::string, std::less<>> by_text_;  // русская строка → ключ
  std::vector<Template> templates_;
  bool translated_ = false;
};

// Подставляет значения вместо {0}, {1}… Лишние подстановки остаются как есть.
std::string format(std::string_view pattern, const std::vector<std::string>& arguments);

}  // namespace vot::i18n
