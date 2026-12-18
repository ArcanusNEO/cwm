#!/bin/sh
set -eu

cleanup() {
	if [ -n "${wm:-}" ]; then
		kill -KILL "$wm" 2>/dev/null || :
		wait "$wm" 2>/dev/null || :
	fi
	if [ -n "${server:-}" ]; then
		kill "$server" 2>/dev/null || :
		wait "$server" 2>/dev/null || :
	fi
	rm -rf "$dir"
}

dir=$(mktemp -d "${TMPDIR:-/tmp}/cwm.XXXXXXXX")
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
mkfifo "$dir/display"
Xvfb -displayfd 3 -nolisten tcp -screen 0 800x600x24 -screen 1 1024x768x24 \
    3>"$dir/display" 2>"$dir/log" &
server=$!
read -r number <"$dir/display" || { cat "$dir/log" >&2; exit 1; }
export DISPLAY=:$number
cat >"$dir/cwmrc" <<EOF
ignore "panel"
borderwidth 3
color urgencyborder "#ff0000"
bind-key F1 window-htile
bind-key F2 window-snap-center
bind-key F3 window-vtile
bind-key F4 window-cycle
bind-key S-F4 window-rcycle
bind-key F5 group-last
bind-key F6 window-group
bind-key S-F6 window-group
bind-key F7 window-movetogroup-2
EOF
./cwm -c "$dir/cwmrc" &
wm=$!
./tests/x11 "$wm" "$dir/cwmrc"
kill -0 "$wm"
