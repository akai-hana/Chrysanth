#!/bin/sh
# Smoke tests. Parser/config tests need no X server. X integration tests are opt-in with
# CHRYSANTH_TEST_X=1 and a dedicated X server (for example xvfb-run), never the live desktop.
set -u

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(dirname -- "$here")
bin=${CHRYSANTH_BIN:-"$root/chrysanth"}
fail=0
tmp=$(mktemp -d)
mockname="chm$$"

cleanup() {
    if [ -f "$tmp/pids" ]; then
        while read -r p; do
            [ -n "$p" ] && kill "$p" 2>/dev/null || true
        done < "$tmp/pids"
    fi
    if [ -f "$tmp/$mockname" ]; then
        for f in /proc/[0-9]*/comm; do
            [ -r "$f" ] || continue
            IFS= read -r n < "$f" 2>/dev/null || continue
            [ "$n" = "$mockname" ] || continue
            p=${f#/proc/}; p=${p%/comm}
            kill "$p" 2>/dev/null || true
        done
    fi
    rm -rf "$tmp"
}
trap 'cleanup' EXIT
trap 'exit 1' HUP INT TERM
track() { printf '%s\n' "$1" >> "$tmp/pids"; }

pass() { printf 'ok   %s\n' "$1"; }
bad() { printf 'FAIL %s\n  %s\n' "$1" "$2"; fail=1; }
expect_code() { if [ "$2" -eq "$3" ]; then pass "$1"; else bad "$1" "exit $3, expected $2"; fi; }
expect_eq() { if [ "$2" = "$3" ]; then pass "$1"; else bad "$1" "got '$2', expected '$3'"; fi; }
expect_has() {
    case "$2" in *"$3"*) pass "$1" ;; *) bad "$1" "missing: $3" ;; esac
}
expect_lacks() {
    case "$2" in *"$3"*) bad "$1" "unexpected: $3" ;; *) pass "$1" ;; esac
}
run() { env -u DISPLAY "$bin" "$@" 2>&1; }

out=$(run -h); code=$?
expect_code "help exits 0" 0 "$code"
expect_has "help lists -f" "$out" "-f path"
expect_has "help lists -D" "$out" "-D on|off"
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

out=$(run -c "$here/fixtures/empty.conf" -f "$here/fixtures/gles.frag" -D maybe); code=$?
expect_code "bad boolean exits 1" 1 "$code"
expect_has "bad boolean names option" "$out" "bad boolean for -D"

out=$(run -c "$here/fixtures/empty.conf" -f "$here/fixtures/gles.frag" -D on); code=$?
expect_code "valid boolean option runs up to display" 1 "$code"
expect_has "valid boolean option reaches display" "$out" "cannot open display"

out=$(run -c "$here/fixtures/bool.conf" -f "$here/fixtures/gles.frag"); code=$?
expect_code "boolean config key runs up to display" 1 "$code"
expect_has "boolean config key reaches display" "$out" "cannot open display"

out=$(run -c "$here/fixtures" -f "$here/fixtures/gles.frag"); code=$?
expect_code "explicit config directory exits 1" 1 "$code"
expect_has "explicit config directory is diagnosed" "$out" "is a directory"

out=$(run -c "$tmp/missing.conf" -f "$here/fixtures/gles.frag"); code=$?
expect_code "missing explicit config exits 1" 1 "$code"
expect_has "missing explicit config is named" "$out" "missing.conf"

mkfifo "$tmp/fifo.conf"
if command -v timeout >/dev/null 2>&1; then
    out=$(timeout 5 env -u DISPLAY "$bin" -c "$tmp/fifo.conf" -f "$here/fixtures/gles.frag" 2>&1); code=$?
else
    out=$(run -c "$tmp/fifo.conf" -f "$here/fixtures/gles.frag"); code=$?
fi
expect_code "explicit non-regular config exits 1 without blocking" 1 "$code"
expect_has "explicit non-regular config is diagnosed" "$out" "not a regular file"

: > "$tmp/unreadable.conf"
chmod 000 "$tmp/unreadable.conf"
if [ "$(id -u)" -ne 0 ]; then
    out=$(run -c "$tmp/unreadable.conf" -f "$here/fixtures/gles.frag"); code=$?
    expect_code "unreadable explicit config exits 1" 1 "$code"
    expect_has "unreadable explicit config is named" "$out" "unreadable.conf"
    expect_lacks "unreadable explicit config does not reach display" "$out" "cannot open display"
fi
chmod 600 "$tmp/unreadable.conf"

mkdir -p "$tmp/xdg/chrysanth/chrysanth.conf" "$tmp/xdg2/chrysanth" "$tmp/xdg3/chrysanth"
: > "$tmp/xdg2/chrysanth/chrysanth.conf"
chmod 000 "$tmp/xdg2/chrysanth/chrysanth.conf"
mkfifo "$tmp/xdg3/chrysanth/chrysanth.conf"
out=$(env -u DISPLAY XDG_CONFIG_HOME="$tmp/xdg" "$bin" -f "$here/fixtures/gles.frag" 2>&1); code=$?
expect_code "default config directory is ignored" 1 "$code"
expect_has "ignored default config directory reaches display" "$out" "cannot open display"
expect_lacks "ignored default config directory is not diagnosed as a directory" "$out" "is a directory"
out=$(env -u DISPLAY XDG_CONFIG_HOME="$tmp/xdg2" "$bin" -f "$here/fixtures/gles.frag" 2>&1); code=$?
if [ "$(id -u)" -ne 0 ]; then
    expect_code "unreadable default config is ignored" 1 "$code"
    expect_has "unreadable default config reaches display" "$out" "cannot open display"
fi
out=$(env -u DISPLAY XDG_CONFIG_HOME="$tmp/xdg3" "$bin" -f "$here/fixtures/gles.frag" 2>&1); code=$?
expect_code "non-regular default config is ignored" 1 "$code"
expect_has "non-regular default config reaches display" "$out" "cannot open display"
expect_lacks "non-regular default config is not diagnosed" "$out" "not a regular file"
chmod 600 "$tmp/xdg2/chrysanth/chrysanth.conf"

out=$(run -c "$here/fixtures/empty.conf" -f "$tmp/missing.frag" -F 0); code=$?
expect_code "invalid setting exits 1 before shader lookup" 1 "$code"
expect_has "invalid setting names the option" "$out" "-F must be in"
expect_lacks "invalid setting fails before shader lookup" "$out" "cannot open display"

out=$(run -c "$here/fixtures/empty.conf" -f "$here/fixtures/gles.frag" -C 'sh -c "picom"'); code=$?
expect_code "shell -C reaches display with warning" 1 "$code"
expect_has "shell -C warns about shell" "$out" "is a shell"
expect_has "shell -C points to -N" "$out" "-N"

out=$(run -c "$here/fixtures/empty.conf" -f "$here/fixtures/gles.frag" -C 'sh -c picom' -N picom); code=$?
expect_code "-N with shell -C still runs" 1 "$code"
expect_has "-N with shell -C reaches display" "$out" "cannot open display"
expect_lacks "-N suppresses shell warning" "$out" "is a shell"

out=$(run -c "$here/fixtures/empty.conf" -f "$here/fixtures/gles.frag" -C 'env FOO=$(which picom) picom'); code=$?
expect_code "command substitution in -C fails closed" 1 "$code"
expect_has "command substitution -C warns" "$out" "cannot determine the compositor's process name"
expect_has "command substitution -C points to -N" "$out" "-N"

out=$(run -c "$here/fixtures/empty.conf" -f "$here/fixtures/gles.frag" -C 'env --bogus picom'); code=$?
expect_code "unknown wrapper option in -C fails closed" 1 "$code"
expect_has "unknown wrapper option warns" "$out" "cannot determine the compositor's process name"

out=$(run -c "$here/fixtures/empty.conf" -f "$here/fixtures/gles.frag" -C 'env -i "/tmp/picom" --config "a b"'); code=$?
expect_code "quoted wrapper -C reaches display" 1 "$code"
expect_has "quoted wrapper -C reaches display message" "$out" "cannot open display"
expect_lacks "quoted wrapper -C is accepted" "$out" "cannot determine the compositor's process name"
expect_lacks "quoted wrapper -C is not called a shell" "$out" "is a shell"

if [ "${CHRYSANTH_TEST_X:-0}" = 1 ] && [ -n "${DISPLAY:-}" ]; then
    parent_display=$DISPLAY
    nested_display=
    start_xephyr() {
        command -v Xephyr >/dev/null 2>&1 || return 1
        DISPLAY=$parent_display xdpyinfo >/dev/null 2>&1 || return 1
        n=90
        while [ "$n" -lt 110 ]; do
            if [ -e "/tmp/.X11-unix/X$n" ] || [ -e "/tmp/.X$n-lock" ]; then n=$((n + 1)); continue; fi
            DISPLAY=$parent_display Xephyr ":$n" -screen 640x480 -br -ac +extension GLX +extension RANDR >"$tmp/xephyr.log" 2>&1 &
            xp=$!
            track "$xp"
            i=0
            while [ "$i" -lt 50 ]; do
                kill -0 "$xp" 2>/dev/null || break
                if DISPLAY=":$n" xdpyinfo >/dev/null 2>&1; then nested_display=":$n"; return 0; fi
                sleep 0.1; i=$((i + 1))
            done
            kill "$xp" 2>/dev/null || true
            wait "$xp" 2>/dev/null || true
            n=$((n + 1))
        done
        return 1
    }
    if start_xephyr; then
        DISPLAY=$nested_display
        mockbin="$tmp/$mockname"
        cp /bin/sleep "$mockbin"
        chmod +x "$mockbin"
        printf 'not a shader\n' > "$tmp/bad.frag"

        count_mock() {
            c=0
            for f in /proc/[0-9]*/comm; do
                [ -r "$f" ] || continue
                IFS= read -r n < "$f" 2>/dev/null || continue
                [ "$n" = "$mockname" ] || continue
                p=${f#/proc/}; p=${p%/comm}
                st=$(awk '{print $3}' "/proc/$p/stat" 2>/dev/null || true)
                [ "$st" = Z ] && continue
                c=$((c + 1))
            done
            printf '%s\n' "$c"
        }
        wait_log() { # file pattern count
            i=0
            while [ "$i" -lt 50 ]; do
                got=$(grep -Fc -- "$2" "$1" 2>/dev/null || true)
                [ "${got:-0}" -ge "${3:-1}" ] && return 0
                sleep 0.1; i=$((i + 1))
            done
            return 1
        }
        wait_mocks() {
            i=0
            while [ "$i" -lt 50 ]; do
                [ "$(count_mock)" -eq "$1" ] && return 0
                sleep 0.1; i=$((i + 1))
            done
            return 1
        }
        kill_mocks() {
            for f in /proc/[0-9]*/comm; do
                [ -r "$f" ] || continue
                IFS= read -r n < "$f" 2>/dev/null || continue
                [ "$n" = "$mockname" ] || continue
                p=${f#/proc/}; p=${p%/comm}
                kill "$p" 2>/dev/null || true
            done
        }
        set_active() {
            DISPLAY=$DISPLAY "$here/x11-helper" set-active "$1"
        }
        clear_active() {
            DISPLAY=$DISPLAY "$here/x11-helper" clear-active
        }
        set_fullscreen() {
            DISPLAY=$DISPLAY xprop -id "$wid" -f _NET_WM_STATE 32a -set _NET_WM_STATE _NET_WM_STATE_FULLSCREEN >/dev/null
        }
        clear_fullscreen() {
            DISPLAY=$DISPLAY xprop -id "$wid" -remove _NET_WM_STATE >/dev/null 2>&1 || true
        }
        wait_exit() { # pid: wait at most 5s, kill if it does not exit, print status
            p=$1; i=0
            while kill -0 "$p" 2>/dev/null && [ "$i" -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
            if kill -0 "$p" 2>/dev/null; then
                bad "process $p exits on SIGTERM" "still running; killing"
                kill -KILL "$p" 2>/dev/null || true
            fi
            wait "$p" 2>/dev/null
        }
        kill_term() { kill -TERM "$1" 2>/dev/null || true; wait_exit "$1"; }
        prop_val() { DISPLAY=$DISPLAY xprop -notype -root "$1" 2>/dev/null | awk '{print $NF}'; }

        # Another client keeps the server from resetting (and dropping the retained root pixmap) when chrysanth exits.
        xprop -root -spy _XROOTPMAP_ID >/dev/null 2>&1 &
        keeper=$!
        track "$keeper"
        sleep 0.2

        out=$("$bin" -c "$here/fixtures/empty.conf" -f "$tmp/bad.frag" -C "$mockbin 300" 2>&1); code=$?
        expect_code "broken shader exits 1" 1 "$code"
        wait_mocks 0 && pass "broken shader starts no compositor" || bad "broken shader starts no compositor" "mock process count $(count_mock)"

        render() {
            label=$1; shift
            shader=$1; shift
            "$bin" -c "$here/fixtures/empty.conf" -f "$shader" -q "$@" &
            pid=$!
            sleep 1
            if kill -0 "$pid" 2>/dev/null; then
                kill -TERM "$pid"
                wait "$pid"; code=$?
            else
                wait "$pid"; code=$?
            fi
            expect_code "$label" 0 "$code"
        }
        render "renders under X" "$root/shaders/test/test-solid-color.frag"
        render "renders a GLES Shadertoy shader under X" "$here/fixtures/gles.frag"
        render "renders an animated shader with dynamic scaling under X" "$here/fixtures/animated.frag" -D on -F 10

        # Exit leaves a retained pixmap that both root properties point at.
        "$bin" -c "$here/fixtures/empty.conf" -f "$root/shaders/test/test-solid-color.frag" >"$tmp/still.log" 2>&1 &
        pid=$!; track "$pid"
        wait_log "$tmp/still.log" "shader" 1
        sleep 0.4
        live=$(prop_val _XROOTPMAP_ID)
        kill_term "$pid"
        code=$?
        expect_code "static render exits 0" 0 "$code"
        p1=$(prop_val _XROOTPMAP_ID)
        p2=$(prop_val ESETROOT_PMAP_ID)
        expect_eq "retained root pixmap properties match" "$p1" "$p2"
        case "$p1" in
            0x*)
                if [ "$p1" != "$live" ]; then pass "retained root pixmap is a new pixmap"; else bad "retained root pixmap is a new pixmap" "still $p1"; fi ;;
            *) bad "retained root pixmap is set" "value '$p1'" ;;
        esac

        # Failed reload keeps the old shader; saving and SIGUSR1 both reload a fixed shader.
        cp "$here/fixtures/gles.frag" "$tmp/live.frag"
        "$bin" -c "$here/fixtures/empty.conf" -f "$tmp/live.frag" -F 10 >"$tmp/reload.log" 2>&1 &
        pid=$!; track "$pid"
        wait_log "$tmp/reload.log" "shader" 1
        sleep 0.3
        printf 'this is not glsl\n' > "$tmp/live.frag"
        kill -USR1 "$pid" 2>/dev/null || true
        wait_log "$tmp/reload.log" "reload failed, keeping the previous shader" 1 && pass "failed reload warns" || bad "failed reload warns" "no warning"
        kill -0 "$pid" 2>/dev/null && pass "failed reload keeps running" || bad "failed reload keeps running" "exited"
        cat > "$tmp/live.frag" <<'EOF'
#version 330 core
out vec4 FragColor;
void main() { FragColor = vec4(0.0, 1.0, 0.0, 1.0); }
EOF
        wait_log "$tmp/reload.log" "shader reloaded" 1 && pass "file save reloads shader" || bad "file save reloads shader" "no reload"
        kill -USR1 "$pid" 2>/dev/null || true
        wait_log "$tmp/reload.log" "shader reloaded" 2 && pass "SIGUSR1 reloads shader" || bad "SIGUSR1 reloads shader" "only one reload"
        kill_term "$pid"
        expect_code "reload test exits 0" 0 "$?"

        # xev window covers the 640x480 root and has title MockGame.
        xev -geometry 640x480+0+0 -name MockGame >"$tmp/xev.log" 2>&1 &
        xev_pid=$!; track "$xev_pid"
        i=0; wid=
        while [ "$i" -lt 50 ]; do
            wid=$(DISPLAY=$DISPLAY xwininfo -root -tree 2>/dev/null | awk '/"MockGame"/ {print $1; exit}')
            [ -n "$wid" ] && break
            sleep 0.1; i=$((i + 1))
        done
        [ -n "$wid" ] && pass "test window appeared" || bad "test window appeared" "no MockGame window"

        "$bin" -c "$here/fixtures/empty.conf" -f "$here/fixtures/animated.frag" -F 20 >"$tmp/pause.log" 2>&1 &
        pid=$!; track "$pid"
        wait_log "$tmp/pause.log" "shader" 1
        set_active "$wid"
        set_fullscreen
        wait_log "$tmp/pause.log" "pausing shader" 1 && pass "fullscreen pauses rendering" || bad "fullscreen pauses rendering" "no pause log"
        clear_fullscreen
        wait_log "$tmp/pause.log" "resuming" 1 && pass "leaving fullscreen resumes rendering" || bad "leaving fullscreen resumes rendering" "no resume log"
        clear_active
        kill_term "$pid"
        expect_code "pause test exits 0" 0 "$?"

        # -k exempts the other painted window until its WM_CLASS changes.
        DISPLAY=$DISPLAY xprop -id "$wid" -f WM_CLASS 8s -set WM_CLASS MockGame >/dev/null
        "$bin" -c "$here/fixtures/empty.conf" -f "$here/fixtures/animated.frag" -F 20 -k MockGame >"$tmp/exempt.log" 2>&1 &
        pid=$!; track "$pid"
        wait_log "$tmp/exempt.log" "shader" 1
        set_active "$wid"
        set_fullscreen
        sleep 0.4
        exempt_log=$(cat "$tmp/exempt.log")
        expect_lacks "-k window does not pause" "$exempt_log" "pausing shader"
        DISPLAY=$DISPLAY xprop -id "$wid" -remove WM_CLASS >/dev/null 2>&1 || true
        wait_log "$tmp/exempt.log" "pausing shader" 1 && pass "removing -k class pauses" || bad "removing -k class pauses" "no pause log"
        clear_fullscreen
        wait_log "$tmp/exempt.log" "resuming" 1 && pass "leaving exempt fullscreen resumes" || bad "leaving exempt fullscreen resumes" "no resume log"
        clear_active
        kill_term "$pid"

        # -K stops only the same-display compositor, recognizes unix/:N display aliases, and restarts on exit.
        alt=$DISPLAY
        case "$alt" in :*) alt="unix/$alt" ;; esac
        env DISPLAY="$alt" "$mockbin" 300 &
        same_pid=$!; track "$same_pid"
        env DISPLAY="nowhere:4242" "$mockbin" 300 &
        other_pid=$!; track "$other_pid"
        wait_mocks 2 && pass "mock compositors start" || bad "mock compositors start" "count $(count_mock)"

        "$bin" -c "$here/fixtures/empty.conf" -f "$here/fixtures/animated.frag" -F 20 -C "$mockbin 300" -K MockGame >"$tmp/kill.log" 2>&1 &
        pid=$!; track "$pid"
        wait_log "$tmp/kill.log" "is already running, not starting it" 1 && pass "already-running compositor is left alone" || bad "already-running compositor is left alone" "no skip log"
        set_active "$wid"
        set_fullscreen
        wait_log "$tmp/kill.log" "stopping $mockname" 1 && pass "-K stops compositor" || bad "-K stops compositor" "no stop log"
        wait_log "$tmp/kill.log" "$mockname stopped" 1 || true
        wait_exit "$same_pid" >/dev/null
        if kill -0 "$same_pid" 2>/dev/null; then bad "same-display compositor exits" "still alive"; else pass "same-display compositor exits"; fi
        if kill -0 "$other_pid" 2>/dev/null; then pass "other-display compositor is untouched"; else bad "other-display compositor is untouched" "was signalled"; fi
        wait_mocks 1 && pass "only same-display mock remains" || bad "only same-display mock remains" "count $(count_mock)"
        clear_fullscreen
        wait_log "$tmp/kill.log" "restarting $mockname" 1 && pass "compositor restarts after fullscreen" || bad "compositor restarts after fullscreen" "no restart log"
        wait_mocks 2 && pass "restarted compositor runs" || bad "restarted compositor runs" "count $(count_mock)"
        kill_term "$pid"
        expect_code "-K test exits 0" 0 "$?"
        kill "$other_pid" 2>/dev/null || true
        wait "$other_pid" 2>/dev/null || true
        kill_mocks
        wait_mocks 0 && pass "mock compositors cleaned up" || bad "mock compositors cleaned up" "count $(count_mock)"

        # -B treats a plain class-matching window covering the screen as a compositor-killing fullscreen game.
        "$bin" -c "$here/fixtures/empty.conf" -f "$here/fixtures/animated.frag" -F 20 -C "$mockbin 300" -B MockBorder >"$tmp/borderless.log" 2>&1 &
        pid=$!; track "$pid"
        wait_mocks 1 || true
        set_active "$wid"
        DISPLAY=$DISPLAY xprop -id "$wid" -f WM_CLASS 8s -set WM_CLASS MockBorder >/dev/null
        wait_log "$tmp/borderless.log" "stopping $mockname" 1 && pass "-B stops compositor" || bad "-B stops compositor" "no stop log"
        wait_mocks 0 && pass "borderless compositor stops" || bad "borderless compositor stops" "count $(count_mock)"
        DISPLAY=$DISPLAY xprop -id "$wid" -remove WM_CLASS >/dev/null 2>&1 || true
        wait_log "$tmp/borderless.log" "restarting $mockname" 1 && pass "borderless compositor restarts" || bad "borderless compositor restarts" "no restart log"
        wait_mocks 1 && pass "borderless compositor restarted" || bad "borderless compositor restarted" "count $(count_mock)"
        clear_active
        kill_term "$pid"
        kill_mocks
        wait_mocks 0 || true

        # Optional: resize the isolated screen through RandR if the server supports it (Xvfb's output
        # keeps its mode, so `xrandr --fb` may report an output error while still changing the screen).
        "$bin" -c "$here/fixtures/empty.conf" -f "$here/fixtures/animated.frag" -F 10 >"$tmp/resize.log" 2>&1 &
        pid=$!; track "$pid"
        wait_log "$tmp/resize.log" "shader" 1
        orig=$(DISPLAY=$DISPLAY xdpyinfo 2>/dev/null | awk '/dimensions:/ {print $2; exit}')
        DISPLAY=$DISPLAY xrandr --fb 320x200 >/dev/null 2>&1 || true
        resized=$(DISPLAY=$DISPLAY xdpyinfo 2>/dev/null | awk '/dimensions:/ {print $2; exit}')
        if [ -n "$orig" ] && [ "$resized" = "320x200" ] && [ "$orig" != "$resized" ]; then
            wait_log "$tmp/resize.log" "320x200," 1 && pass "RandR resize recreates surface" || bad "RandR resize recreates surface" "no resize log"
            DISPLAY=$DISPLAY xrandr --fb "$orig" >/dev/null 2>&1 || true
            wait_log "$tmp/resize.log" "$orig," 2 && pass "RandR resize back recreates surface" || bad "RandR resize back recreates surface" "no resize back log"
        else
            printf 'skip RandR resize test (server cannot resize: %s -> %s)\n' "${orig:-?}" "${resized:-?}"
        fi
        kill_term "$pid"
        kill "$xev_pid" 2>/dev/null || true
    else
        printf 'skip X integration tests (no nested Xephyr display could start; parent DISPLAY untouched)\n'
    fi
else
    printf 'skip X integration tests (set CHRYSANTH_TEST_X=1 with a parent DISPLAY for a nested Xephyr)\n'
fi

if [ "$fail" -ne 0 ]; then exit 1; fi
printf 'all tests passed\n'
