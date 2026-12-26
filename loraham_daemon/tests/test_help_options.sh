#!/usr/bin/env bash
# `<daemon> --help` lists every long option of the option table in loraham_daemon.cpp.
set -euo pipefail
bin="$(realpath -- "$1")"
src="$(dirname -- "$(realpath -- "$0")")/../loraham_daemon.cpp"
# Every quoted text in the table is an option's name. The table has two braces more than names: its own and the last row's.
table="$(sed -n '/struct option long_options\[\]/,/^[[:space:]]*};/p' "$src")"
options="$(grep -o '"[^"]*"' <<< "$table" | tr -d '"')" || true
help="$("$bin" --help)"
fails=0
grep -qx help <<< "$options" || { echo "[FAIL] no option table found in $src"; fails=1; }
[[ "$(tr -cd '{' <<< "$table" | wc -c)" -eq "$(( $(wc -w <<< "$options") + 2 ))" ]] || {
  echo "[FAIL] a row of the option table has no name that this test can read"; fails=$((fails + 1)); }
for o in $options; do
  # At the start of a line, after the short form if there is one: a mention inside another option's text does not count.
  if grep -qE "^ +(-[a-z], )?--$o( |\$)" <<< "$help"; then
    echo "[ OK ] --$o"
  else
    echo "[FAIL] --help does not list --$o"
    fails=$((fails + 1))
  fi
done
if [[ "$fails" -ne 0 ]]; then echo "test_help_options: $fails FAIL"; exit 1; fi
echo "test_help_options: OK"
