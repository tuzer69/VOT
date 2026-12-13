"""Проверки настоящего pre-commit в изолированных репозиториях без создания коммитов."""

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


class PreCommitTests(unittest.TestCase):
  def setUp(self):
    temp = tempfile.TemporaryDirectory(prefix="vot-hook-")
    self.addCleanup(temp.cleanup)
    self.repo = Path(temp.name)
    # Даже при запуске из другого хука не наследуем его репозиторий и индекс.
    self.env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
    self.env.update(GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_NOSYSTEM="1")
    self.git("init", "-q")
    for name in (".githooks/pre-commit", "scripts/check_staged.py", ".gitattributes", ".gitignore"):
      file = self.repo / name
      file.parent.mkdir(parents=True, exist_ok=True)
      shutil.copyfile(ROOT / name, file)
    (self.repo / ".githooks/pre-commit").chmod(0o755)
    self.git("config", "--local", "core.hooksPath", ".githooks")
    self.git("add", ".gitattributes")

  def git(self, *args, data=None, check=True):
    return subprocess.run(["git", *args], cwd=self.repo, env=self.env, input=data,
                          capture_output=True, check=check)

  def stage(self, name, data):
    file = self.repo / name
    file.parent.mkdir(parents=True, exist_ok=True)
    file.write_bytes(data)
    self.git("add", "-f", "--", name)
    return file

  def hook(self, *errors):
    result = self.git("hook", "run", "pre-commit", check=False)
    output = result.stderr.decode("utf-8", "replace")
    self.assertEqual(result.returncode, 1 if errors else 0, output)
    for error in errors:
      self.assertIn(error, output)
    return output

  def test_a9_reads_the_index(self):
    name = "src/jobs/batch.cpp"
    bad = b'#include "batch.hpp"\n#include "../accounts/accounts.hpp"\n'
    good = b'#include "batch.hpp"\n#include "../core/core.hpp"\n'
    file = self.stage(name, bad)
    file.write_bytes(good)
    self.hook(f"A9 {name}:2", "../accounts/accounts.hpp", "AccountGateway")

    self.stage(name, good)
    file.write_bytes(bad)
    self.hook()

  def test_a9_ignores_comments_and_literals(self):
    name = "src/jobs/example.cpp"
    example = r'''// #include "../accounts/accounts.hpp"
/*
#include "../provider/dubbing.hpp"
*/
const auto count = 1'000;
const auto example = u8R"doc(
#include "../network/transport.hpp"
)do\
c"
#include "../desktop/ui.hpp"
)doc";
const auto continued = "text with an escaped \"quote\" \
#include <cli/example.hpp>";
// Следующая физическая строка тоже часть комментария. \
#include "../accounts/accounts.hpp"
'''.encode()
    self.stage(name, example)
    self.hook()

    self.stage(name, example + b'#include "../accounts/accounts.hpp"\n')
    line = example.count(b"\n") + 1
    output = self.hook(f"A9 {name}:{line}")
    self.assertEqual(output.count("A9 "), 1, output)

  def test_a9_reports_direct_includes_in_nested_sources(self):
    name = "src/jobs/папка с пробелами/example.inl"
    self.stage(name, r'''#include "local.hpp"
# include "../.././accounts/accounts.hpp"
#in\
clude <provider/dubbing.hpp>
/* Комментарий
*/ # /* пробел */ include "src/./network/transport.hpp"
%:include <src/jobs/../desktop/ui.hpp>
#include "..\..\cli\entry.hpp"
'''.encode())
    locations = [(2, "accounts"), (3, "provider"), (6, "network"), (7, "desktop"), (8, "cli")]
    output = self.hook(*(f"A9 {name}:{line}: src/jobs не может подключать src/{module}"
                         for line, module in locations))
    self.assertEqual(output.count("A9 "), len(locations), output)

  def test_a9_allows_local_dependencies_and_adapters(self):
    self.stage("src/jobs/batch.hpp", b'''#include <thread>
#include "journal.hpp"
#include "../core/core.hpp"
#include "../results/results.hpp"
#include "../media/media.hpp"
#include "../network/../results/results.hpp"
#include "local/network/transport.hpp"
''')
    self.stage("src/accounts/batch_gateway.hpp", b'#include "../jobs/batch.hpp"\n')
    self.stage("src/jobs_extra/example.cpp", b'#include "../network/transport.hpp"\n')
    self.hook()

  def test_a9_rejects_forbidden_includes_in_headers(self):
    header = "src/jobs/batch.hpp"
    uppercase_header = "src/jobs/details.HPP"
    self.stage(header, b'''#include "../accounts/accounts.hpp"
#include "../Network/transport.hpp"
''')
    self.stage(uppercase_header, b'#include "../provider/dubbing.hpp"\n')
    self.hook(f"A9 {header}:1: src/jobs не может подключать src/accounts",
              f"A9 {header}:2: src/jobs не может подключать src/network",
              f"A9 {uppercase_header}:1: src/jobs не может подключать src/provider")

  def test_a9_allows_include_examples_in_documentation(self):
    self.stage("src/jobs/notes.md", b'```cpp\n#include "../network/transport.hpp"\n```\n')
    self.hook()

  def test_a16_forced_add_and_removal(self):
    blocked = ["demo/STATE/log.bin", "a.account", "a.dpapi", "a.SECRET", "settings.json",
               "history.json", "sub/update.json", "yandex-retry.json"]
    for name in blocked:
      self.stage(name, b"private-test-value\0")
    output = self.hook("A16", "git rm --cached", *blocked)
    self.assertNotIn("private-test-value", output)
    self.git("rm", "-q", "--cached", "--", *blocked)
    self.stage("docs/state.md", b"Example\n")
    self.hook()

  def test_a23_catalog_and_partial_staging(self):
    name = "src/desktop/lang/ru.txt"
    bad = b"title=First\ntitle=Second\nmissing\n=no key\nempty=\nbad key=text\n"
    good = "# Пример\n\ntitle=Значение=1\\n2\n".encode()
    file = self.stage(name, bad)
    file.write_bytes(good)
    self.hook("A23", "title", "строке 1", *(f"{name}:{n}" for n in range(2, 7)))
    self.assertEqual(self.git("show", ":" + name).stdout, bad)
    self.assertEqual(file.read_bytes(), good)
    self.stage(name, good)
    self.stage("src/desktop/lang/en.txt", b"title=Value\n")
    file.write_bytes(bad)
    self.hook()

  def test_a26_index_bytes_and_exceptions(self):
    name = "папка с пробелами/test.txt"
    for data, reason in [(b"no newline", "LF"), (b"text \t\n", "пробелы"),
                         (b"\xff\n", "кодировка"), (b"\xef\xbb\xbftext\n", "BOM"),
                         (b"text\r\n", "CR")]:
      with self.subTest(reason=reason):
        # Обходим нормализацию Git, чтобы проверить именно байты с CRLF в индексе.
        oid = self.git("hash-object", "-w", "--stdin", data=data).stdout.strip().decode()
        self.git("update-index", "--add", "--cacheinfo", "100644", oid, name)
        self.hook("A26", name, reason)
    self.stage(name, "Текст\n".encode())
    self.stage("example.md", b"line  \n")
    self.stage("example.cmd", b"echo ok\r\n")
    self.stage("image.png", b"\xff\x00")
    self.stage("licenses/example.txt", b"original ")
    self.stage("third_party/example.hpp", b"original ")
    self.hook()


if __name__ == "__main__":
  unittest.main()
