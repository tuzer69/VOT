"""Проверка состава цели CMake для тестов VOT."""

import re
import sys
from pathlib import Path

from check_staged import CPP_BLOCK_COMMENT, CPP_SPACE, CPP_TOKENS, cpp_matches


ROOT = Path(__file__).resolve().parents[1]
CPP_TEST_TOKENS = re.compile(
  CPP_TOKENS.pattern
  # Пропускаем имя определяемого макроса. Вызов TEST в его подстановке учитываем.
  + rf"|^{CPP_SPACE}(?:#|%:){CPP_SPACE}define\b{CPP_SPACE}[^\W\d]\w*"
    rf"|^{CPP_SPACE}(?P<other_directive>#|%:)"
    rf"|(?P<test>\bTEST)(?=(?:\s|{CPP_BLOCK_COMMENT}|//[^\n]*\n)*\()",
  re.MULTILINE,
)


def main():
  cpp_suffixes = {"." + suffix for suffix in sys.argv[1].split(";")}
  target_sources = Path(sys.argv[2]).read_text(encoding="utf-8").splitlines()
  in_target = {(ROOT / name).resolve() for name in target_sources}
  missing = []
  for source in sorted((ROOT / "tests").rglob("*")):
    if source.suffix not in cpp_suffixes:
      continue
    if not source.is_file() or source.resolve() in in_target:
      continue
    text = source.read_text(encoding="utf-8-sig", errors="replace")
    matches = cpp_matches(text, CPP_TEST_TOKENS, "test", directive_group="other_directive")
    if next(matches, None) is not None:
      missing.append(source.relative_to(ROOT).as_posix())
  if missing:
    sys.exit("A5: добавьте файлы с тестами в цель vot-tests в CMakeLists.txt:\n" + "\n".join(missing))


if __name__ == "__main__":
  main()
