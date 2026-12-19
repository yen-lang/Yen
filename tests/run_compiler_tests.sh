#!/bin/bash
# YEN native compiler (yenc) test runner
# Usage: tests/run_compiler_tests.sh [path/to/yenc]
#
#   tests/compiler/*.yen          compiled, run, stdout compared with .expected, and
#                                 every heap object must be freed (YEN_LEAKCHECK)
#
# Set YENC_SANITIZE=1 to link the programs with AddressSanitizer.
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

# Optional per-test compiler flags: a first line like `// yenc-flags: -O0`
flags_of() { head -1 "$1" | sed -n 's|^// yenc-flags: *||p'; }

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
    if ! out=$("$YENC" "$f" $(flags_of "$f") -o "$exe" 2>&1); then report FAIL "$name" "$out"; continue; fi
    actual=$("$exe" 2>"$WORK/stderr")
    leaks=$(YEN_LEAKCHECK=1 "$exe" 2>&1 >/dev/null | grep -o 'leak check: [0-9-]* live' || true)
    if [ "$actual" != "$(cat "${f%.yen}.expected")" ]; then
        report FAIL "$name" "$(diff <(echo "$actual") "${f%.yen}.expected")"
    elif [ "$leaks" != "leak check: 0 live" ]; then
        report FAIL "$name" "memory not fully released ($leaks)"
    else
        report PASS "$name"
    fi
done

for f in "$DIR"/compiler/errors/*.yen; do
    name="errors/$(basename "$f" .yen)"
    if out=$("$YENC" "$f" $(flags_of "$f") -o "$WORK/err" 2>&1); then report FAIL "$name" "compiled but should not"; continue; fi
    if grep -qF -- "$(cat "${f%.yen}.expected")" <<< "$out"; then report PASS "$name"
    else report FAIL "$name" "$out"; fi
done

for f in "$DIR"/compiler/panics/*.yen; do
    name="panics/$(basename "$f" .yen)"
    if ! out=$("$YENC" "$f" $(flags_of "$f") -o "$WORK/pan" 2>&1); then report FAIL "$name" "$out"; continue; fi
    err=$("$WORK/pan" 2>&1 >/dev/null); rc=$?
    if [ $rc -eq 101 ] && grep -qF -- "$(cat "${f%.yen}.expected")" <<< "$err"; then report PASS "$name"
    else report FAIL "$name" "exit $rc: $err"; fi
done

# Project workflow: yenc new / run / test / build --release
YENC_ABS="$(cd "$(dirname "$YENC")" && pwd)/$(basename "$YENC")"
if out=$(cd "$WORK" && rm -rf proj && "$YENC_ABS" new proj >/dev/null && cd proj \
         && "$YENC_ABS" run 2>/dev/null && "$YENC_ABS" test >/dev/null 2>&1 \
         && "$YENC_ABS" build --release 2>/dev/null && ./build/release/proj) \
   && [ "$out" = "$(printf 'Hello from proj!\nHello from proj!')" ]; then
    report PASS "project/new-run-test-build"
else
    report FAIL "project/new-run-test-build" "$out"
fi

# Path dependencies: a library project imported by name, with a nested import.
export YEN_HOME="$WORK/yenhome"
if out=$(cd "$WORK" && rm -rf mylib consumer && "$YENC_ABS" new mylib >/dev/null && "$YENC_ABS" new consumer >/dev/null \
         && mkdir -p mylib/src/util && printf 'func twice(x: int) -> int { return x * 2; }\n' > mylib/src/util/math.yen \
         && printf 'import "util/math.yen";\nfunc quad(x: int) -> int { return twice(twice(x)); }\n' > mylib/src/lib.yen \
         && cd consumer && "$YENC_ABS" add mylib ../mylib >/dev/null \
         && printf 'import "mylib";\nprint quad(5);\n' > src/main.yen && "$YENC_ABS" run 2>/dev/null) \
   && [ "$out" = "20" ]; then
    report PASS "project/path-dependency"
else
    report FAIL "project/path-dependency" "$out"
fi

# Versioned git dependency: `#^1.2` picks the newest matching tag and yen.lock pins it.
if command -v git >/dev/null 2>&1; then
    out=$(cd "$WORK" && rm -rf vlib vapp && mkdir vlib && cd vlib && git init -q && mkdir src \
          && for v in 1.0.0 1.2.0 1.10.1 2.0.0; do printf 'func version() -> string { return "%s"; }\n' $v > src/lib.yen; \
             git add -A && git -c user.email=t@t -c user.name=t commit -qm $v && git tag v$v; done \
          && cd .. && "$YENC_ABS" new vapp >/dev/null && cd vapp \
          && "$YENC_ABS" add vlib "git+file://$WORK/vlib#^1.2" >/dev/null 2>&1 \
          && printf 'import "vlib";\nprint version();\n' > src/main.yen && "$YENC_ABS" run 2>/dev/null \
          && grep -q 'v1.10.1' yen.lock && echo locked)
    if [ "$out" = "$(printf '1.10.1\nlocked')" ]; then report PASS "project/semver-dependency"
    else report FAIL "project/semver-dependency" "$out"; fi
fi

# Registry: `yenc add <name>` looks the name up in an index and adds its newest version.
if command -v git >/dev/null 2>&1; then
    out=$(cd "$WORK" && rm -rf rlib rapp index.toml && mkdir rlib && cd rlib && git init -q && mkdir src \
          && for v in 0.9.0 1.3.0 1.4.2; do printf 'func rv() -> string { return "%s"; }\n' $v > src/lib.yen; \
             git add -A && git -c user.email=t@t -c user.name=t commit -qm $v && git tag v$v; done && cd .. \
          && printf '[packages]\nrlib = "git+file://%s/rlib"\n' "$WORK" > index.toml \
          && "$YENC_ABS" new rapp >/dev/null && cd rapp \
          && YEN_REGISTRY="$WORK/index.toml" "$YENC_ABS" add rlib >/dev/null 2>&1 \
          && printf 'import "rlib";\nprint rv();\n' > src/main.yen && "$YENC_ABS" run 2>/dev/null \
          && grep -q 'rlib#^1.4' yen.toml && echo pinned)
    if [ "$out" = "$(printf '1.4.2\npinned')" ]; then report PASS "project/registry"
    else report FAIL "project/registry" "$out"; fi
fi

# Example applications as integration tests.
if out=$("$YENC" "$DIR/../examples/todo_api.yen" -o "$WORK/todo_api" 2>&1) && out=$("$WORK/todo_api" --self-test 2>&1) \
   && ! grep -q FAIL <<< "$out" && grep -q "served 8 requests" <<< "$out"; then report PASS "examples/todo_api"
else report FAIL "examples/todo_api" "$out"; fi
if out=$("$YENC" "$DIR/../examples/worker_pool.yen" -o "$WORK/worker_pool" 2>&1) && out=$(YEN_LEAKCHECK=1 "$WORK/worker_pool" 3 2>&1) \
   && grep -q "completed: 15 of 15 jobs by 3 workers (log lines: 3)" <<< "$out" && grep -q "primes below 200000: 17984" <<< "$out" \
   && grep -q "leak check: 0 live" <<< "$out"; then report PASS "examples/worker_pool"
else report FAIL "examples/worker_pool" "$out"; fi
if out=$("$YENC" "$DIR/../examples/calc_interpreter.yen" -o "$WORK/calc" 2>&1) && out=$(YEN_LEAKCHECK=1 "$WORK/calc" 2>&1) \
   && grep -q "(pi \* (r ^ 2.0)) = 28.274334" <<< "$out" && grep -q "error: division by zero" <<< "$out" \
   && grep -q "(big / 7.0) = 11972886.428571" <<< "$out" && grep -q "leak check: 0 live" <<< "$out"; then
    report PASS "examples/calc_interpreter"
else report FAIL "examples/calc_interpreter" "$out"; fi
printf 'first line\nsecond line\nthird line\n' > "$WORK/notes.txt"
if out=$("$YENC" "$DIR/../examples/line_editor.yen" -o "$WORK/yed" 2>&1) \
   && out=$(cd "$WORK" && printf '2 i inserted\ns/line/LINE/\n3 d\nu\n2 c changed\n9 p\nw edited.txt\nq\n' | YEN_LEAKCHECK=1 ./yed notes.txt 2>&1) \
   && grep -q "? line 9 is out of range (1..4)" <<< "$out" && grep -q "leak check: 0 live" <<< "$out" \
   && [ "$(cat "$WORK/edited.txt")" = "$(printf 'first LINE\nchanged\nsecond LINE\nthird LINE')" ]; then
    report PASS "examples/line_editor"
else report FAIL "examples/line_editor" "$out"; fi
printf "The cat and the dog. The dog's toy!\nA cat, a CAT, the end.\n" > "$WORK/words.txt"
if out=$("$YENC" "$DIR/../examples/wordfreq.yen" -o "$WORK/wordfreq" 2>&1) && out=$("$WORK/wordfreq" "$WORK/words.txt" --top 2 2>&1) \
   && [ "$out" = "$(printf '14 words, 8 distinct, in 1 file(s)\n  1. the             4\n  2. cat             3')" ]; then
    report PASS "examples/wordfreq"
else report FAIL "examples/wordfreq" "$out"; fi

# SDL2 games, headless with their autopilots (needs SDL2; skipped under sanitizers,
# where Homebrew's sdl2-compat shows a modal error dialog instead of loading).
SDL_DIR=""
for d in /opt/homebrew/lib /usr/local/lib /usr/lib /usr/lib/x86_64-linux-gnu /usr/lib/aarch64-linux-gnu; do
    if ls "$d"/libSDL2.* >/dev/null 2>&1; then SDL_DIR="$d"; break; fi
done
if [ -n "$SDL_DIR" ] && [ -z "$YENC_SANITIZE" ]; then
    for game in snake_sdl space_rocks_sdl; do
        if out=$("$YENC" "$DIR/../examples/$game.yen" -O2 -L"$SDL_DIR" -lSDL2 -o "$WORK/$game" 2>&1) \
           && out=$(SDL_VIDEODRIVER=dummy YEN_LEAKCHECK=1 "$WORK/$game" 600 2>&1) \
           && grep -q "^frames: 600" <<< "$out" && grep -q "leak check: 0 live" <<< "$out"; then
            report PASS "examples/$game"
        else
            report FAIL "examples/$game" "$out"
        fi
    done
fi

# Formatter: formats to the expected layout, is idempotent, --check reports.
fmt_tmp=$(mktemp -d)
cp "$DIR/compiler/fmt/messy.yen" "$fmt_tmp/a.yen"
"$YENC" fmt --check "$fmt_tmp/a.yen" >/dev/null 2>&1; check_before=$?
"$YENC" fmt "$fmt_tmp/a.yen" >/dev/null 2>&1
if [ $check_before -eq 1 ] && cmp -s "$fmt_tmp/a.yen" "$DIR/compiler/fmt/messy.formatted" \
   && "$YENC" fmt --check "$fmt_tmp/a.yen" >/dev/null 2>&1 \
   && [ "$("$YENC" "$fmt_tmp/a.yen" --run 2>&1)" = "hi { not a brace ana }" ]; then
    report PASS "fmt/layout"
else
    report FAIL "fmt/layout" "$(diff "$fmt_tmp/a.yen" "$DIR/compiler/fmt/messy.formatted")"
fi
rm -rf "$fmt_tmp"

# Language server: a scripted LSP session (needs python3).
if command -v python3 >/dev/null 2>&1; then
    out=$(python3 "$DIR/lsp_client.py" "$YENC_ABS" 2>&1)
    if grep -q "mismatched types in declaration" <<< "$out" && grep -q "after fix: \[\]" <<< "$out" \
       && grep -q "completion has area/x/json_parse: True True True" <<< "$out" \
       && grep -q "hover: .*func area(w: float, h: float) -> float" <<< "$out" \
       && grep -q "hover var: .*total: float" <<< "$out" && grep -q "hover fn: .*func half(n: int) -> float" <<< "$out" \
       && grep -q "references: \[(0, 4), (1, 6), (2, 11)\]" <<< "$out" && grep -q "rename edits: 3 True" <<< "$out" \
       && grep -q "scoped local: \[(1, 8), (2, 11)\]" <<< "$out" && grep -q "scoped global: \[(8, 4), (10, 6)\]" <<< "$out" \
       && grep -q "exit code: 0" <<< "$out"; then
        report PASS "lsp/session"
    else
        report FAIL "lsp/session" "$out"
    fi
fi

echo
echo "Results: $pass/$((pass + fail)) passed"
[ $fail -eq 0 ]
