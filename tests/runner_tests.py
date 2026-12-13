"""Проверки запуска VOT с настоящими локальными серверами, без сборки C++."""

import contextlib
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from textwrap import indent
import unittest
from unittest.mock import patch


sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import run_tests


NETWORK = "network_transport_reaches_servers_directly_and_through_socks5"
SYMLINK = "output_reached_through_a_link_to_the_sources_is_rejected"


class RunTests(unittest.TestCase):
  def setUp(self):
    self.processes = []
    popen = subprocess.Popen

    def record(*args, **kwargs):
      process = popen(*args, **kwargs)
      self.processes.append(process)
      return process

    started = patch.object(subprocess, "Popen", record)
    started.start()
    self.addCleanup(started.stop)
    self.addCleanup(self.check_stopped)

  def check_stopped(self):
    running = [process for process in self.processes if process.poll() is None]
    for process in running:
      process.kill()
      process.wait()
    self.assertFalse(running, f"Остались процессы {[p.pid for p in running]}")

  def execute(self, program, name_filter="", timeout=10, *, registered=(NETWORK,)):
    program = ("import sys\nif sys.argv[1:] == ['--list-tests']:\n"
               f"  sys.stdout.writelines(name + '\\n' for name in {tuple(registered)!r})\nelse:\n"
               + indent(program, "  "))
    self.output = io.StringIO()
    with contextlib.redirect_stdout(self.output):
      return run_tests.run([sys.executable, "-I", "-X", "utf8", "-c", program], name_filter, timeout)

  def test_cli_uses_artifact_from_requested_cmake_configuration(self):
    with tempfile.TemporaryDirectory() as directory:
      build = Path(directory).resolve() / "my build"
      exe = build / "Debug" / ("vot-tests.exe" if os.name == "nt" else "vot-tests")
      exe.parent.mkdir(parents=True)
      exe.touch()
      ctest = json.dumps({"tests": [{"name": "vot-tests", "command": [str(exe)]}]})
      results = [subprocess.CompletedProcess([], 0), subprocess.CompletedProcess([], 0),
                 subprocess.CompletedProcess([], 0, stdout=ctest),
                 subprocess.CompletedProcess([], 0, stdout="proxy\nanother\n")]
      popen = subprocess.Popen
      tools = str(Path("tools").resolve())
      output = "ok   proxy  (0.0 с)\n1 passed, 0 failed, 0 skipped, 0 с"

      def run_selected_executable(command, *args, **kwargs):
        self.assertEqual(command, [str(exe), "--bin", tools, "proxy"])
        return popen([sys.executable, "-I", "-X", "utf8", "-c", f"print({output!r})"], *args, **kwargs)

      with patch.object(subprocess, "run", side_effect=results) as commands:
        with patch.object(subprocess, "Popen", side_effect=run_selected_executable):
          with contextlib.redirect_stdout(io.StringIO()):
            code = run_tests.main(["--build-dir", str(build), "--config", "Debug", "--bin", tools,
                                 "--startup-timeout", "2.5", "proxy"])
      self.assertEqual(code, 0)
      self.assertEqual(commands.call_args_list[1].args[0],
                       ["cmake", "--build", str(build), "--config", "Debug", "--target", "vot-tests"])
      self.assertEqual(commands.call_args_list[3].args[0], [str(exe), "--bin", tools, "--list-tests"])

  def test_build_failure_is_returned_before_running_an_existing_binary(self):
    with tempfile.TemporaryDirectory() as directory:
      root = Path(directory).resolve()
      build = root / "build"
      build.mkdir()
      (build / ("vot-tests.exe" if os.name == "nt" else "vot-tests")).touch()

      def command_result(command, **kwargs):
        if command[:2] == ["cmake", "--build"]:
          raise subprocess.CalledProcessError(7, command)
        self.assertEqual(command[:2], ["cmake", "-S"])
        return subprocess.CompletedProcess(command, 0)

      with patch.object(run_tests, "ROOT", root), patch.object(subprocess, "run", side_effect=command_result):
        with patch.object(subprocess, "Popen", side_effect=AssertionError("Запущена старая сборка")):
          with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(run_tests.main(["proxy"]), 7)

  def test_missing_artifact_does_not_fall_back_to_dist(self):
    with tempfile.TemporaryDirectory() as directory:
      root = Path(directory).resolve()
      name = "vot-tests.exe" if os.name == "nt" else "vot-tests"
      dist = root / "dist" / "tests" / name
      dist.parent.mkdir(parents=True)
      dist.touch()
      ctest = json.dumps({"tests": [{"name": "vot-tests", "command": [str(root / "build" / name)]}]})
      results = [subprocess.CompletedProcess([], 0), subprocess.CompletedProcess([], 0),
                 subprocess.CompletedProcess([], 0, stdout=ctest)]
      output, errors = io.StringIO(), io.StringIO()
      with patch.object(run_tests, "ROOT", root), patch.object(subprocess, "run", side_effect=results):
        with contextlib.redirect_stdout(output), contextlib.redirect_stderr(errors):
          self.assertEqual(run_tests.main([]), 1)
      self.assertIn("Не найден исполняемый файл", errors.getvalue())
      self.assertNotIn("Запуск ", output.getvalue())
    self.assertEqual(len(self.processes), 0)

  def test_full_run_uses_live_servers_and_keeps_parent_environment(self):
    program = f"""
import os, socket, sys
from urllib.parse import urlsplit
assert len(sys.argv) == 1
for key, scheme in [('VOT_TEST_HTTP', 'http'), ('VOT_TEST_SOCKS', 'socks5')]:
  address = urlsplit(os.environ[key])
  assert address.scheme == scheme and address.hostname == '127.0.0.1'
  with socket.create_connection((address.hostname, address.port), timeout=3) as client:
    if scheme == 'http':
      client.sendall(b'GET /hello HTTP/1.0\\r\\n\\r\\n')
      assert b'200' in client.recv(128)
    else:
      client.sendall(b'\\x05\\x01\\x00')
      assert client.recv(2) == b'\\x05\\xff'
print('...  {NETWORK}\\rok   {NETWORK}  (0.1 с)')
print('skip {SYMLINK}  (0.0 с)')
print('1 passed, 0 failed, 1 skipped, 0 с')
"""
    with patch.dict(os.environ, VOT_TEST_HTTP="old-http", VOT_TEST_SOCKS="old-socks"):
      self.assertEqual(self.execute(program, registered=(NETWORK, SYMLINK)), 0)
      self.assertEqual(os.environ["VOT_TEST_HTTP"], "old-http")
      self.assertEqual(os.environ["VOT_TEST_SOCKS"], "old-socks")
    self.assertEqual(len(self.processes), 3)
    self.assertIn(f"ok   {NETWORK}", self.output.getvalue())
    self.assertNotIn("socks5://", self.output.getvalue())

  def test_filtered_run_does_not_start_servers_unless_the_network_test_matches(self):
    program = """
import os, sys
assert sys.argv[1:] == ['another']
assert 'VOT_TEST_HTTP' not in os.environ and 'VOT_TEST_SOCKS' not in os.environ
print('ok   another  (0.0 с)')
print('1 passed, 0 failed, 0 skipped, 0 с')
"""
    with patch.dict(os.environ, VOT_TEST_HTTP="old-http", VOT_TEST_SOCKS="old-socks"):
      self.assertEqual(self.execute(program, "another", registered=(NETWORK, "another")), 0)
    self.assertEqual(len(self.processes), 2)

  def test_empty_selection_fails(self):
    with self.assertRaisesRegex(run_tests.RunError, "не найдено"):
      self.execute("raise AssertionError('Запущена пустая выборка')", "unknown")
    self.assertEqual(len(self.processes), 1)

  def test_empty_registry_fails(self):
    with self.assertRaisesRegex(run_tests.RunError, "не зарегистрировал"):
      self.execute("raise AssertionError('Запущена пустая выборка')", registered=())
    self.assertEqual(len(self.processes), 1)

  def test_full_run_requires_registered_network_test_before_running_tests(self):
    program = "print('ok   another  (0.1 с)\\n1 passed, 0 failed, 0 skipped, 0 с')"
    with self.assertRaisesRegex(run_tests.RunError, f"отсутствует обязательный сетевой тест {NETWORK}"):
      self.execute(program, registered=("another",))
    self.assertEqual(len(self.processes), 1)

  def test_full_run_checks_test_names_even_when_the_count_matches(self):
    program = f"""
print('ok   {NETWORK}  (0.1 с)')
print('ok   first  (0.1 с)')
print('ok   unexpected  (0.1 с)')
print('3 passed, 0 failed, 0 skipped, 0 с')
"""
    with self.assertRaisesRegex(run_tests.RunError, "missing_result.*unexpected"):
      self.execute(program, registered=(NETWORK, "first", "missing_result"))

  def test_summary_counters_must_match_verdicts(self):
    program = "print('ok   first  (0.1 с)\\n0 passed, 0 failed, 1 skipped, 0 с')"
    with self.assertRaisesRegex(run_tests.RunError, "Счётчики"):
      self.execute(program, "first", registered=("first",))

  def test_duplicate_verdict_fails(self):
    program = "print('ok   first  (0.1 с)\\nok   first  (0.1 с)\\n2 passed, 0 failed, 0 skipped, 0 с')"
    with self.assertRaisesRegex(run_tests.RunError, "Повторный результат.*first"):
      self.execute(program, "first", registered=("first",))

  def test_all_skipped_selection_fails_even_for_an_optional_test(self):
    program = f"print('skip {SYMLINK}  (0.0 с)\\n0 passed, 0 failed, 1 skipped, 0 с')"
    with self.assertRaisesRegex(run_tests.RunError, "Не выполнено ни одного"):
      self.execute(program, "link_to_the_sources", registered=(SYMLINK,))

  def test_network_skip_fails_even_with_other_passes(self):
    program = f"""
print('ok   another  (0.1 с)')
print('...  {NETWORK}\\rskip {NETWORK}  (0.0 с)')
print('1 passed, 0 failed, 1 skipped, 0 с')
"""
    with self.assertRaisesRegex(run_tests.RunError, NETWORK):
      self.execute(program, registered=(NETWORK, "another"))

  def test_missing_network_verdict_fails(self):
    with self.assertRaisesRegex(run_tests.RunError, NETWORK):
      self.execute("print('ok   another  (0.1 с)\\n1 passed, 0 failed, 0 skipped, 0 с')")

  def test_missing_summary_fails(self):
    with self.assertRaisesRegex(run_tests.RunError, "итог"):
      self.execute("print('ok   another  (0.1 с)')", "another", registered=("another",))

  def test_native_error_code_survives(self):
    self.assertEqual(self.execute("raise SystemExit(3)", NETWORK), 3)

  def test_unrelated_failure_does_not_dump_successful_server_log(self):
    fixture = """
import sys, time
print('expected cancellation', file=sys.stderr, flush=True)
print('VOT_TEST_HTTP=http://127.0.0.1:42')
print('VOT_TEST_SOCKS=socks5://u:p@127.0.0.1:43', flush=True)
time.sleep(60)
"""
    program = f"""
print('ok   {NETWORK}  (0.1 с)')
print('FAIL another  (0.1 с)')
print('1 passed, 1 failed, 0 skipped, 0 с')
raise SystemExit(1)
"""
    errors = io.StringIO()
    with patch.object(run_tests, "FIXTURE", [sys.executable, "-I", "-c", fixture]):
      with contextlib.redirect_stderr(errors):
        self.assertEqual(self.execute(program), 1)
    self.assertIn("FAIL another", self.output.getvalue())
    self.assertEqual(errors.getvalue(), "")

  def test_failed_launch_stops_fixture(self):
    popen = subprocess.Popen

    def fail_test_launch(command, *args, **kwargs):
      if command[-1] == NETWORK:
        raise OSError("Не удалось запустить тест")
      return popen(command, *args, **kwargs)

    with patch.object(subprocess, "Popen", side_effect=fail_test_launch), self.assertRaises(OSError):
      self.execute("pass", NETWORK)
    self.assertEqual(len(self.processes), 2)

  def test_early_fixture_exit_reports_startup_error(self):
    program = "import sys; sys.exit('startup failed')"
    errors = io.StringIO()
    with patch.object(run_tests, "FIXTURE", [sys.executable, "-I", "-c", program]):
      with contextlib.redirect_stderr(errors), self.assertRaisesRegex(run_tests.RunError, "до готовности"):
        self.execute("pass")
    self.assertIn("startup failed", errors.getvalue())
    self.assertEqual(len(self.processes), 2)

  def test_readiness_timeout_stops_partial_fixture(self):
    program = "import time; print('VOT_TEST_HTTP=http://127.0.0.1:42', flush=True); time.sleep(60)"
    with patch.object(run_tests, "FIXTURE", [sys.executable, "-I", "-c", program]):
      with self.assertRaisesRegex(run_tests.RunError, "время"):
        self.execute("pass", timeout=0.3)
    self.assertEqual(len(self.processes), 2)

  def test_invalid_fixture_is_rejected_without_printing_password(self):
    program = """
import time
print('VOT_TEST_HTTP=http://127.0.0.1:42')
print('VOT_TEST_SOCKS=socks5://user:secret@example.invalid:43', flush=True)
time.sleep(60)
"""
    with patch.object(run_tests, "FIXTURE", [sys.executable, "-I", "-c", program]):
      with self.assertRaisesRegex(run_tests.RunError, "неверные адреса") as error:
        self.execute("pass")
    self.assertNotIn("secret", str(error.exception))
    self.assertEqual(len(self.processes), 2)

  def test_interrupt_stops_servers_and_test_process(self):
    with patch.object(run_tests, "read_results", side_effect=KeyboardInterrupt):
      with self.assertRaises(KeyboardInterrupt):
        self.execute("import time; time.sleep(60)")
    self.assertEqual(len(self.processes), 3)


if __name__ == "__main__":
  unittest.main()
