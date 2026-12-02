#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: 2026 CEMAXECUTER LLC
# Code checks for this repository (see CONTRIBUTING.md).  Exits non-zero on the first failing group.
# Tools (no system install needed): python3 -m venv v && v/bin/pip install clang-format clang-tidy shellcheck-py ruff
# shellcheck disable=SC2086  # WARN and acars are flag lists and must split into words
set -eu
cd "$(dirname "$0")/.."
WARN="-Wall -Wextra -Wpedantic -Wshadow -Wformat=2"
host_c=$(git ls-files 'common/*.c')
decoder_c=$(git ls-files 'decoder/*.c')
acars=$(pkg-config --cflags libacars-2 2>/dev/null || true)
for t in clang-format clang-tidy shellcheck ruff gcc pkg-config; do
  command -v $t > /dev/null || { echo "$t not found: see CONTRIBUTING.md for the tools"; exit 1; }
done
if [ -z "$acars" ] && [ "${SKIP_DECODER:-}" != 1 ]; then
  echo "libacars-2 not found by pkg-config: build it (decoder/README.md) and set PKG_CONFIG_PATH,"
  echo "or run with SKIP_DECODER=1 to check everything except the decoder"
  exit 1
fi

echo "== clang-format"
git ls-files '*.c' '*.h' | xargs clang-format --dry-run -Werror

echo "== compiler warnings and gcc -fanalyzer"
for f in $host_c; do gcc -std=gnu11 -O2 $WARN -Werror -fanalyzer -c "$f" -o /dev/null; done
if [ -n "$acars" ]; then
  for f in $decoder_c; do gcc -std=c11 -O2 $WARN -Werror -fanalyzer $acars -Idecoder -c "$f" -o /dev/null; done
else
  echo "SKIP_DECODER=1: decoder sources not compiled"
fi

echo "== clang-tidy"
for f in $host_c; do clang-tidy --quiet --warnings-as-errors='*' "$f" -- -std=gnu11; done
[ -z "$acars" ] || for f in $decoder_c; do
  clang-tidy --quiet --warnings-as-errors='*' "$f" -- -std=c11 $acars -Idecoder
done

echo "== shellcheck"
git ls-files | while read -r f; do head -n 1 "$f" | grep -qE '^#!.*/(env )?(ba)?sh' && echo "$f"; done |
  xargs shellcheck -x

echo "== ruff"
git ls-files '*.py' | xargs ruff check

echo "all checks passed"
