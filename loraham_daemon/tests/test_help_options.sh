#!/usr/bin/env bash
# `<daemon> --help` lists every long option of the option table in loraham_daemon.cpp.
set -euo pipefail
bin="$(realpath -- "$1")"
src="$(dirname -- "$(realpath -- "$0")")/../loraham_daemon.cpp"
# The table from its first row on, on one line, without blanks and // comments: rows {"name",...}, then the end row.
table="$(sed -n '/struct option long_options\[\]/,/^[[:space:]]*};/p' "$src" \
  | sed 's|//.*||; 1s/^.*long_options\[\][[:space:]]*=[[:space:]]*{//; $d' | tr -d '[:space:]')"
options="$(grep -oE '\{"[^"]+"' <<< "$table" | tr -d '{"')" || true
rest="$(sed -E 's/^(\{"[^"]+",[^{}"]*\},)*//' <<< "$table")"       # from the first row on that this test cannot read
help="$("$bin" --help)"
fails=0
grep -qx help <<< "$options" || { echo "[FAIL] no option table found in $src"; fails=1; }
[[ "${rest%,}" == '{0,0,0,0}' ]] || {
  echo "[FAIL] the option table is not rows this test can read and then {0, 0, 0, 0}. From there on: $rest"; fails=$((fails + 1)); }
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
