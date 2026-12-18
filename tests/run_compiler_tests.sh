#!/bin/bash
# YEN native compiler (yenc) test runner
# Usage: tests/run_compiler_tests.sh [path/to/yenc]
#
#   tests/compiler/*.yen          compiled, run, stdout compared with .expected
#   tests/compiler/errors/*.yen   must FAIL to compile; stderr must contain .expected
#   tests/compiler/panics/*.yen   must compile, then exit 101 with .expected on stderr

DIR="$(cd "$(dirname "$0")" && pwd)"
YENC="${1:-$DIR/../build/yenc}"

if [ ! -x "$YENC" ]; then
    echo "Error: yenc not found at $YENC (build with LLVM: cd build && make yenc)"
    exit 1
fi

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
pass=0
fail=0

report() {  # status name detail
    if [ "$1" = PASS ]; then
        printf "  PASS  %s\n" "$2"; pass=$((pass + 1))
    else
        printf "  FAIL  %s\n" "$2"; [ -n "$3" ] && echo "$3" | head -8 | sed 's/^/        /'
        fail=$((fail + 1))
    fi
}

for f in "$DIR"/compiler/*.yen; do
    name="$(basename "$f" .yen)"
    exe="$WORK/$name"
    if ! out=$("$YENC" "$f" -o "$exe" 2>&1); then report FAIL "$name" "$out"; continue; fi
    actual=$("$exe" 2>&1)
    if [ "$actual" = "$(cat "${f%.yen}.expected")" ]; then report PASS "$name"
    else report FAIL "$name" "$(diff <(echo "$actual") "${f%.yen}.expected")"; fi
done

for f in "$DIR"/compiler/errors/*.yen; do
    name="errors/$(basename "$f" .yen)"
    if out=$("$YENC" "$f" -o "$WORK/err" 2>&1); then report FAIL "$name" "compiled but should not"; continue; fi
    if grep -qF -- "$(cat "${f%.yen}.expected")" <<< "$out"; then report PASS "$name"
    else report FAIL "$name" "$out"; fi
done

for f in "$DIR"/compiler/panics/*.yen; do
    name="panics/$(basename "$f" .yen)"
    if ! out=$("$YENC" "$f" -o "$WORK/pan" 2>&1); then report FAIL "$name" "$out"; continue; fi
    err=$("$WORK/pan" 2>&1 >/dev/null); rc=$?
    if [ $rc -eq 101 ] && grep -qF -- "$(cat "${f%.yen}.expected")" <<< "$err"; then report PASS "$name"
    else report FAIL "$name" "exit $rc: $err"; fi
done

echo
echo "Results: $pass/$((pass + fail)) passed"
[ $fail -eq 0 ]
