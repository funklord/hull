#!/bin/sh
# gui_desktop.sh -- hull-gui on a desktop, for test/gui_test.sh: the paths
# qtty never takes, driven on the X server xvfb-run gives it by xdotool's
# mouse and keys, each read back from the CLI or a file.
#
#   xvfb-run -a sh test/gui_desktop.sh HULL GUI DIR MACHINE CONF OUT
#
# DIR holds CONF, a chroot machine named MACHINE that runs for a while.
# Each case's outcome is a line of OUT, "ok WHAT" or "FAIL WHAT: why",
# which the caller counts. The window runs under `timeout`, is ended by
# its pid at the end, and the machine stopped; xvfb-run ends the server.

set -u
hull=$1
gui=$2
dir=$3
machine=$4
conf=$5
out=$6

: > "$out"
say() { printf '%s\n' "$*" >> "$out"; }
# within SECONDS COMMAND...: COMMAND run every half second until it
# succeeds or SECONDS pass, its status the last run's. A case waits for
# its outcome this way rather than a fixed time, which a loaded machine
# outran.
within() {
	limit=$(($1 * 2))
	shift
	tries=0
	until "$@"; do
		tries=$((tries + 1))
		[ "$tries" -ge "$limit" ] && return 1
		sleep 0.5
	done
}
paused() { timeout 10 "$hull" ps 2> /dev/null | grep -q "^$machine .*paused"; }

# A desktop of the case's own: its home, its list, its runtime as the
# caller's (the core it lists from), no desktop named so that Qt hands a
# file to xdg-open, no session bus of anybody's, and a terminal and an
# xdg-open that record what they are given rather than open anything.
export HOME="$dir/dsk-home" XDG_CONFIG_HOME="$dir/dsk-config" XDG_CURRENT_DESKTOP=
export DBUS_SESSION_BUS_ADDRESS=unix:path=/nonexistent QT_QPA_PLATFORM=xcb HULL_THEME=light
mkdir -p "$HOME" "$XDG_CONFIG_HOME" "$dir/dsk-bin"
printf '#!/bin/sh\nprintf "%%s\\n" "$@" > "%s/dsk-terminal"\n' "$dir" > "$dir/dsk-bin/term"
printf '#!/bin/sh\nprintf "%%s\\n" "$@" > "%s/dsk-opened"\n' "$dir" > "$dir/dsk-bin/xdg-open"
chmod +x "$dir/dsk-bin/term" "$dir/dsk-bin/xdg-open"
export TERMINAL="$dir/dsk-bin/term" PATH="$dir/dsk-bin:$PATH"
rm -f "$dir/dsk-terminal" "$dir/dsk-opened"

(cd "$dir" && exec timeout 240 "$gui" --hull "$hull" --gui "$conf" > "$dir/dsk-gui.log" 2>&1) &
gui_pid=$!
sleep 5
window=$(xdotool search --sync --limit 1 --name '^hull$' 2>/dev/null)
if [ -z "$window" ]; then
	say "FAIL the window: none named hull appeared"
	kill "$gui_pid" 2>/dev/null
	exit 0
fi
xdotool windowmove "$window" 0 0 windowsize "$window" 900 560

# The machine's row -- the list's only one, selected as the window
# opens -- where the list draws its selection: a picture of the
# list's column, the rows whose pixels are the highlight's blue. Found,
# not assumed, so a font of another height moves nothing.
row_y() {
	import -display "$DISPLAY" -window root "$dir/dsk-shot.png" 2> /dev/null
	python3 -I -c '
import sys
from PIL import Image
image = Image.open(sys.argv[1]).convert("RGB")
rows = [y for y in range(80, 520)
        if sum(1 for x in range(4, 200)
               if (lambda p: p[2] > 140 and p[2] > p[0] + 60)(image.getpixel((x, y)))) > 120]
print(rows[len(rows) // 2] if rows else "")' "$dir/dsk-shot.png"
}
y=$(row_y)
if [ -z "$y" ]; then
	say "FAIL the row: no selected row found in the list"
	kill "$gui_pid" 2>/dev/null
	exit 0
fi

# A double-click on the row starts its machine, as VirtualBox's does.
xdotool mousemove 60 "$y" click --repeat 2 --delay 80 1
tries=0
until timeout 10 "$hull" ps 2>/dev/null | grep -q "^$machine .*running" || [ "$tries" -ge 20 ]; do
	tries=$((tries + 1))
	sleep 0.5
done
if timeout 10 "$hull" ps 2>/dev/null | grep -q "^$machine .*running"; then
	say "ok a double-click starts the machine"
else
	say "FAIL a double-click starts the machine: $(timeout 10 "$hull" ps 2>&1 | tr '\n' ' ')"
fi
sleep 2

# A right-click opens the list's menu on the row; Down past Stop and
# Power Off to Pause, Enter, and the core holds it paused.
xdotool mousemove 60 "$y" click 3
sleep 1
xdotool key Down Down Down Return
if within 15 paused; then
	say "ok the right-click menu pauses the machine"
else
	say "FAIL the right-click menu pauses the machine: $(timeout 10 "$hull" ps 2>&1 | tr '\n' ' ')"
fi
timeout 10 "$hull" unpause "$machine" > /dev/null 2>&1
# The window sees it running at its next refresh, two seconds apart;
# Terminal is offered for a running machine only.
sleep 4

# Terminal (F7) starts $TERMINAL with hull exec -t in the machine.
xdotool mousemove 60 "$y" click 1 key F7
if within 15 grep -q -- "exec -t" "$dir/dsk-terminal" 2> /dev/null &&
   grep -qx -- "$machine" "$dir/dsk-terminal"; then
	say "ok Terminal starts \$TERMINAL with hull exec -t"
else
	say "FAIL Terminal starts \$TERMINAL with hull exec -t: $(cat "$dir/dsk-terminal" 2>&1 | tr '\n' ' ')"
fi

# Edit hull.conf (F4) hands the file to the desktop, xdg-open here.
xdotool key F4
if within 15 grep -q -- "$conf" "$dir/dsk-opened" 2> /dev/null; then
	say "ok Edit hands hull.conf to the desktop"
else
	say "FAIL Edit hands hull.conf to the desktop: $(cat "$dir/dsk-opened" 2>&1)"
fi

# Add (Ctrl+O): the desktop's file dialog, the path typed into it and
# Enter; the file is then in the saved list.
printf '(machine (hostname "%s-added") (source "dir:./rootfs"))\n' "$machine" > "$dir/dsk-added.conf"
xdotool key ctrl+o
# The dialog itself waited for, not a fixed time: on a loaded machine it
# took longer than 2 s to open, and the path went to the main window.
# Mapped is not yet focused, so it is given the focus before the keys.
dialog=$(timeout 30 xdotool search --sync --limit 1 --onlyvisible --name '^Add Machine$' 2> /dev/null)
[ -n "$dialog" ] && timeout 10 xdotool windowfocus --sync "$dialog" > /dev/null 2>&1
sleep 0.5
xdotool type --delay 20 "$dir/dsk-added.conf"
xdotool key Return
if within 15 grep -q 'dsk-added.conf' "$XDG_CONFIG_HOME/hull/hull-gui.conf" 2> /dev/null; then
	say "ok Add takes a file from the desktop's file dialog"
else
	# What was on the screen, which says where the keys went.
	shown=$(xdotool search --onlyvisible --name . 2> /dev/null | while read -r w; do
		printf '[%s] ' "$(xdotool getwindowname "$w" 2> /dev/null)"
	done)
	say "FAIL Add takes a file from the desktop's file dialog: $(tr '\n' ' ' < "$XDG_CONFIG_HOME/hull/hull-gui.conf" 2>&1); windows: $shown"
fi

timeout 30 "$hull" stop "$machine" > /dev/null 2>&1
kill "$gui_pid" 2> /dev/null
wait "$gui_pid" 2> /dev/null
# The home stays: the double-click's run started the core with it, and
# the core keeps its starter's environment, its machines' disks cached
# under that home's .cache -- removed, the next pc's cache could not be
# made. gui_test.sh removes it at its end.
rm -rf "${dir:?}/dsk-config" "${dir:?}/dsk-bin"
rm -f "$dir/dsk-terminal" "$dir/dsk-opened" "$dir/dsk-shot.png" "$dir/dsk-added.conf" \
	"$dir/dsk-gui.log"
exit 0
