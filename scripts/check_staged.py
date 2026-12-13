"""Быстрые проверки VOT. Читаем только пути и содержимое из индекса Git."""

import subprocess
import sys
from pathlib import PurePosixPath


STATE_FILES = {"settings.json", "history.json", "update.json", "yandex-retry.json"}
LANG = PurePosixPath("src/desktop/lang")


def git(*args, data=None):
  return subprocess.run(["git", *args], input=data, stdout=subprocess.PIPE, check=True).stdout


def staged_files():
  # Без поиска переименований Git отдаёт новый путь как добавление, удалённый нам не нужен.
  raw = git("diff", "--cached", "--raw", "--no-abbrev", "--no-renames", "--diff-filter=AMT", "-z")
  fields = iter(raw.split(b"\0")[:-1])
  for header, name in zip(fields, fields):
    _, mode, _, oid, _ = header.split()
    yield name, mode, oid


def forbidden(path):
  parts = path.as_posix().casefold().split("/")
  return ("state" in parts[:-1] or parts[-1] in STATE_FILES
          or parts[-1].endswith((".account", ".dpapi", ".secret")))


def staged_blobs(files):
  if not files:
    return
  # Учитываем бинарные файлы по версии .gitattributes в индексе.
  paths = b"".join(name + b"\0" for name in files)
  attrs = git("check-attr", "--cached", "--stdin", "-z", "text", data=paths)
  fields = iter(attrs.split(b"\0")[:-1])
  # Один процесс на все файлы. Имена с пробелами и переводами строк не попадают в протокол.
  with subprocess.Popen(["git", "cat-file", "--batch"], stdin=subprocess.PIPE, stdout=subprocess.PIPE) as batch:
    for name, _, attr in zip(fields, fields, fields):
      path, oid = files[name]
      if attr == b"unset" and path.parent != LANG:
        continue
      batch.stdin.write(oid + b"\n")
      batch.stdin.flush()
      header = batch.stdout.readline().split()
      if len(header) != 3 or header[:2] != [oid, b"blob"]:
        raise ValueError(f"{path}: не удалось прочитать объект индекса. Повторите git add.")
      data = batch.stdout.read(int(header[2]))
      if batch.stdout.read(1) != b"\n":
        raise ValueError(f"{path}: неполный ответ Git. Проверьте индекс.")
      yield path, data, attr
    batch.stdin.close()
    if batch.wait():
      raise ValueError("git cat-file завершился с ошибкой. Проверьте индекс.")


def check_catalog(path, lines):
  seen = {}
  for number, line in enumerate(lines, 1):
    if not line or line.startswith("#"):
      continue
    key, separator, value = line.partition("=")
    if not separator or not key or any(c.isspace() for c in key) or not value.strip():
      yield f"A23 {path}:{number}: неверная запись. Укажите ключ без пробелов и непустой перевод в виде ключ=текст."
    elif key in seen:
      yield f"A23 {path}:{number}: ключ «{key}» уже задан в строке {seen[key]}. Оставьте одну запись или смените ключ."
    else:
      seen[key] = number


def check_text(path, data, attr):
  catalog = path.parent == LANG and path.suffix == ".txt"
  if b"\0" in data[:8000]:
    if not catalog and attr in (b"auto", b"unspecified") and not data.startswith((b"\xff\xfe", b"\xfe\xff")):
      return
    yield f"A26 {path}: в тексте есть нулевые байты. Сохраните файл в UTF-8 без BOM."
    return
  try:
    text = data.decode("utf-8")
  except UnicodeDecodeError as error:
    line = data[:error.start].count(b"\n") + 1
    yield f"A26 {path}:{line}: неверная кодировка. Сохраните файл в UTF-8 без BOM."
    return
  if text.startswith("\ufeff"):
    yield f"A26 {path}: обнаружен BOM. Сохраните файл в UTF-8 без BOM."
    text = text[1:]
  if "\r" in text:
    yield f"A26 {path}: в индексе есть CR. Используйте LF и повторите git add."
  if text and not text.endswith("\n"):
    yield f"A26 {path}: нет перевода строки в конце файла. Добавьте завершающий LF."
  lines = text.replace("\r\n", "\n").split("\n")
  if path.suffix.lower() != ".md":
    for number, line in enumerate(lines, 1):
      if line.endswith((" ", "\t")):
        yield f"A26 {path}:{number}: лишние пробелы или табуляция в конце строки. Удалите их."
  if catalog:
    yield from check_catalog(path, lines)


def problems():
  files = {}
  for name, mode, oid in staged_files():
    path = PurePosixPath(name.decode("utf-8", "backslashreplace"))
    if forbidden(path):
      yield f"A16 {path}: файл состояния или учётных данных. Уберите его из индекса командой git rm --cached -- <путь>."
    elif mode.startswith(b"100") and path.parts[0] not in ("third_party", "licenses"):
      files[name] = path, oid
  for path, data, attr in staged_blobs(files):
    yield from check_text(path, data, attr)


def main():
  failed = False
  try:
    for error in problems():
      print(error, file=sys.stderr)
      failed = True
  except (OSError, ValueError, subprocess.CalledProcessError) as error:
    print(f"Не удалось проверить индекс Git. {error}", file=sys.stderr)
    return 1
  if failed:
    print("Коммит остановлен. Исправьте ошибки и заново добавьте нужные изменения в индекс.", file=sys.stderr)
  return int(failed)


if __name__ == "__main__":
  sys.exit(main())
