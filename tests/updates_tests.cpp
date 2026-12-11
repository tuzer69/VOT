// Проверка новой версии приложения: сравнение версий, срок между проверками, ответы GitHub. GitHub подменён.
#include "../src/updates/updates.hpp"
#include "support.hpp"

using namespace vot;
using namespace vot::testing;

namespace {

struct FakeGitHub : network::Transport {
  int status = 200;
  std::string tag = "v0.2.0", page = "https://github.com/o/r/releases/tag/v0.2.0", retry_after;
  bool offline = false;
  std::vector<network::Request> seen;
  network::Response send(const network::Request& request, CancelToken*) override {
    seen.push_back(request);
    if (offline) throw network::NetworkError("нет сети");
    network::Response reply;
    reply.status = status;
    reply.retry_after = retry_after;
    if (status == 200) reply.body = Json{{"tag_name", tag}, {"html_url", page}}.dump();
    return reply;
  }
};

std::string joined(const std::vector<std::string>& lines) {
  std::string text;
  for (const std::string& line : lines) text += line + " ";
  return text;
}

}  // namespace

TEST(versions_are_compared_by_numbers_and_the_interval_is_one_of_four) {
  CHECK(updates::newer("v1.2.10", "1.2.9"));
  CHECK(updates::newer("0.2", "0.1.9"));
  CHECK(updates::newer("1.0.0-beta", "0.9"));
  CHECK(!updates::newer("1.2", "1.2.0"));
  CHECK(!updates::newer("0.1.0", "0.1.0"));
  CHECK(!updates::newer("0.2", "0.10"));
  CHECK(!updates::newer("release", "0.1"));
  CHECK(!updates::newer("", "0.1"));
  for (const int days : {1, 3, 7, 30}) CHECK_EQ(updates::normal_interval(days), days);
  for (const int days : {0, 2, -5, 365}) CHECK_EQ(updates::normal_interval(days), 1);
}

TEST(update_check_names_the_new_release_and_waits_for_the_chosen_interval) {
  Fixture f;
  FakeGitHub github;
  int64_t now = 1800000000;
  updates::Options options;
  options.layout = f.layout;
  options.repository = "o/r";
  options.version = "0.1.0";
  options.github = "https://api.test";
  options.now = [&] { return now; };
  updates::Checker checker(options, github);
  CHECK(checker.due(1));
  CHECK(contains(joined(checker.status().lines), "Установлена версия 0.1.0."));
  CHECK(contains(joined(checker.status().lines), "Проверка ещё не выполнялась."));

  checker.check();
  updates::Status status = checker.status();
  CHECK(status.available);
  CHECK_EQ(status.latest, "v0.2.0");
  CHECK_EQ(status.page, "https://github.com/o/r/releases/tag/v0.2.0");
  CHECK(contains(joined(status.lines), "Доступна новая версия: v0.2.0."));
  // Запрос один, к репозиторию приложения, без доступа Яндекса.
  CHECK_EQ(github.seen.size(), 1u);
  CHECK_EQ(github.seen[0].url, "https://api.test/repos/o/r/releases/latest");
  for (const auto& [name, value] : github.seen[0].headers) CHECK(name != "Authorization" && name != "Cookie");

  // Срок: день, 3 дня, 7 дней, месяц.
  CHECK(!checker.due(1));
  now += 25 * 3600;
  CHECK(checker.due(1));
  CHECK(!checker.due(3));
  now += 2 * 86400;
  CHECK(checker.due(3));
  CHECK(!checker.due(7));
  now += 4 * 86400;
  CHECK(checker.due(7));
  CHECK(!checker.due(30));
  now += 23 * 86400;
  CHECK(checker.due(30));

  // Та же версия, что установлена.
  github.tag = "0.1.0";
  checker.check();
  status = checker.status();
  CHECK(!status.available);
  CHECK(contains(joined(status.lines), "Это последняя версия."));

  // Сбой сети: прежние сведения остаются, повтор через час, а не через выбранный срок.
  github.tag = "v0.3.0";
  checker.check();
  github.offline = true;
  checker.check();
  status = checker.status();
  CHECK(status.available);
  CHECK_EQ(status.latest, "v0.3.0");
  CHECK(contains(joined(status.lines), "Нет связи с GitHub."));
  CHECK(!checker.due(30));
  now += 3601;
  CHECK(checker.due(30));
  github.offline = false;

  // Лимит GitHub: повтор через срок из ответа.
  github.status = 429;
  github.retry_after = "7200";
  checker.check();
  CHECK(contains(joined(checker.status().lines), "GitHub ограничил число запросов."));
  now += 3601;
  CHECK(!checker.due(1));
  now += 3600;
  CHECK(checker.due(1));
  // У репозитория ещё нет релизов.
  github.status = 404;
  checker.check();
  CHECK(contains(joined(checker.status().lines), "У приложения пока нет опубликованных версий."));
  // Неожиданный ответ.
  github.status = 500;
  checker.check();
  CHECK(contains(joined(checker.status().lines), "GitHub ответил не так, как ожидалось (код 500)."));

  // Адрес страницы из ответа открывается, только если он на github.com.
  github.status = 200;
  github.tag = "v0.4.0";
  github.page = "https://example.com/download.exe";
  checker.check();
  CHECK_EQ(checker.status().page, "https://github.com/o/r/releases/latest");
}

TEST(update_check_does_nothing_without_a_repository) {
  Fixture f;
  FakeGitHub github;
  for (const char* repository : {"", "one", "a/b/c", "../x", "o/r?x=1"}) {
    updates::Options options;
    options.layout = f.layout;
    options.repository = repository;
    options.version = "0.1.0";
    updates::Checker checker(options, github);
    CHECK(!checker.due(1));
    checker.check();
    CHECK(github.seen.empty());
    CHECK(contains(joined(checker.status().lines), "Адрес репозитория в этой сборке не задан."));
    CHECK(!checker.status().available);
  }
}
