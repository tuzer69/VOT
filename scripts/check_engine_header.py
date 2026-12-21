"""Проверка публичного заголовка движка компиляторами C и C++."""

import subprocess
import sys
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
SOURCE = b'#include "src/provider/vot_engine.h"\n'


def main():
  languages = (("gcc", "c", "c11"), ("g++", "c++", "c++20"))
  modes = (("импорт", []), ("экспорт", ["-DVOT_ENGINE_BUILD"])) if sys.platform == "win32" else (("", []),)
  try:
    for compiler, language, standard in languages:
      for mode, defines in modes:
        description = f"{standard}, {mode}" if mode else standard
        print(f"A12: vot_engine.h ({description})", flush=True)
        subprocess.run(
          [compiler, f"-std={standard}", "-pedantic-errors", "-fsyntax-only", "-I.", *defines, "-x", language, "-"],
          cwd=ROOT, input=SOURCE, check=True,
        )
  except (OSError, subprocess.CalledProcessError) as error:
    print(f"A12: проверка заголовка движка завершилась ошибкой. {error}", file=sys.stderr)
    return 1
  return 0


if __name__ == "__main__":
  sys.exit(main())
