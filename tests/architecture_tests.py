"""Проверки архитектуры на настоящих коммитах во временных репозиториях."""

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


CHECKER = Path(__file__).resolve().parents[1] / "scripts" / "check_architecture.py"


class ArchitectureTests(unittest.TestCase):
  def setUp(self):
    temp = tempfile.TemporaryDirectory(prefix="vot-architecture-")
    self.addCleanup(temp.cleanup)
    self.repo = Path(temp.name)
    self.env = {key: value for key, value in os.environ.items() if not key.startswith("GIT_")}
    self.env.pop("GITHUB_ACTIONS", None)
    self.env.update(GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_NOSYSTEM="1")
    self.git("init", "-q")
    self.git("config", "user.name", "VOT test")
    self.git("config", "user.email", "test@example.invalid")

  def git(self, *args):
    return subprocess.run(["git", *args], cwd=self.repo, env=self.env,
                          check=True, capture_output=True).stdout

  def write(self, name, text):
    path = self.repo / name
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(text.encode("utf-8"))

  def commit(self):
    self.git("add", "-A")
    self.git("commit", "-qm", "test")
    return self.git("rev-parse", "HEAD").decode("ascii").strip()

  def check(self, *args, status=0):
    result = subprocess.run([sys.executable, "-X", "utf8", "-B", str(CHECKER), *args],
                            cwd=self.repo, env=self.env, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, encoding="utf-8")
    self.assertEqual(result.returncode, status, result.stdout)
    return result.stdout

  def test_existing_platform_checks_warn_when_the_file_changes(self):
    name = "src/core/пример.cpp"
    existing = "#ifdef _WIN32\nint n;\n#endif\n"
    self.write(name, existing)
    self.commit()
    self.write(name, "// Изменение в том же файле.\n"
                     + existing.replace("#ifdef _WIN32", "#if defined(_WIN32) // Windows"))
    self.commit()

    output = self.check()
    self.assertIn(f"Предупреждение A7 {name}:2", output)
    self.env["GITHUB_ACTIONS"] = "true"
    self.assertIn(f"::warning::A7 {name}:2", self.check())

  def test_platform_checks_use_the_supplied_base_for_multi_commit_changes(self):
    name = "src/core/example.cpp"
    self.write(name, "#include <unistd.h>\nint n;\n")
    base = self.commit()
    self.write(name, "#include <unistd.h>\nint n;\n#if defined(\\\n_WIN32)\nint m;\n#endif\n")
    self.commit()
    self.write("README.md", "Изменение в другом файле.\n")
    self.commit()

    self.assertEqual(self.check(), "")
    output = self.check("--base", base, status=1)
    self.assertIn(f"Предупреждение A7 {name}:1", output)
    self.assertIn(f"A7 {name}:3 — _WIN32", output)
    self.assertNotIn(f"Предупреждение A7 {name}:3", output)

  def test_platform_exceptions_are_limited_to_the_allowed_code(self):
    header = "src/provider/vot_engine.h"
    abi_export = (
      "#if defined(_WIN32)\n"
      "#if defined(VOT_ENGINE_BUILD)\n"
      "#define VOT_ENGINE_API __declspec(dllexport)\n"
      "#endif\n#endif\n"
    )
    self.write("src/core/platform_posix.cpp", "#include <unistd.h>\n")
    self.write("src/desktop/ui.cpp", "#include <windows.h>\n")
    self.write(header, abi_export)
    self.write("src/core/example.cpp", 'const char* text = R"(\n#include <windows.h>\n)";\n'
                                      "#if 0 // _WIN32\n#endif\n")
    self.commit()
    self.assertEqual(self.check(), "")

    abi_export = abi_export.replace("#if defined(_WIN32)", "#ifdef _WIN32 // Windows")
    self.write(header, abi_export)
    self.commit()
    self.assertEqual(self.check(), "")

    continued_export = abi_export.replace("#ifdef _WIN32 // Windows", "#if defined(\\\n_WIN32)")
    continued_export = continued_export.replace("VOT_ENGINE_API __declspec", "VOT_ENGINE_API \\\n__declspec")
    self.write(header, continued_export)
    self.commit()
    self.assertEqual(self.check(), "")

    self.write(header, abi_export + "#include <windows.h>\n#ifdef _WIN32\n#endif\n")
    self.commit()
    output = self.check(status=1)
    self.assertIn(f"A7 {header}:6 — #include <windows.h>", output)
    self.assertIn(f"A7 {header}:7 — _WIN32", output)
    self.assertNotIn(f"A7 {header}:1", output)

  def test_line_comment_does_not_hide_new_platform_conditions(self):
    name = "src/core/example.cpp"
    existing = "#if FEATURE // Маркер /* в строковом комментарии.\n#ifdef _WIN32\n#endif\n"
    comment = "/* Обычный комментарий. */\n#endif\n"
    self.write(name, existing + comment)
    self.commit()
    self.write(name, existing + "#ifdef _WIN32\n#endif\n" + comment)
    self.commit()

    output = self.check(status=1)
    self.assertIn(f"Предупреждение A7 {name}:2", output)
    self.assertIn(f"A7 {name}:4 — _WIN32", output)
    self.assertNotIn(f"Предупреждение A7 {name}:4", output)

  def test_a_new_platform_condition_keeps_its_own_identity(self):
    name = "src/core/example.cpp"
    self.write(name, "#ifdef _WIN32\nint old_operation;\n#endif\n")
    self.commit()
    self.write(name, "int common_operation;\n#if !defined(_WIN32) && defined(FEATURE)\nint new_operation;\n#endif\n")
    self.commit()

    output = self.check(status=1)
    self.assertIn(f"A7 {name}:2 — _WIN32", output)
    self.assertNotIn(f"Предупреждение A7 {name}:2", output)

  def test_direct_environment_reads_block_even_in_an_unchanged_source(self):
    name = "src/cli/example.tcc"
    self.write(name, 'auto value = std::getenv /* comment */ ("test");\n'
                     'auto other = ((std::getenv))("test");\n')
    self.write("src/core/platform_win32.cpp", "auto size = GetEnvironmentVariableW(name, value, capacity);\n")
    self.write("tests/example.cpp", 'auto value = _wgetenv(L"test");\n')
    self.commit()
    self.write("README.md", "Изменение в другом файле.\n")
    self.commit()

    output = self.check(status=1)
    self.assertIn(f"A8 {name}:1 — getenv", output)
    self.assertIn(f"A8 {name}:2 — getenv", output)
    self.assertNotIn("platform_win32.cpp", output)
    self.assertNotIn("tests/example.cpp", output)

    self.write(name, 'auto value = platform::environment("test"); // std::getenv("test")\n'
                     'const char* text = R"(getenv("test"))";\n'
                     'auto pointer = decltype(&std::getenv)();\n')
    self.commit()
    self.assertEqual(self.check(), "")

  def test_job_boundary_checks_every_committed_source(self):
    name = "src/jobs/nested/example.tpp"
    self.write(name, "#include <src/provider/dubbing.hpp>\n")
    self.commit()
    self.write("README.md", "Изменение в другом файле.\n")
    self.commit()

    self.write(name, '#include "../../core/core.hpp"\n')
    output = self.check(status=1)
    self.assertIn(f"A9 {name}:1", output)
    self.assertIn("AccountGateway", output)

    self.commit()
    self.assertEqual(self.check(), "")


if __name__ == "__main__":
  unittest.main()
