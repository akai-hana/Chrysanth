#!/bin/sh
# Smoke tests. The parser/CLI tests need no X server; the render test runs only when DISPLAY is set (CI starts Xvfb).
set -u

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(dirname -- "$here")
bin="$root/chrysanth"
fail=0

pass() { printf 'ok   %s\n' "$1"; }
bad() { printf 'FAIL %s\n  %s\n' "$1" "$2"; fail=1; }
expect_code() { if [ "$2" -eq "$3" ]; then pass "$1"; else bad "$1" "exit $3, expected $2"; fi; }
expect_has() {
    case "$2" in *"$3"*) pass "$1" ;; *) bad "$1" "missing: $3" ;; esac
}
run() { env -u DISPLAY "$bin" "$@" 2>&1; }

out=$(run -h); code=$?
expect_code "help exits 0" 0 "$code"
expect_has "help lists -f" "$out" "-f path"
expect_has "help points to README" "$out" "README.md"

out=$(run -c "$here/fixtures/lists.conf"); code=$?
expect_code "list config runs up to the display" 1 "$code"
expect_has "quoted commas count" "$out" "window rules: 1 pause exceptions, 2 kill compositor, 2 borderless kill"

out=$(run -c "$here/fixtures/lists.conf" -K '"d,e", f'); code=$?
expect_code "list options still run up to the display" 1 "$code"
expect_has "CLI quoted commas count" "$out" "window rules: 1 pause exceptions, 4 kill compositor, 2 borderless kill"

out=$(run -c "$here/fixtures/single.conf"); code=$?
expect_has "single quoted item stays one" "$out" "window rules: 0 pause exceptions, 1 kill compositor, 0 borderless kill"

out=$(run -c "$here/fixtures/hashlist.conf"); code=$?
expect_has "a # inside a later quoted item is not a comment" "$out" "window rules: 0 pause exceptions, 4 kill compositor, 0 borderless kill"

out=$(run -c "$here/fixtures/unmatched.conf"); code=$?
expect_has "an unmatched quote still strips a trailing comment" "$out" "window rules: 0 pause exceptions, 1 kill compositor, 0 borderless kill"

out=$(run -c "$here/fixtures/unknown.conf"); code=$?
expect_has "unknown key warns" "$out" "unknown key 'bogus'"

out=$(run -c "$here/fixtures/lists.conf" -F 0); code=$?
expect_code "bad fps exits 1" 1 "$code"
expect_has "bad fps names the source" "$out" "-F must be in"

out=$(run -c "$here/fixtures/empty.conf"); code=$?
expect_code "missing shader exits 1" 1 "$code"
expect_has "missing shader prints usage" "$out" "use: chrysanth"

if [ -n "${DISPLAY:-}" ]; then
    render() {
        "$bin" -c "$here/fixtures/empty.conf" -f "$1" -q &
        pid=$!
        sleep 1
        if kill -0 "$pid" 2>/dev/null; then
            kill -TERM "$pid"
            wait "$pid"; code=$?
        else
            wait "$pid"; code=$?
        fi
        expect_code "$2" 0 "$code"
    }
    render "$root/shaders/test/test-solid-color.frag" "renders under X"
    render "$here/fixtures/gles.frag" "renders a GLES Shadertoy shader under X"
else
    printf 'skip render test (DISPLAY is unset)\n'
fi

if [ "$fail" -ne 0 ]; then exit 1; fi
printf 'all tests passed\n'
