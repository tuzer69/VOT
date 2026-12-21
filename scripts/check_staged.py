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
HEADER_SUFFIXES = {".h", ".hh", ".hpp", ".hxx", ".inc", ".inl", ".ipp", ".tpp", ".tcc"}
CPP_SUFFIXES = HEADER_SUFFIXES | {".c", ".cc", ".cpp", ".cxx", ".ixx", ".cppm"}
SCRIPT_SUFFIXES = {".py", ".sh", ".bash", ".ps1", ".psm1", ".cmd", ".bat", ".cmake"}
SOURCE_SUFFIXES = CPP_SUFFIXES | SCRIPT_SUFFIXES | {".rc"}
MAX_TOKENS = 5000
BYTES_PER_TOKEN = 4
MAX_BYTES = MAX_TOKENS * BYTES_PER_TOKEN
NUMBERED_PART = re.compile(r"((?:.*[._-])?part)[._-]?\d+", re.IGNORECASE)

CPP_BLOCK_COMMENT = r"/\*(?:[^*]|\*(?!/))*\*/"
CPP_SPACE = rf"(?:[ \t\f\v]|{CPP_BLOCK_COMMENT})*"
# Апострофы в числах служат разделителями разрядов.
CPP_LITERAL = (
  r"(?:[0-9]|\.[0-9])(?:[\w.]|'(?=\w))*"
  r"""|"(?:\\[^\n]|[^"\\\n])*"|'(?:\\[^\n]|[^'\\\n])+'"""
)
# Идём по исходнику слева направо, чтобы комментарии и литералы скрывали похожие на директивы строки.
CPP_TOKENS = re.compile(
  rf"^{CPP_SPACE}(?P<directive>#|%:){CPP_SPACE}include{CPP_SPACE}"
  r'(?:"(?P<quoted>[^"\n]+)"|<(?P<angled>[^>\n]+)>)'
  rf"|//[^\n]*|{CPP_BLOCK_COMMENT}|/\*[\s\S]*\Z"
  r'|(?<!\w)(?:u8|u|U|L)?R"(?P<raw_delimiter>[^()\s\\]{0,16})\('
  rf"|{CPP_LITERAL}",
  re.MULTILINE,
)


def git(*args, data=None):
  return subprocess.run(["git", *args], input=data, stdout=subprocess.PIPE, check=True).stdout


def staged_files():
  # Без поиска переименований Git отдаёт новый путь как добавление, удалённый нам не нужен.
  raw = git("diff", "--cached", "--raw", "--no-abbrev", "--no-renames", "--diff-filter=AMT", "-z")
  fields = iter(raw.split(b"\0")[:-1])
  for header, name in zip(fields, fields):
    old_mode, mode, old_oid, oid, _ = header.split()
    previous = old_oid if old_mode.startswith(b":100") and old_oid != oid else None
    yield name, mode, oid, previous


def forbidden(path):
  parts = path.as_posix().casefold().split("/")
  return ("state" in parts[:-1] or parts[-1] in STATE_FILES
          or parts[-1].endswith((".account", ".dpapi", ".secret")))


def is_source(path):
  parts = path.parts
  if parts[0] in {"third_party", "licenses", "vendor", "bin", "out", "dist"}:
    return False
  if len(parts) > 1 and parts[0].startswith(("build", "cmake-build-")):
    return False
  if LANG in path.parents:
    return False
  if parts[0] == "tests" and len(parts) > 2 and parts[1] in {"fixtures", "data", "testdata", "test_data"}:
    return False
  if {"CMakeFiles", "_deps", "generated"}.intersection(parts[:-1]):
    return False
  if path.stem.lower().endswith((".generated", ".gen")):
    return False
  hook = parts[0] == ".githooks" and not path.suffix
  return hook or path.name == "CMakeLists.txt" or path.suffix.lower() in SOURCE_SUFFIXES


def read_blob(batch, path, oid):
  batch.stdin.write(oid + b"\n")
  batch.stdin.flush()
  header = batch.stdout.readline().split()
  if len(header) != 3 or header[:2] != [oid, b"blob"]:
    raise ValueError(f"{path}: не удалось прочитать объект Git. Проверьте индекс.")
  data = batch.stdout.read(int(header[2]))
  if batch.stdout.read(1) != b"\n":
    raise ValueError(f"{path}: неполный ответ Git. Проверьте индекс.")
  return data


def staged_blobs(files):
  if not files:
    return
  # Git возвращает по тройке (путь, атрибут, значение) на каждый запрошенный атрибут.
  paths = b"".join(name + b"\0" for name in files)
  attrs = git("check-attr", "--cached", "--stdin", "-z", "text", "linguist-generated", data=paths)
  fields = iter(attrs.split(b"\0")[:-1])
  attributes = {(name, key): value for name, key, value in zip(fields, fields, fields)}
  # Один процесс на все файлы. Имена с пробелами и переводами строк не попадают в протокол.
  with subprocess.Popen(["git", "cat-file", "--batch"], stdin=subprocess.PIPE, stdout=subprocess.PIPE) as batch:
    for name, (path, oid, previous) in files.items():
      attr = attributes[name, b"text"]
      generated = attributes[name, b"linguist-generated"]
      if attr == b"unset" and path.parent != LANG:
        continue
      data = read_blob(batch, path, oid)
      source = generated not in (b"set", b"true") and is_source(path) and b"\0" not in data[:8000]
      # HEAD нужен только для сравнения при возможном уплотнении. Размер берём из индекса.
      old = read_blob(batch, path, previous) if source and previous and len(data) <= MAX_BYTES else None
      yield path, data, attr, source, old
    batch.stdin.close()
    if batch.wait():
      raise ValueError("git cat-file завершился с ошибкой. Проверьте индекс.")


def split_hint(path):
  if path.parts[0] == "tests":
    return ("Разделите тесты по проверяемому поведению, общую подготовку вынесите в помощники. "
            "Новые файлы C++ добавьте в цель vot-tests в CMakeLists.txt.")
  if path.suffix.lower() in HEADER_SUFFIXES:
    return "Оставьте публичные объявления и необходимые шаблоны. Реализацию вынесите в .cpp своего модуля."
  if path.name == "CMakeLists.txt" or path.suffix.lower() == ".cmake":
    return "Вынесите настройку отдельных целей или зависимостей в подключаемые модули CMake."
  if path.suffix.lower() in SCRIPT_SUFFIXES or path.parts[0] == ".githooks":
    return "Сохраните сценарий запуска коротким. Выделите самостоятельные проверки или работу с Git в модули."
  if path.parts[:2] in {("src", "desktop"), ("src", "cli")}:
    return "Отделите отображение и ввод от команд задания. Логику задания оставьте в src/jobs."
  if path.parts[:2] == JOBS:
    return "Отделите управление заданием от настроек и журнала. Сервисы подключайте через контракты src/jobs."
  if path.parts[:2] == ("src", "accounts"):
    return "Разделите вход, продление доступа и хранение аккаунтов. Сохраните интерфейс Accounts."
  if path.parts[:2] == ("src", "provider"):
    return "Разделите протокол сервиса, загрузку движка и получение озвучки. Сохраните C ABI движка."
  if path.parts[:2] == ("src", "core") and path.name.startswith("platform_"):
    return "Разделите системные операции по назначению, сохранив единый интерфейс src/core/platform.hpp."
  return "Выделите самостоятельную операцию в своём модуле. Подключите новые .cpp к соответствующей цели CMake."


def size_issue(path, size, reason):
  tokens = f"{size / BYTES_PER_TOKEN:.2f}".rstrip("0").rstrip(".").replace(".", ",")
  return (f"{path}: {reason} — {size} байт (оценка {tokens} токенов), лимит {MAX_TOKENS} токенов "
          f"({MAX_BYTES} байт).\n  {split_hint(path)}\n"
          "  Сохраните читаемость. Не уплотняйте код и не делите его на произвольные части.\n"
          "  Добавьте исправления через git add (для части изменений — git add -p) и повторите git hook run pre-commit.")


def check_size(path, data, old, parts):
  size = len(data)
  if size > MAX_BYTES:
    yield size_issue(path, size, "файл в индексе превышает лимит")
  elif old and len(old) > MAX_BYTES and old.translate(None, b" \t\r\n\v\f") == data.translate(None, b" \t\r\n\v\f"):
    yield size_issue(path, size, "в большом файле изменены только пробельные символы, размер в индексе")
  match = NUMBERED_PART.fullmatch(path.stem)
  if match:
    key = (path.parent, match[1].lower(), path.suffix.lower())
    parts.setdefault(key, []).append((path, size))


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


def cpp_matches(text, tokens, group, *, directive_group=None):
  # Продолжения строк убираются до разбора. Позиции нужны для исходных номеров строк.
  splices = [match.start() for match in re.finditer(r"\\\n", text)]
  logical_splices = [offset - 2 * index for index, offset in enumerate(splices)]
  logical = text.replace("\\\n", "")
  end = 0
  in_directive = False
  match = tokens.search(logical)
  while match is not None:
    # Перевод строки завершает директиву только вне комментариев и литералов.
    if in_directive and "\n" in logical[end:match.start()]:
      in_directive = False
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
    elif directive_group is not None and match[directive_group]:
      in_directive = True
    elif not in_directive and match[group]:
      start = match.start(group)
      original = start + 2 * bisect_right(logical_splices, start)
      yield match, original
    match = tokens.search(logical, end)


def cpp_includes(text):
  line, previous = 1, 0
  for match, offset in cpp_matches(text, CPP_TOKENS, "directive"):
    line += text.count("\n", previous, offset)
    previous = offset
    yield line, match["quoted"] or match["angled"]


def check_jobs(path, text):
  for line, header in cpp_includes(text):
    include = header.replace("\\", "/").casefold()
    # Поддерживаем пути от каталога файла, корня репозитория и src.
    for root in (path.parent.as_posix(), ".", "src"):
      parts = posixpath.normpath(posixpath.join(root, include)).split("/", 2)
      if len(parts) == 3 and parts[0] == "src" and parts[1] in JOBS_FORBIDDEN_MODULES:
        yield (f"A9 {path}:{line}: src/jobs не может подключать src/{parts[1]} через #include ({header}). "
               "Используйте контракты задания (AccountGateway, DubProvider или BatchObserver), "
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
  for name, mode, oid, previous in staged_files():
    path = PurePosixPath(name.decode("utf-8", "backslashreplace"))
    if forbidden(path):
      yield f"A16 {path}: файл состояния или учётных данных. Уберите его из индекса командой git rm --cached -- <путь>."
    elif mode.startswith(b"100") and path.parts[0] not in ("third_party", "licenses"):
      files[name] = path, oid, previous
  parts = {}
  for path, data, attr, source, old in staged_blobs(files):
    if source:
      yield from check_size(path, data, old, parts)
    yield from check_text(path, data, attr)
  for group in parts.values():
    total = sum(size for _, size in group)
    if len(group) > 1 and total > MAX_BYTES:
      names = ", ".join(str(path) for path, _ in group)
      yield size_issue(group[0][0], total, f"пронумерованные части ({names}) в сумме")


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
