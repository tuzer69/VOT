"""Быстрые проверки VOT. Читаем только пути и содержимое из индекса Git."""

import posixpath
import re
import subprocess
import sys
from bisect import bisect_left, bisect_right
from pathlib import PurePosixPath


STATE_FILES = {"settings.json", "history.json", "update.json", "yandex-retry.json"}
LANG = PurePosixPath("src/desktop/lang")
JOBS = ("src", "jobs")
JOBS_FORBIDDEN_MODULES = {"accounts", "provider", "network", "desktop", "cli"}
CPP_SUFFIXES = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".inc", ".inl", ".ipp"}
CPP_BLOCK_COMMENT = r"/\*(?:[^*]|\*(?!/))*\*/"
CPP_SPACE = rf"(?:[ \t\f\v]|{CPP_BLOCK_COMMENT})*"
# Идём по исходнику слева направо, чтобы комментарии и литералы скрывали похожие на директивы строки.
CPP_TOKENS = re.compile(
  rf"^{CPP_SPACE}(?P<directive>#|%:){CPP_SPACE}include{CPP_SPACE}"
  r'(?:"(?P<quoted>[^"\n]+)"|<(?P<angled>[^>\n]+)>)'
  rf"|//[^\n]*|{CPP_BLOCK_COMMENT}|/\*[\s\S]*\Z"
  r'|(?<!\w)(?:u8|u|U|L)?R"(?P<raw_delimiter>[^()\s\\]{0,16})\('
  # Апострофы в числах служат разделителями разрядов.
  r"|(?:[0-9]|\.[0-9])(?:[\w.]|'(?=\w))*"
  r"""|"(?:\\[^\n]|[^"\\\n])*"|'(?:\\[^\n]|[^'\\\n])+'""",
  re.MULTILINE,
)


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


def cpp_includes(text):
  # Продолжения строк убираются до разбора. Позиции нужны для исходных номеров строк.
  splices = [match.start() for match in re.finditer(r"\\\n", text)]
  logical_splices = [offset - 2 * index for index, offset in enumerate(splices)]
  logical = text.replace("\\\n", "")
  line, previous = 1, 0
  match = CPP_TOKENS.search(logical)
  while match is not None:
    end = match.end()
    delimiter = match["raw_delimiter"]
    if delimiter is not None:
      # В сыром литерале обратная косая черта с переводом строки сохраняется.
      closing = f'){delimiter}"'
      start = end + 2 * bisect_right(logical_splices, end)
      close = text.find(closing, start)
      if close < 0:
        return
      close += len(closing)
      end = close - 2 * bisect_left(splices, close)
    elif match["directive"]:
      start = match.start("directive")
      original = start + 2 * bisect_right(logical_splices, start)
      line += text.count("\n", previous, original)
      previous = original
      yield line, match["quoted"] or match["angled"]
    match = CPP_TOKENS.search(logical, end)


def check_jobs(path, text):
  for line, header in cpp_includes(text):
    include = header.replace("\\", "/").casefold()
    # Поддерживаем пути от каталога файла, корня репозитория и src.
    for root in (path.parent.as_posix(), ".", "src"):
      parts = posixpath.normpath(posixpath.join(root, include)).split("/", 2)
      if len(parts) == 3 and parts[0] == "src" and parts[1] in JOBS_FORBIDDEN_MODULES:
        yield (f"A9 {path}:{line}: src/jobs не может подключать src/{parts[1]} через #include ({header}). "
               "Используйте контракт партии (AccountGateway, DubProvider или BatchObserver), "
               "а реализацию подключите в вызывающем коде.")
        break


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
  text = text.replace("\r\n", "\n")
  lines = text.split("\n")
  if path.suffix.lower() != ".md":
    for number, line in enumerate(lines, 1):
      if line.endswith((" ", "\t")):
        yield f"A26 {path}:{number}: лишние пробелы или табуляция в конце строки. Удалите их."
  if catalog:
    yield from check_catalog(path, lines)
  if path.parts[:2] == JOBS and path.suffix.lower() in CPP_SUFFIXES:
    yield from check_jobs(path, text)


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
