#!/bin/sh
# gui_mouse.sh -- the mouse in hull-gui's Screen on a desktop, for
# test/gui_test.sh, read back from what each guest received:
#
#   xvfb-run -a sh test/gui_mouse.sh HULL GUI DIR OUT PC PC.CONF PC.OUT [VM VM.CONF]
#
# PC is a running pc of (display local) and (pointer ps2) booting
# test/mouse_boot.asm, which prints each PS/2 packet on COM1, in PC.OUT:
# the relative path, the pointer captured by a click. VM, where given, a
# running vm of (display local) whose root has /bin/busybox: the absolute
# path, a virtio tablet, read from the guest's /dev/input. Each case is a
# line of OUT, "ok WHAT" or "FAIL WHAT: why". The window is ended by its
# pid; the machines are the caller's.

set -u
hull=$1
gui=$2
dir=$3
out=$4
pc=$5
pc_conf=$6
pc_out=$7
vm=${8:-}
vm_conf=${9:-}

: > "$out"
say() { printf '%s\n' "$*" >> "$out"; }
packets() { grep -c '^m=' "$pc_out"; }

export HOME="$dir/mouse-home" XDG_CONFIG_HOME="$dir/mouse-config" XDG_CURRENT_DESKTOP=
export DBUS_SESSION_BUS_ADDRESS=unix:path=/nonexistent QT_QPA_PLATFORM=xcb HULL_THEME=light
mkdir -p "$HOME" "$XDG_CONFIG_HOME"

# The window on MACHINE's Screen tab, focused as a window manager would:
# a capture needs the window active, which nothing else makes it here.
gui_pid=
show() {
	[ -n "$gui_pid" ] && kill "$gui_pid" 2> /dev/null && wait "$gui_pid" 2> /dev/null
	(cd "$dir" && exec timeout 240 "$gui" --hull "$hull" --gui --select "$1" --tab Screen "$2" \
		> "$dir/mouse-gui.log" 2>&1) &
	gui_pid=$!
	sleep 5
	window=$(xdotool search --sync --limit 1 --name '^hull$' 2>/dev/null)
	[ -n "$window" ] || return 1
	xdotool windowmove "$window" 0 0 windowsize "$window" 900 560
	xdotool windowfocus --sync "$window"
	sleep 4
}

# Relative: the capturing click is not the guest's, press or release; a
# move of +60, +30 is one packet, X 60 and Y -30 (PS/2 counts up); a
# click its press and release; after Right Ctrl a move is not the
# guest's.
if show "$pc" "$pc_conf"; then
	n0=$(packets)
	xdotool mousemove 560 330 click 1
	sleep 1
	n1=$(packets)
	xdotool mousemove_relative -- 60 30
	sleep 1
	n2=$(packets)
	xdotool click 1
	sleep 1
	n3=$(packets)
	xdotool key Control_R
	sleep 1
	xdotool mousemove_relative -- 40 0
	sleep 1
	n4=$(packets)
	sent=$(grep '^m=' "$pc_out" | tail -n +$((n0 + 1)) | tr -d '\r' | tr '\n' ' ')
	[ "$n1" = "$n0" ] && say "ok the capturing click is not the guest's" ||
		say "FAIL the capturing click is not the guest's: $sent"
	[ "$((n2 - n1))" = 1 ] && printf '%s' "$sent" | grep -q '^m=283ce2 ' &&
		say "ok a captured move reaches the guest as its delta" ||
		say "FAIL a captured move reaches the guest as its delta: $sent"
	[ "$((n3 - n2))" = 2 ] && printf '%s' "$sent" | grep -q ' m=090000 m=080000 ' &&
		say "ok a captured click is the guest's press and release" ||
		say "FAIL a captured click is the guest's press and release: $sent"
	[ "$n4" = "$n3" ] && say "ok after Right Ctrl the pointer is not the guest's" ||
		say "FAIL after Right Ctrl the pointer is not the guest's: $sent"
else
	say "FAIL the window: none named hull appeared"
fi

# Absolute: a tablet's position follows the pointer, no capture, and its
# click is the guest's. Two points across the screen, read back as
# EV_ABS events (type 3, ABS_X 0, ABS_Y 1, 0 to 32767) and BTN_LEFT
# (type 1, code 272): the second further right and lower than the first.
if [ -n "$vm" ]; then
	node=$(timeout 20 "$hull" exec "$vm" /bin/busybox cat /proc/bus/input/devices 2>/dev/null |
	       awk '/Name="QEMU Virtio Tablet"/ { t = 1 } t && /Handlers=/ { for (i = 1; i <= NF; i++)
	            if ($i ~ /^event/) { print $i; exit } }' | sed 's/^Handlers=//')
	if [ -z "$node" ]; then
		say "FAIL the vm's tablet: no QEMU Virtio Tablet in its /proc/bus/input/devices"
	else
		(timeout 60 "$hull" exec "$vm" /bin/sh -c "/bin/busybox cat /dev/input/$node > /tmp/events" \
			> /dev/null 2>&1 &)
		if show "$vm" "$vm_conf"; then
			xdotool mousemove 300 200
			sleep 1
			xdotool mousemove 800 500
			sleep 1
			xdotool click 1
			sleep 1
			# The wheel: two notches up, one down -- REL_WHEEL (type 2,
			# code 8) +1 twice and -1, the value's high word 65535.
			xdotool click 4
			sleep 0.3
			xdotool click 4
			sleep 0.3
			xdotool click 5
			sleep 1
			events=$(timeout 20 "$hull" exec "$vm" /bin/busybox od -An -tu2 -w24 /tmp/events 2>/dev/null)
			xs=$(printf '%s\n' "$events" | awk '$9 == 3 && $10 == 0 { print $11 }' | tr '\n' ' ')
			ys=$(printf '%s\n' "$events" | awk '$9 == 3 && $10 == 1 { print $11 }' | tr '\n' ' ')
			set -- $xs
			x1=${1:-0}; shift $(($# > 0 ? $# - 1 : 0)); x2=${1:-0}
			set -- $ys
			y1=${1:-0}; shift $(($# > 0 ? $# - 1 : 0)); y2=${1:-0}
			if [ "$x1" -gt 0 ] && [ "$x2" -gt "$x1" ] && [ "$y2" -gt "$y1" ] && [ "$x2" -le 32767 ]; then
				say "ok a tablet's position follows the pointer"
			else
				say "FAIL a tablet's position follows the pointer: x $xs, y $ys"
			fi
			if printf '%s\n' "$events" | awk '$9 == 1 && $10 == 272 && $11 == 1 { p = 1 }
			   $9 == 1 && $10 == 272 && $11 == 0 && p { r = 1 } END { exit !r }'; then
				say "ok a tablet's click is the guest's"
			else
				say "FAIL a tablet's click is the guest's"
			fi
			up=$(printf '%s\n' "$events" | awk '$9 == 2 && $10 == 8 && $11 == 1 && $12 == 0' | wc -l)
			down=$(printf '%s\n' "$events" | awk '$9 == 2 && $10 == 8 && $11 == 65535 && $12 == 65535' | wc -l)
			if [ "$up" = 2 ] && [ "$down" = 1 ]; then
				say "ok the wheel reaches the guest, each notch its way"
			else
				say "FAIL the wheel reaches the guest, each notch its way: up $up, down $down"
			fi
		else
			say "FAIL the window on the vm: none named hull appeared"
		fi
	fi
fi

[ -n "$gui_pid" ] && kill "$gui_pid" 2> /dev/null && wait "$gui_pid" 2> /dev/null
rm -rf "${dir:?}/mouse-home" "${dir:?}/mouse-config"
rm -f "$dir/mouse-gui.log"
exit 0
