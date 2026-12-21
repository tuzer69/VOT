"""Проверка состава цели CMake для тестов VOT."""

import re
import sys
from pathlib import Path

from check_staged import CPP_BLOCK_COMMENT, CPP_SPACE, CPP_TOKENS, cpp_matches


ROOT = Path(__file__).resolve().parents[1]
CPP_TEST_TOKENS = re.compile(
  CPP_TOKENS.pattern
  + rf"|^{CPP_SPACE}(?:#|%:)[^\n]*"
    rf"|(?P<test>\bTEST(?:\s|{CPP_BLOCK_COMMENT}|//[^\n]*\n)*\()",
  re.MULTILINE,
)


def main():
  cpp_suffixes = {"." + suffix for suffix in sys.argv[1].split(";")}
  in_target = {(ROOT / name).resolve() for name in sys.argv[2:]}
  missing = []
  for source in sorted((ROOT / "tests").rglob("*")):
    if source.suffix not in cpp_suffixes:
      continue
    if not source.is_file() or source.resolve() in in_target:
      continue
    text = source.read_text(encoding="utf-8-sig", errors="replace")
    if next(cpp_matches(text, CPP_TEST_TOKENS, "test"), None) is not None:
      missing.append(source.relative_to(ROOT).as_posix())
  if missing:
    sys.exit("A5: добавьте файлы с тестами в цель vot-tests в CMakeLists.txt:\n" + "\n".join(missing))


if __name__ == "__main__":
  main()
