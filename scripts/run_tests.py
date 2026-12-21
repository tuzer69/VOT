#!/usr/bin/env python3
"""Инкрементальная сборка и запуск vot-tests с локальными HTTP и SOCKS5."""

import argparse
from collections import Counter
from contextlib import contextmanager
from itertools import islice
import json
import os
from pathlib import Path
import queue
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading


ROOT = Path(__file__).resolve().parents[1]
FIXTURE = [sys.executable, "-I", "-X", "utf8", "-u", str(ROOT / "tests" / "net_fixture.py")]
NETWORK_TEST = "network_transport_reaches_servers_directly_and_through_socks5"
SYMLINK_TEST = "output_reached_through_a_link_to_the_sources_is_rejected"
RUN_DIRECTORY = "VOT_TEST_RUN_DIR"
STATUSES = {"passed", "failed", "skipped"}
ADDRESSES = {
  "VOT_TEST_HTTP": r"http://127\.0\.0\.1:(\d{1,5})",
  "VOT_TEST_SOCKS": r"socks5://[^/@:\s]+:[^/@\s]+@127\.0\.0\.1:(\d{1,5})",
}


class RunError(Exception):
  pass


@contextmanager
def child(command, env, *, stdout=None, stderr=None):
  with subprocess.Popen(command, env=env, stdin=subprocess.DEVNULL, stdout=stdout, stderr=stderr) as process:
    try:
      yield process
    finally:
      if process.poll() is None:
        process.terminate()
        try:
          process.wait(timeout=2)
        except subprocess.TimeoutExpired:
          process.kill()
          process.wait()


def read_addresses(process, timeout):
  # В Windows select не работает с каналами процесса. Один таймаут на обе строки.
  ready = queue.Queue()

  def read():
    ready.put(list(islice(process.stdout, len(ADDRESSES))))

  threading.Thread(target=read, daemon=True).start()
  try:
    lines = ready.get(timeout=timeout)
  except queue.Empty:
    raise RunError(f"Истекло время ожидания локальных серверов ({timeout:g} с)") from None

  if len(lines) != len(ADDRESSES) or process.poll() is not None:
    raise RunError("net_fixture.py завершился до готовности обоих серверов")
  addresses = {}
  for line in lines:
    key, _, value = line.decode("ascii", "replace").strip().partition("=")
    match = re.fullmatch(ADDRESSES[key], value) if key in ADDRESSES else None
    if not match or key in addresses or not 1 <= int(match[1]) <= 65535:
      raise RunError("net_fixture.py вернул неверные адреса локальных серверов")
    addresses[key] = value
  return addresses


def read_report(path):
  try:
    report = json.loads(path.read_text(encoding="utf-8"))
    counts, results = report["counts"], report["results"]
  except FileNotFoundError:
    raise RunError("Нет итогового отчёта vot-tests") from None
  except (OSError, ValueError, TypeError, KeyError) as error:
    raise RunError("Не удалось прочитать отчёт vot-tests") from error
  if (not isinstance(counts, dict) or counts.keys() != STATUSES
      or any(type(value) is not int or value < 0 for value in counts.values())):
    raise RunError("Неверные итоговые счётчики в отчёте vot-tests")
  if not isinstance(results, list):
    raise RunError("Неверный список результатов vot-tests")
  verdicts = {}
  for result in results:
    if not isinstance(result, dict):
      raise RunError("Неверный результат в отчёте vot-tests")
    name, status = result.get("name"), result.get("status")
    if not isinstance(name, str) or not isinstance(status, str) or status not in STATUSES:
      raise RunError("Неверное имя или статус в отчёте vot-tests")
    if name in verdicts:
      raise RunError(f"Повторный результат vot-tests: {name}")
    verdicts[name] = status
  return counts, verdicts


def run_binary(command, env):
  with tempfile.TemporaryDirectory(prefix="vot-tests-") as directory:
    report_path = Path(directory) / "results.json"
    test_env = {**env, RUN_DIRECTORY: directory}
    with child([*command, "--report", str(report_path)], test_env) as process:
      code = process.wait()
    try:
      counts, verdicts = read_report(report_path)
    except RunError:
      if not code:
        raise
      return code, None, {}
    return code, counts, verdicts


def run_with_network(command, env, timeout):
  # Клиент намеренно обрывает /slow. Показываем журнал серверов, если сетевой тест не прошёл.
  with tempfile.TemporaryFile(mode="w+t", encoding="utf-8", errors="replace") as log:
    verdicts = {}
    try:
      with child(FIXTURE, env, stdout=subprocess.PIPE, stderr=log) as process:
        addresses = read_addresses(process, timeout)
        code, counts, verdicts = run_binary(command, {**env, **addresses})
      return code, counts, verdicts
    finally:
      if verdicts.get(NETWORK_TEST) != "passed":
        log.seek(0)
        sys.stderr.write(log.read())


def registered_tests(command, env, selection):
  listing = subprocess.run([*command, "--list-tests", *selection], env=env, stdin=subprocess.DEVNULL,
                           stdout=subprocess.PIPE, encoding="utf-8", errors="replace")
  if listing.returncode:
    raise RunError(f"Не удалось получить список тестов vot-tests (код {listing.returncode})")
  names = listing.stdout.splitlines()
  if not names:
    if selection:
      raise RunError("В выборке не найдено ни одного теста")
    raise RunError("vot-tests не зарегистрировал ни одного теста")
  if len(set(names)) != len(names) or any(not re.fullmatch(r"\w+", name) for name in names):
    raise RunError("vot-tests вернул неверный список зарегистрированных тестов")
  return set(names)


def validate_results(expected, counts, verdicts, *, require_symlink_test):
  missing = expected - verdicts.keys()
  unexpected = verdicts.keys() - expected
  if missing or unexpected:
    details = []
    if missing:
      details.append("нет результатов: " + ", ".join(sorted(missing)))
    if unexpected:
      details.append("лишние результаты: " + ", ".join(sorted(unexpected)))
    raise RunError("Результаты vot-tests расходятся со списком тестов. " + ". ".join(details))
  totals = Counter(verdicts.values())
  if counts != {status: totals[status] for status in STATUSES}:
    raise RunError("Счётчики отчёта vot-tests расходятся с результатами отдельных тестов")
  if totals["failed"]:
    return 1
  # Допустимы только пропуски из-за особенностей платформы.
  optional = set() if require_symlink_test else {SYMLINK_TEST}
  if os.name != "nt":
    optional.add("missing_ffmpeg_is_named_before_any_file_is_touched")
  skipped_required = {name for name, result in verdicts.items() if result == "skipped"} - optional
  if skipped_required:
    raise RunError("Пропущены обязательные тесты: " + ", ".join(sorted(skipped_required)))
  if not totals["passed"]:
    raise RunError("Не выполнено ни одного теста")
  return 0


def run(command, name_filter, timeout, *, require_symlink_test=False):
  run_variables = {*ADDRESSES, RUN_DIRECTORY}
  env = {key: value for key, value in os.environ.items() if key not in run_variables}
  selection = ["--filter", name_filter] if name_filter else []
  expected = registered_tests(command, env, selection)
  if not selection and NETWORK_TEST not in expected:
    raise RunError(f"В реестре vot-tests отсутствует обязательный сетевой тест {NETWORK_TEST}")
  if require_symlink_test and SYMLINK_TEST not in expected:
    raise RunError(f"В реестре vot-tests отсутствует обязательный тест символьной ссылки {SYMLINK_TEST}")
  command = [*command, *selection]
  if NETWORK_TEST in expected:
    code, counts, verdicts = run_with_network(command, env, timeout)
  else:
    code, counts, verdicts = run_binary(command, env)
  if code:
    return code
  return validate_results(expected, counts, verdicts, require_symlink_test=require_symlink_test)


def build_tests(build_dir, config):
  print(f"Сборка vot-tests в {build_dir} ({config})", flush=True)
  subprocess.run(["cmake", "-S", str(ROOT), "-B", str(build_dir), "-DBUILD_TESTING=ON"], check=True)
  subprocess.run(["cmake", "--build", str(build_dir), "--config", config, "--target", "vot-tests"], check=True)


def test_executable(build_dir, config):
  locations = build_dir / "CMakeFiles" / "vot-test-runner"
  location = locations / f"vot-tests-{config}.path"
  if not location.is_file():
    location = locations / "vot-tests.path"
  try:
    exe = Path(location.read_text(encoding="utf-8").rstrip("\n"))
  except FileNotFoundError:
    raise RunError(f"CMake не указал путь к vot-tests в {build_dir} ({config}). Настройте и соберите тесты.") from None
  except UnicodeError as error:
    raise RunError(f"Не удалось прочитать путь к vot-tests в {location}") from error
  if not exe.is_absolute() or not exe.is_file():
    raise RunError(f"Не найден исполняемый файл vot-tests из выбранной сборки: {exe}")
  return exe


def default_tools_directory():
  if os.name != "nt" or os.environ.get("VOT_BIN"):
    return None
  local = ROOT / "bin"
  if local.is_dir():
    return local
  ffmpeg, ffprobe = shutil.which("ffmpeg.exe"), shutil.which("ffprobe.exe")
  if ffmpeg and ffprobe and Path(ffmpeg).parent == Path(ffprobe).parent:
    return Path(ffmpeg).parent
  return None


def main(argv=None):
  parser = argparse.ArgumentParser(description=__doc__)
  parser.add_argument("filter", nargs="?", default="", help="подстрока имени теста")
  parser.add_argument("--build-dir", type=Path, default=ROOT / "build", help="каталог сборки CMake (build)")
  parser.add_argument("--config", default="Release", help="конфигурация многоконфигурационной сборки (Release)")
  parser.add_argument("--no-build", action="store_true", help="запустить vot-tests из готовой сборки")
  parser.add_argument("--bin", type=Path, help="каталог с ffmpeg и ffprobe")
  parser.add_argument("--startup-timeout", type=float, default=10, help="ожидание серверов в секундах (10)")
  parser.add_argument("--require-symlink-test", action="store_true", help="требовать прохождения теста символьной ссылки")
  args = parser.parse_args(argv)
  if not 0 < args.startup_timeout <= threading.TIMEOUT_MAX:
    parser.error(f"--startup-timeout должен быть больше 0 и не больше {threading.TIMEOUT_MAX} с")

  try:
    build_dir = args.build_dir.resolve()
    if not args.no_build:
      build_tests(build_dir, args.config)
    exe = test_executable(build_dir, args.config)
    tools = args.bin or default_tools_directory()
    command = [str(exe)]
    if tools is not None:
      command.extend(["--bin", str(tools.resolve())])
    print(f"Запуск {exe}", flush=True)
    return run(command, args.filter, args.startup_timeout, require_symlink_test=args.require_symlink_test)
  except subprocess.CalledProcessError as error:
    print(f"{Path(error.cmd[0]).name} завершился с кодом {error.returncode}", file=sys.stderr)
    return error.returncode
  except (RunError, OSError) as error:
    print(f"Ошибка запуска тестов: {error}", file=sys.stderr)
    return 1
  except KeyboardInterrupt:
    print("Запуск прерван", file=sys.stderr)
    return 130


if __name__ == "__main__":
  sys.stdout.reconfigure(encoding="utf-8")
  sys.stderr.reconfigure(encoding="utf-8")
  signal.signal(signal.SIGTERM, signal.default_int_handler)
  if hasattr(signal, "SIGBREAK"):
    signal.signal(signal.SIGBREAK, signal.default_int_handler)
  sys.exit(main())
