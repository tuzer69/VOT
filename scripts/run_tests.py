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
ADDRESSES = {
  "VOT_TEST_HTTP": r"http://127\.0\.0\.1:(\d{1,5})",
  "VOT_TEST_SOCKS": r"socks5://[^/@:\s]+:[^/@\s]+@127\.0\.0\.1:(\d{1,5})",
}


class RunError(Exception):
  pass


@contextmanager
def child(command, env, stderr=None):
  with subprocess.Popen(command, env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=stderr) as process:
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


def read_results(stream):
  counts = None
  verdicts = {}
  for raw in stream:
    # vot-tests стирает строку «... имя» возвратом каретки перед вердиктом.
    line = raw.decode("utf-8", "replace").rstrip("\r\n").rsplit("\r", 1)[-1]
    print(line, flush=True)
    summary = re.fullmatch(r"(\d+) passed, (\d+) failed, (\d+) skipped, \d+ с", line)
    if summary:
      if counts is not None:
        raise RunError("Повторная итоговая строка vot-tests")
      counts = tuple(map(int, summary.groups()))
    result = re.fullmatch(r"(ok|skip|FAIL) +(\w+) +\(\d+\.\d+ с\)", line)
    if result:
      verdict, name = result.groups()
      if counts is not None or name in verdicts:
        raise RunError(f"Повторный результат или результат после итоговой строки vot-tests: {name}")
      verdicts[name] = verdict
  return counts, verdicts


def run_binary(command, env):
  with child(command, env) as process:
    counts, verdicts = read_results(process.stdout)
    return process.wait(), counts, verdicts


def registered_tests(command, env):
  listing = subprocess.run([*command, "--list-tests"], env=env, stdin=subprocess.DEVNULL,
                           stdout=subprocess.PIPE, encoding="utf-8", errors="replace")
  if listing.returncode:
    raise RunError(f"Не удалось получить список тестов vot-tests (код {listing.returncode})")
  names = listing.stdout.splitlines()
  if not names:
    raise RunError("vot-tests не зарегистрировал ни одного теста")
  if len(set(names)) != len(names) or any(not re.fullmatch(r"\w+", name) for name in names):
    raise RunError("vot-tests вернул неверный список зарегистрированных тестов")
  return set(names)


def validate_results(expected, counts, verdicts):
  if counts is None:
    raise RunError("Нет итоговой строки vot-tests")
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
  if counts != (totals["ok"], totals["FAIL"], totals["skip"]):
    raise RunError("Счётчики итоговой строки vot-tests расходятся с результатами отдельных тестов")
  if totals["FAIL"]:
    return 1
  # Допустимы только пропуски из-за особенностей платформы.
  optional = {"output_reached_through_a_link_to_the_sources_is_rejected"}
  if os.name != "nt":
    optional.add("missing_ffmpeg_is_named_before_any_file_is_touched")
  skipped_required = {name for name, result in verdicts.items() if result == "skip"} - optional
  if skipped_required:
    raise RunError("Пропущены обязательные тесты: " + ", ".join(sorted(skipped_required)))
  if not totals["ok"]:
    raise RunError("Не выполнено ни одного теста")
  return 0


def run(command, name_filter, timeout):
  env = {key: value for key, value in os.environ.items() if key not in ADDRESSES}
  expected = registered_tests(command, env)
  if name_filter:
    # В tests/tests.cpp фильтр — подстрока имени с учётом регистра.
    expected = {name for name in expected if name_filter in name}
    if not expected:
      raise RunError("В выборке не найдено ни одного теста")
    command = [*command, name_filter]
  elif NETWORK_TEST not in expected:
    raise RunError(f"В реестре vot-tests отсутствует обязательный сетевой тест {NETWORK_TEST}")
  if NETWORK_TEST in expected:
    # Клиент намеренно обрывает /slow. Сохраняем stderr до вердикта
    # сетевого теста, чтобы его штатная отмена не мешала разбору других сбоев.
    with tempfile.TemporaryFile(mode="w+t", encoding="utf-8", errors="replace") as log:
      verdicts = {}
      try:
        with child(FIXTURE, env, stderr=log) as process:
          addresses = read_addresses(process, timeout)
          code, counts, verdicts = run_binary(command, {**env, **addresses})
      finally:
        if verdicts.get(NETWORK_TEST) != "ok":
          log.seek(0)
          sys.stderr.write(log.read())
  else:
    code, counts, verdicts = run_binary(command, env)
  return code if code else validate_results(expected, counts, verdicts)


def build_test_executable(build_dir, config):
  print(f"Сборка vot-tests в {build_dir} ({config})", flush=True)
  subprocess.run(["cmake", "-S", str(ROOT), "-B", str(build_dir), "-DBUILD_TESTING=ON"], check=True)
  subprocess.run(["cmake", "--build", str(build_dir), "--config", config, "--target", "vot-tests"], check=True)
  # CTest знает точный путь к цели для текущего генератора и выбранной конфигурации.
  discovery = subprocess.run(
    ["ctest", "--test-dir", str(build_dir), "-C", config, "--show-only=json-v1", "-R", "^vot-tests$"],
    check=True, stdout=subprocess.PIPE, encoding="utf-8")
  try:
    [test] = json.loads(discovery.stdout)["tests"]
    exe = Path(test["command"][0])
  except (ValueError, KeyError, TypeError, IndexError):
    raise RunError(f"CTest не вернул путь к цели vot-tests для конфигурации {config}") from None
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
  parser.add_argument("--bin", type=Path, help="каталог с ffmpeg и ffprobe")
  parser.add_argument("--startup-timeout", type=float, default=10, help="ожидание серверов в секундах (10)")
  args = parser.parse_args(argv)
  if not 0 < args.startup_timeout <= threading.TIMEOUT_MAX:
    parser.error(f"--startup-timeout должен быть больше 0 и не больше {threading.TIMEOUT_MAX} с")

  try:
    exe = build_test_executable(args.build_dir.resolve(), args.config)
    tools = args.bin or default_tools_directory()
    command = [str(exe)]
    if tools is not None:
      command.extend(["--bin", str(tools.resolve())])
    print(f"Запуск {exe}", flush=True)
    return run(command, args.filter, args.startup_timeout)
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
