"""Проверки архитектуры для коммита, который собирает CI."""

import argparse
import os
import posixpath
import re
import subprocess
import sys
from difflib import SequenceMatcher
from pathlib import PurePosixPath

from check_staged import CPP_BLOCK_COMMENT, CPP_LITERAL, CPP_SPACE, CPP_SUFFIXES, CPP_TOKENS, JOBS
from check_staged import check_jobs, cpp_includes, cpp_matches, git


PLATFORM_SOURCES = {PurePosixPath("src/core/platform_win32.cpp"), PurePosixPath("src/core/platform_posix.cpp")}
PLATFORM_HEADERS = {
  "bcrypt.h", "commctrl.h", "dwmapi.h", "gdiplus.h", "objidl.h", "shellapi.h", "shobjidl.h",
  "uxtheme.h", "wincrypt.h", "windows.h", "winsock2.h", "ws2tcpip.h",
  "arpa/inet.h", "dlfcn.h", "fcntl.h", "netinet/in.h", "poll.h", "spawn.h",
  "sys/file.h", "sys/socket.h", "sys/stat.h", "sys/wait.h", "unistd.h",
}
IDENTIFIER = r"[^\W\d]\w*"
CONDITION_TOKENS = re.compile(
  rf"^{CPP_SPACE}(?P<condition_start>#|%:){CPP_SPACE}(?P<directive_kind>if|ifdef|ifndef|elif|elifdef|elifndef)\b"
  rf"""(?P<condition>(?:{CPP_BLOCK_COMMENT}|{CPP_LITERAL}|/(?![*/])|[^'"/\n])*)|"""
  + CPP_TOKENS.pattern, re.MULTILINE,
)
CONDITION_PARTS = re.compile(
  rf"\s+|{CPP_BLOCK_COMMENT}|defined\b{CPP_SPACE}"
  rf"(?:\({CPP_SPACE}(?P<macro>{IDENTIFIER}){CPP_SPACE}\)|(?P<bare_macro>{IDENTIFIER}))"
  rf"|(?P<token>{CPP_LITERAL}|{IDENTIFIER}|&&|\|\||==|!=|<=|>=|<<|>>|\S)"
)
DEFINED_DIRECTIVES = {"ifdef", "ifndef", "elifdef", "elifndef"}
CALL_SPACE = rf"(?:\s|{CPP_BLOCK_COMMENT}|//[^\n]*\n)*"
CALL_QUALIFIER = rf"(?:::{CALL_SPACE})?(?:std{CALL_SPACE}::{CALL_SPACE})?"
ENVIRONMENT_TOKENS = re.compile(
  rf"^{CPP_SPACE}(?:#|%:){CPP_SPACE}define\b{CPP_SPACE}{IDENTIFIER}|"
  + CPP_TOKENS.pattern
  + rf"|(?:(?P<opening>(?:\({CALL_SPACE})+){CALL_QUALIFIER})?"
    rf"(?P<environment_call>\b(?:getenv|_wgetenv|GetEnvironmentVariable[AW]?)\b)"
    rf"(?={CALL_SPACE}(?P<closing>(?:\){CALL_SPACE})*)\()",
  re.MULTILINE,
)
OPEN_PARENTHESIS = re.compile(rf"\({CALL_SPACE}")
CLOSE_PARENTHESIS = re.compile(rf"\){CALL_SPACE}")
BEFORE_WRAPPER = re.compile(rf"(?P<token>{IDENTIFIER}|[)\]]){CALL_SPACE}\Z")


def if_defined(name):
  operand = rf"(?:\({CPP_SPACE}{name}{CPP_SPACE}\)|{name}\b)"
  return rf"(?:ifdef\b{CPP_SPACE}{name}\b|if\b{CPP_SPACE}defined\b{CPP_SPACE}{operand})"


DIRECTIVE_END = rf"{CPP_SPACE}(?://[^\n]*)?\n(?:{CPP_SPACE}(?://[^\n]*)?\n)*"
ABI_EXPORT = re.compile(
  rf"(?:#|%:){CPP_SPACE}{if_defined('_WIN32')}{DIRECTIVE_END}"
  rf"{CPP_SPACE}(?:#|%:){CPP_SPACE}{if_defined('VOT_ENGINE_BUILD')}{DIRECTIVE_END}"
  rf"{CPP_SPACE}(?:#|%:){CPP_SPACE}define\b{CPP_SPACE}VOT_ENGINE_API\b"
  rf"{CPP_SPACE}__declspec\b{CPP_SPACE}\({CPP_SPACE}dllexport{CPP_SPACE}\)"
)


def source_path(name):
  return PurePosixPath(name.decode("utf-8", "backslashreplace"))


def head_sources(head):
  for record in git("ls-tree", "-r", "-z", head, "--", "src").split(b"\0")[:-1]:
    meta, name = record.split(b"\t", 1)
    mode, _, oid = meta.split()
    path = source_path(name)
    if mode.startswith(b"100") and path.suffix.lower() in CPP_SUFFIXES:
      yield path, oid


def comparison_base(base, head):
  if base:
    return git("rev-parse", "--verify", "--end-of-options", f"{base}^{{commit}}").decode("ascii").strip()
  parents = git("rev-list", "--parents", "-n", "1", head).split()
  return parents[1].decode("ascii") if len(parents) > 1 else None


def previous_sources(base, head):
  # -z сохраняет пути с пробелами и кириллицей. Для переименования читаем оба пути.
  raw = git("diff", "--raw", "--no-abbrev", "--find-renames", "--diff-filter=AMRT", "-z", base, head, "--", "src")
  fields = iter(raw.split(b"\0")[:-1])
  previous = {}
  for header in fields:
    old_mode, _, old_oid, _, status = header.split()
    old_path = source_path(next(fields))
    path = source_path(next(fields)) if status.startswith(b"R") else old_path
    has_old_source = old_mode.startswith(b":100") and old_path.suffix.lower() in CPP_SUFFIXES
    previous[path] = (old_path, old_oid) if has_old_source else None
  return previous


def read_source(oid):
  blob = git("cat-file", "blob", oid.decode("ascii"))
  return blob.decode("utf-8-sig", "replace").replace("\r\n", "\n")


def platform_condition(match):
  parts = []
  for part in CONDITION_PARTS.finditer(match["condition"]):
    macro = part["macro"] or part["bare_macro"]
    if macro:
      parts.append(f"defined({macro})")
    elif part["token"] is not None:
      parts.append(part["token"])
  if "_WIN32" not in parts and "defined(_WIN32)" not in parts:
    return None

  kind = match["directive_kind"]
  if kind in DEFINED_DIRECTIVES and len(parts) == 1:
    test = f"defined({parts[0]})"
    parts = ["!", test] if kind.endswith("ndef") else [test]
    kind = "elif" if kind.startswith("elif") else "if"
  return kind, *parts


def platform_uses(path, text):
  if path in PLATFORM_SOURCES or path.parts[:2] == ("src", "desktop"):
    return
  abi_export_allowed = path == PurePosixPath("src/provider/vot_engine.h")
  for match, offset in cpp_matches(text, CONDITION_TOKENS, "condition_start"):
    condition = platform_condition(match)
    if condition is None:
      continue
    if abi_export_allowed and ABI_EXPORT.match(match.string, match.start("condition_start")):
      abi_export_allowed = False
      continue
    yield text.count("\n", 0, offset) + 1, "_WIN32", condition
  for line, header in cpp_includes(text):
    header = posixpath.normpath(header.replace("\\", "/")).casefold()
    if header in PLATFORM_HEADERS:
      yield line, f"#include <{header}>", ("include", header)


def platform_lines(text, uses):
  lines = [line.strip() for line in text.split("\n")]
  # Сохраняем позицию и вид директивы при изменении комментария или её записи.
  for line, _, identity in uses:
    lines[line - 1] = identity
  return lines


def unchanged_lines(before, after):
  # Общий префикс закрепляет старую строку при добавлении такой же директивы рядом.
  prefix = 0
  for old, new in zip(before, after):
    if old != new:
      break
    prefix += 1
  lines = {line: line for line in range(1, prefix + 1)}
  blocks = SequenceMatcher(None, before[prefix:], after[prefix:], autojunk=False).get_matching_blocks()
  for old, new, length in blocks:
    for offset in range(length):
      lines[prefix + new + offset + 1] = prefix + old + offset + 1
  return lines


def check_platform(path, text, previous):
  uses = sorted(platform_uses(path, text))
  if not uses:
    return
  old_uses, lines = set(), {}
  if previous is not None:
    old_path, old_oid = previous
    before = read_source(old_oid)
    before_uses = list(platform_uses(old_path, before))
    lines = unchanged_lines(platform_lines(before, before_uses), platform_lines(text, uses))
    old_uses = {(line, identity) for line, _, identity in before_uses}
  for line, expression, identity in uses:
    known = (lines.get(line), identity) in old_uses
    message = f"A7 {path}:{line} — {expression}. Системные операции размещайте в платформенных реализациях."
    yield known, message


def is_environment_call(match):
  closing = match["closing"]
  if not closing:
    return True
  opening = match["opening"]
  if opening is None or len(OPEN_PARENTHESIS.findall(opening)) != len(CLOSE_PARENTHESIS.findall(closing)):
    return False
  # Скобки вокруг имени функции могут образовывать аргумент другого вызова.
  before = BEFORE_WRAPPER.search(match.string[:match.start("opening")])
  return before is None or before["token"] in ("return", "co_return", "throw")


def check_environment(path, text):
  if path in PLATFORM_SOURCES:
    return
  for match, offset in cpp_matches(text, ENVIRONMENT_TOKENS, "environment_call"):
    if not is_environment_call(match):
      continue
    line = text.count("\n", 0, offset) + 1
    yield False, f'A8 {path}:{line} — {match["environment_call"]}. Используйте platform::environment.'


def findings(base, head):
  previous = previous_sources(base, head) if base is not None else {}
  for path, oid in head_sources(head):
    text = read_source(oid)
    if base is None or path in previous:
      yield from check_platform(path, text, previous.get(path))
    yield from check_environment(path, text)
    if path.parts[:2] == JOBS:
      for message in check_jobs(path, text):
        yield False, message


def print_warning(message):
  if os.environ.get("GITHUB_ACTIONS") == "true":
    escaped = message.replace("%", "%25").replace("\r", "%0D").replace("\n", "%0A")
    print(f"::warning::{escaped}")
  else:
    print(f"Предупреждение {message}")


def main():
  parser = argparse.ArgumentParser(description=__doc__)
  parser.add_argument("--base", help="Базовый коммит для сравнения с HEAD")
  args = parser.parse_args()
  failed = False
  try:
    head = git("rev-parse", "--verify", "HEAD^{commit}").decode("ascii").strip()
    for warning, message in findings(comparison_base(args.base, head), head):
      if warning:
        print_warning(message)
      else:
        print(message.replace("\r", r"\r").replace("\n", r"\n"), file=sys.stderr)
        failed = True
  except (OSError, ValueError, subprocess.CalledProcessError) as error:
    print(f"Не удалось проверить архитектуру. {error}", file=sys.stderr)
    return 1
  return int(failed)


if __name__ == "__main__":
  raise SystemExit(main())
