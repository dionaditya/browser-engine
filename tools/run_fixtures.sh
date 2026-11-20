#!/usr/bin/env bash
# Render every fixture with nordwind and score it against Chromium's capture.
#   tools/run_fixtures.sh            # print scores
#   tools/run_fixtures.sh --check    # exit 1 if any fixture regresses (ctest)
#   tools/run_fixtures.sh --bless    # rewrite tests/fixtures/baseline/*.png
#   tools/run_fixtures.sh --live     # also score the five live pages
set -uo pipefail
cd "$(dirname "$0")/.."
BIN=${BIN:-./build/nordwind}
OUT=out/fix
mkdir -p "$OUT"
mode=${1:-}
fail=0
for f in tests/fixtures/*.html; do
  name=$(basename "$f" .html)
  "$BIN" "$f" -w 1280 -o "$OUT/$name.png" >/dev/null 2>&1 || { echo "$name: RENDER FAILED"; fail=1; continue; }
  if [ "$mode" = "--bless" ]; then
    cp "$OUT/$name.png" "tests/fixtures/baseline/$name.png"
    echo "$name: blessed"
    continue
  fi
  score=$(python3 tools/fidelity.py "tests/fixtures/baseline/$name.png" "$OUT/$name.png" --score)
  prev_file="tests/fixtures/baseline/$name.score"
  prev=$(cat "$prev_file" 2>/dev/null || echo 0)
  echo "$name: score=$score (baseline ${prev})"
  if [ "$mode" = "--check" ]; then
    # 2.0 points of slack absorbs font/rasteriser noise; more is a regression.
    worse=$(python3 -c "print(1 if $score < $prev - 2.0 else 0)")
    [ "$worse" = "1" ] && { echo "  REGRESSION: $name"; fail=1; }
  fi
  echo "$score" > "$prev_file"
done

if [ "$mode" = "--live" ]; then
  for pair in bootstrap=https://getbootstrap.com/ wikipedia=https://en.wikipedia.org/wiki/Cat \
              python=https://www.python.org/ tailwind=https://tailwindcss.com/ webpack=https://webpack.js.org/; do
    slug=${pair%%=*}; url=${pair#*=}
    "$BIN" "$url" -w 1280 -o "$OUT/$slug.png" >/dev/null 2>&1 || { echo "$slug: RENDER FAILED"; fail=1; continue; }
    echo -n "live $slug: "
    python3 tools/fidelity.py "out/baseline/$slug.ref.png" "$OUT/$slug.png" | tail -1
  done
fi
exit $fail
