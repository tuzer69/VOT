"""Проверки запуска VOT с настоящими локальными серверами, без сборки C++."""

import contextlib
import io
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
    self.output = tempfile.TemporaryFile(mode="w+t", encoding="utf-8", errors="replace")
    self.addCleanup(self.output.close)
    popen = subprocess.Popen

    def record(*args, **kwargs):
      if kwargs.get("stdout") is None:
        kwargs["stdout"] = self.output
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

  def execute(self, program, name_filter="", timeout=10, *, registered=(NETWORK,), require_symlink_test=False):
    program = f"""
import json, sys
from pathlib import Path
if sys.argv[1] == '--list-tests':
  selection = ''
  if len(sys.argv) > 2:
    assert sys.argv[2] == '--filter'
    selection = sys.argv[3]
  sys.stdout.writelines(name + '\\n' for name in {registered!r} if selection in name)
else:
  assert sys.argv[-2] == '--report'
  report_path = Path(sys.argv[-1])
  del sys.argv[-2:]

  def write_report(results, counts=None):
    if counts is None:
      counts = {{status: sum(result == status for _, result in results)
                for status in ('passed', 'failed', 'skipped')}}
    data = {{'counts': counts, 'results': [{{'name': name, 'status': status}} for name, status in results]}}
    report_path.write_text(json.dumps(data), encoding='utf-8')
""" + indent(program, "  ")
    return run_tests.run([sys.executable, "-I", "-X", "utf8", "-c", program], name_filter, timeout,
                         require_symlink_test=require_symlink_test)

  def read_output(self):
    self.output.seek(0)
    return self.output.read()

  def write_location(self, build, exe, config=None):
    locations = build / "CMakeFiles" / "vot-test-runner"
    locations.mkdir(parents=True, exist_ok=True)
    name = f"vot-tests-{config}.path" if config else "vot-tests.path"
    (locations / name).write_text(f"{exe}\n", encoding="utf-8")

  def test_cli_uses_artifact_from_requested_cmake_configuration(self):
    with tempfile.TemporaryDirectory() as directory:
      build = Path(directory).resolve() / "my build"
      exe = build / "Debug" / ("vot-tests.exe" if os.name == "nt" else "vot-tests")
      exe.parent.mkdir(parents=True)
      exe.touch()
      self.write_location(build, exe, "Debug")
      tools = str(Path("tools").resolve())
      with patch.object(subprocess, "run", return_value=subprocess.CompletedProcess([], 0)) as commands:
        with patch.object(run_tests, "run", return_value=0) as run, contextlib.redirect_stdout(io.StringIO()):
          code = run_tests.main(["--build-dir", str(build), "--config", "Debug", "--bin", tools,
                                 "--startup-timeout", "2.5", "proxy"])
      self.assertEqual(code, 0)
      run.assert_called_once_with([str(exe), "--bin", tools], "proxy", 2.5, require_symlink_test=False)
      self.assertEqual(commands.call_count, 2)
      self.assertEqual(commands.call_args_list[1].args[0],
                       ["cmake", "--build", str(build), "--config", "Debug", "--target", "vot-tests"])

  def test_no_build_uses_prebuilt_target_without_cmake_or_ctest(self):
    with tempfile.TemporaryDirectory() as directory:
      build = Path(directory).resolve()
      exe = build / ("vot-tests.exe" if os.name == "nt" else "vot-tests")
      exe.touch()
      self.write_location(build, exe)
      with patch.object(subprocess, "run", side_effect=AssertionError("Запущена сборка или CTest")):
        with patch.object(run_tests, "run", return_value=0) as run, contextlib.redirect_stdout(io.StringIO()):
          args = ["--no-build", "--build-dir", str(build), "--bin", directory, "--require-symlink-test", "proxy"]
          self.assertEqual(run_tests.main(args), 0)
      run.assert_called_once_with([str(exe), "--bin", str(build)], "proxy", 10, require_symlink_test=True)

  def test_build_failure_is_returned_before_running_an_existing_binary(self):
    with tempfile.TemporaryDirectory() as directory:
      root = Path(directory).resolve()
      build = root / "build"
      build.mkdir()
      exe = build / ("vot-tests.exe" if os.name == "nt" else "vot-tests")
      exe.touch()
      self.write_location(build, exe)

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
      self.write_location(root / "build", root / "build" / name)
      output, errors = io.StringIO(), io.StringIO()
      with patch.object(run_tests, "ROOT", root):
        with contextlib.redirect_stdout(output), contextlib.redirect_stderr(errors):
          self.assertEqual(run_tests.main(["--no-build"]), 1)
      self.assertIn("Не найден исполняемый файл", errors.getvalue())
      self.assertNotIn("Запуск ", output.getvalue())
    self.assertEqual(len(self.processes), 0)

  def test_full_run_uses_live_servers_and_keeps_parent_environment(self):
    program = f"""
import os, socket, sys
from urllib.parse import urlsplit
assert len(sys.argv) == 1
assert Path(os.environ['VOT_TEST_RUN_DIR']) == report_path.parent
report_path.with_suffix('.signal').touch()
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
print('Локальные соединения проверены')
write_report([({NETWORK!r}, 'passed'), ({SYMLINK!r}, 'skipped')])
"""
    with patch.dict(os.environ, VOT_TEST_HTTP="old-http", VOT_TEST_SOCKS="old-socks", VOT_TEST_RUN_DIR="old-directory"):
      self.assertEqual(self.execute(program, registered=(NETWORK, SYMLINK)), 0)
      self.assertEqual(os.environ["VOT_TEST_HTTP"], "old-http")
      self.assertEqual(os.environ["VOT_TEST_SOCKS"], "old-socks")
      self.assertEqual(os.environ["VOT_TEST_RUN_DIR"], "old-directory")
    self.assertEqual(len(self.processes), 3)
    self.assertFalse(Path(self.processes[-1].args[-1]).parent.exists())
    output = self.read_output()
    self.assertIn("Локальные соединения проверены", output)
    self.assertNotIn("socks5://", output)

  def test_filtered_run_does_not_start_servers_unless_the_network_test_matches(self):
    program = """
import os, sys
assert sys.argv[1:] == ['--filter', 'another']
assert 'VOT_TEST_HTTP' not in os.environ and 'VOT_TEST_SOCKS' not in os.environ
write_report([('another', 'passed')])
"""
    with patch.dict(os.environ, VOT_TEST_HTTP="old-http", VOT_TEST_SOCKS="old-socks"):
      self.assertEqual(self.execute(program, "another", registered=(NETWORK, "another")), 0)
    self.assertEqual(len(self.processes), 2)

  def test_empty_selection_fails(self):
    for selection in ("unknown", "--list-tests"):
      with self.subTest(selection=selection), self.assertRaisesRegex(run_tests.RunError, "не найдено"):
        self.execute("raise AssertionError('Запущена пустая выборка')", selection)
    self.assertEqual(len(self.processes), 2)

  def test_empty_registry_fails(self):
    with self.assertRaisesRegex(run_tests.RunError, "не зарегистрировал"):
      self.execute("raise AssertionError('Запущена пустая выборка')", registered=())
    self.assertEqual(len(self.processes), 1)

  def test_full_run_requires_registered_network_test_before_running_tests(self):
    program = "raise AssertionError('Запущена неполная выборка')"
    with self.assertRaisesRegex(run_tests.RunError, f"отсутствует обязательный сетевой тест {NETWORK}"):
      self.execute(program, registered=("another",))
    self.assertEqual(len(self.processes), 1)

  def test_full_run_checks_test_names_even_when_the_count_matches(self):
    program = f"write_report([({NETWORK!r}, 'passed'), ('first', 'passed'), ('unexpected', 'passed')])"
    with self.assertRaisesRegex(run_tests.RunError, "missing_result.*unexpected"):
      self.execute(program, registered=(NETWORK, "first", "missing_result"))

  def test_summary_counters_must_match_verdicts(self):
    program = "write_report([('first', 'passed')], {'passed': 0, 'failed': 0, 'skipped': 1})"
    with self.assertRaisesRegex(run_tests.RunError, "Счётчики"):
      self.execute(program, "first", registered=("first",))

  def test_duplicate_verdict_fails(self):
    program = "write_report([('first', 'passed'), ('first', 'passed')])"
    with self.assertRaisesRegex(run_tests.RunError, "Повторный результат.*first"):
      self.execute(program, "first", registered=("first",))

  def test_all_skipped_selection_fails_even_for_an_optional_test(self):
    program = f"write_report([({SYMLINK!r}, 'skipped')])"
    with self.assertRaisesRegex(run_tests.RunError, "Не выполнено ни одного"):
      self.execute(program, "link_to_the_sources", registered=(SYMLINK,))

  def test_run_requires_registered_symlink_test_before_running_tests(self):
    program = f"write_report([({NETWORK!r}, 'passed')])"
    with self.assertRaisesRegex(run_tests.RunError, f"отсутствует обязательный тест символьной ссылки {SYMLINK}"):
      self.execute(program, require_symlink_test=True)
    self.assertEqual(len(self.processes), 1)

  def test_run_rejects_skipped_symlink_when_required(self):
    program = f"write_report([({NETWORK!r}, 'passed'), ({SYMLINK!r}, 'skipped')])"
    with self.assertRaisesRegex(run_tests.RunError, f"Пропущены обязательные тесты: {SYMLINK}"):
      self.execute(program, registered=(NETWORK, SYMLINK), require_symlink_test=True)

  def test_network_skip_fails_even_with_other_passes(self):
    program = f"write_report([('another', 'passed'), ({NETWORK!r}, 'skipped')])"
    with self.assertRaisesRegex(run_tests.RunError, NETWORK):
      self.execute(program, registered=(NETWORK, "another"))

  def test_missing_network_verdict_fails(self):
    with self.assertRaisesRegex(run_tests.RunError, NETWORK):
      self.execute("write_report([('another', 'passed')])")

  def test_missing_report_fails(self):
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
print('FAIL another')
write_report([({NETWORK!r}, 'passed'), ('another', 'failed')])
raise SystemExit(1)
"""
    errors = io.StringIO()
    with patch.object(run_tests, "FIXTURE", [sys.executable, "-I", "-c", fixture]):
      with contextlib.redirect_stderr(errors):
        self.assertEqual(self.execute(program, registered=(NETWORK, "another")), 1)
    self.assertIn("FAIL another", self.read_output())
    self.assertEqual(errors.getvalue(), "")

  def test_failed_launch_stops_fixture(self):
    popen = subprocess.Popen

    def fail_test_launch(command, *args, **kwargs):
      if "--report" in command:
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
    popen = subprocess.Popen

    def interrupt_test_wait(command, *args, **kwargs):
      process = popen(command, *args, **kwargs)
      if "--report" in command:
        wait = process.wait

        def interrupt():
          process.wait = wait
          raise KeyboardInterrupt

        process.wait = interrupt
      return process

    with patch.object(subprocess, "Popen", side_effect=interrupt_test_wait):
      with self.assertRaises(KeyboardInterrupt):
        self.execute("import time; time.sleep(60)")
    self.assertEqual(len(self.processes), 3)


if __name__ == "__main__":
  unittest.main()
