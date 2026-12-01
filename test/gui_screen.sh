#!/bin/sh
# gui_screen.sh -- hull-gui's Screen on a desktop, for test/gui_test.sh:
# a running pc of (display local) booting test/key_boot.asm, which reads
# keys by the BIOS until Enter and prints on COM1 what they spelled.
#
#   xvfb-run -a sh test/gui_screen.sh HULL GUI DIR MACHINE CONF RUN.OUT OUT
#
# RUN.OUT is the machine's `hull run` output, where its COM1 lands. Each
# case's outcome is a line of OUT, "ok WHAT" or "FAIL WHAT: why". The
# window runs under `timeout` and is ended by its pid; the machine is
# stopped by the last case.

set -u
hull=$1
gui=$2
dir=$3
machine=$4
conf=$5
run_out=$6
out=$7

: > "$out"
say() { printf '%s\n' "$*" >> "$out"; }
state() { timeout 10 "$hull" ps 2>/dev/null | awk -v m="$machine" '$1 == m { print $NF }'; }

export HOME="$dir/kscr-home" XDG_CONFIG_HOME="$dir/kscr-config" XDG_CURRENT_DESKTOP=
export DBUS_SESSION_BUS_ADDRESS=unix:path=/nonexistent QT_QPA_PLATFORM=xcb HULL_THEME=light
mkdir -p "$HOME" "$XDG_CONFIG_HOME"

(cd "$dir" && exec timeout 240 "$gui" --hull "$hull" --gui --select "$machine" --tab Screen "$conf" \
	> "$dir/kscr-gui.log" 2>&1) &
gui_pid=$!
sleep 5
window=$(xdotool search --sync --limit 1 --name '^hull$' 2>/dev/null)
if [ -z "$window" ]; then
	say "FAIL the window: none named hull appeared"
	kill "$gui_pid" 2>/dev/null
	exit 0
fi
xdotool windowmove "$window" 0 0 windowsize "$window" 900 560
# Its Screen tab shown from the start, the machine selected.
sleep 4

# A click in the screen captures the keyboard; "ab" is the guest's.
# Right Ctrl gives it back, as VirtualBox's host key: "cd" then is not
# the guest's, and Ctrl+P is the manager's again, pausing the machine.
# Whether "ab" got through and "cd" did not is read at Enter, below, so
# a screen that never had the keyboard cannot pass here.
xdotool mousemove 560 330 click 1
sleep 1
xdotool type --delay 120 ab
xdotool key Control_R
sleep 1
xdotool type --delay 120 cd
xdotool key ctrl+p
sleep 3
if [ "$(state)" = paused ]; then
	say "ok Right Ctrl gives the keyboard back to the manager"
else
	say "FAIL Right Ctrl gives the keyboard back to the manager: the machine $(state)"
fi
timeout 10 "$hull" unpause "$machine" > /dev/null 2>&1
sleep 3

# Captured again by a click: Ctrl+P is the guest's, not the manager's
# Pause, which once took it; then "ef" and Enter. The guest spells
# ab, Ctrl+P's control character, ef.
xdotool mousemove 560 330 click 1
sleep 1
xdotool key ctrl+p
xdotool type --delay 120 ef
xdotool key Return
sleep 3
if [ "$(state)" = running ]; then
	say "ok a captured Ctrl+P is not the manager's Pause"
else
	say "FAIL a captured Ctrl+P is not the manager's Pause: the machine $(state)"
fi
if grep -q "typed=ab$(printf '\020')ef" "$run_out"; then
	say "ok the Screen tab's keys reach the guest, and only while captured"
else
	say "FAIL the Screen tab's keys reach the guest, and only while captured: $(grep typed= "$run_out" | cat -v)"
fi

# Detach (Alt+T, Details holding Alt+D; the keyboard given back first):
# the screen in a window of its own, which closes when its machine
# ends, as VirtualBox's does.
xdotool key Control_R
sleep 1
xdotool key alt+t
sleep 3
if xdotool search --name "^$machine -- hull" > /dev/null 2>&1; then
	say "ok Detach shows the screen in a window of its own"
else
	say "FAIL Detach shows the screen in a window of its own"
fi
timeout 30 "$hull" stop "$machine" > /dev/null 2>&1
sleep 4
if xdotool search --name "^$machine -- hull" > /dev/null 2>&1; then
	say "FAIL the screen's window closes when its machine ends"
else
	say "ok the screen's window closes when its machine ends"
fi

kill "$gui_pid" 2> /dev/null
wait "$gui_pid" 2> /dev/null
rm -rf "${dir:?}/kscr-home" "${dir:?}/kscr-config"
rm -f "$dir/kscr-gui.log"
exit 0
