#!/bin/sh
# android_test.sh -- the mobile class (project.md section 5.4): an Android
# phone run by the emulator of the user's own SDK. Not part of `make
# check`, which needs no SDK: `make check-android` runs it, and says so
# and passes where there is no SDK or no image to run. Its arguments are
# build/hull, hull-gui and test/phone_probe.java's dex, the last two empty
# where they are not built. It writes only under $BUILD_DIR/test/android, removed at its
# start and left on failure; every run is under `timeout`, and the core is
# the test's own, whose idle clock is a second.

set -u

hull=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
gui=
[ -n "${2:-}" ] && gui=$(cd "$(dirname "$2")" && pwd)/$(basename "$2")
probe=
[ -n "${3:-}" ] && probe=$(cd "$(dirname "$3")" && pwd)/$(basename "$3")
dir=${BUILD_DIR:?}/test/android
case $dir in
*/test/android) ;;
*) printf 'android: refusing to clear %s\n' "$dir"; exit 1 ;;
esac
rm -rf "$dir"
mkdir -p "$dir/run"
chmod 700 "$dir/run"
root=$(cd "$dir" && pwd)
XDG_RUNTIME_DIR=$root/run
HULL_CORE_IDLE=1
export XDG_RUNTIME_DIR HULL_CORE_IDLE
unset DISPLAY

cases=0
failures=0
fail() {
	failures=$((failures + 1))
	printf 'FAIL: %s\n' "$1"
	printf '%s\n' "$2" | sed 's/^/    /'
}
# says NAME OUT WORD: OUT holds WORD.
says() {
	cases=$((cases + 1))
	printf '%s\n' "$2" | grep -qF -- "$3" || fail "$1" "$2"
}
status() {
	cases=$((cases + 1))
	[ "$2" = "$3" ] || fail "$1: exited $2, wanted $3" "$4"
}

# The SDK the engine finds, and an x86_64 image in it: the user's own
# first, then the one `hull android fetch` keeps.
sdk=
for try in "${ANDROID_SDK_ROOT:-}" "${ANDROID_HOME:-}" "$HOME/Android/Sdk" \
	"${XDG_CACHE_HOME:-$HOME/.cache}/hull/android-sdk"; do
	if [ -n "$try" ] && [ -x "$try/emulator/emulator" ]; then
		sdk=$try
		break
	fi
done
image=
if [ -n "$sdk" ]; then
	for d in "$sdk"/system-images/android-*/google_apis/x86_64; do
		[ -d "$d" ] && image=$d
	done
fi
if [ -z "$sdk" ] || [ -z "$image" ] || [ ! -w /dev/kvm ]; then
	printf 'android: no SDK with an emulator, no x86_64 Google APIs image, or no /dev/kvm: not tried\n'
	exit 0
fi
api=$(basename "$(dirname "$(dirname "$image")")" | sed 's/^android-//')
source="android:$api/google_apis/x86_64"

# The machine's directories and the emulator's processes, counted, so a
# case can say nothing was left: the engine's directory under the run's
# runtime dir, and an emulator whose AVD home is in it.
leftovers() {
	n=$(find "$root/run/hull" -maxdepth 1 -name 'android-*' 2>/dev/null | wc -l)
	for p in $(pgrep -f 'qemu-system-x86_64-headless|emulator/emulator|adb.*fork-server' 2>/dev/null); do
		tr '\0' '\n' < "/proc/$p/environ" 2>/dev/null | grep -q "^ANDROID_AVD_HOME=$root/" &&
			n=$((n + 1))
	done
	printf '%s\n' "$n"
}

cd "$root" || exit 1

# The plan: the class, its engine, the source of the user's SDK.
printf '(machine (backend mobile) (source "%s") (memory "3G") (command "true"))\n' "$source" \
	> "$root/plan.conf"
out=$(timeout 60 "$hull" plan --explain -f plan.conf 2>&1)
says "the plan is the emulator's" "$out" 'machine on android-emulator (mobile): ok'
says "the source is the SDK's image" "$out" 'source.android.overlay: native'

# The GPU: auto written in where left out; host and software each the
# emulator's own; a word of no such choice refused at the spec.
says "the plan writes the GPU's default in" "$(timeout 60 "$hull" plan --resolved -f plan.conf 2>&1)" '(mobile (gpu auto))'
printf '(machine (backend mobile) (source "%s") (tuning (mobile (gpu host))) (command "true"))\n' "$source" \
	> "$root/gpu.conf"
says "gpu host is native" "$(timeout 60 "$hull" plan --explain -f gpu.conf 2>&1)" 'mobile.gpu.host: native'
says "gpu host with no X display is refused at start, saying why" \
	"$(env -u DISPLAY timeout 60 "$hull" run -f gpu.conf 2>&1)" '(gpu host) renders through an X display'
printf '(machine (backend mobile) (source "%s") (tuning (mobile (gpu quantum))) (command "true"))\n' "$source" \
	> "$root/badgpu.conf"
says "a GPU of no such kind is refused" "$(timeout 60 "$hull" plan -f badgpu.conf 2>&1)" 'gpu'

# A run: Android boots, the command's output is the run's, its exit status
# the run's end; env and workdir reach the shell.
# Volumes are copies: ./vol pushed in and, rw, pulled back with what the
# command wrote; ./ro pushed in and not pulled back.
mkdir -p "$root/vol" "$root/ro"
echo pushed-in > "$root/vol/in.txt"
echo read-only > "$root/ro/in.txt"
printf '%s\n' "(machine (backend mobile) (source \"$source\") (memory \"3G\")" \
	'  (workdir "/data/local/tmp") (env (GREETING "hello from"))' \
	'  (volumes (volume (host "./vol") (guest "/data/local/tmp/vol"))' \
	'           (volume (host "./ro") (guest "/data/local/tmp/ro") (mode ro)))' \
	'  (command "sh" "-c" "echo $GREETING $(getprop ro.product.model) in $(pwd); cat vol/in.txt; echo written > vol/out.txt; echo nope > ro/out.txt; echo err >&2; dumpsys connectivity | grep -m1 Active.default.network; exit 7"))' \
	> "$root/run.conf"
out=$(timeout 900 "$hull" run -f run.conf 2> "$root/run.err")
code=$?
status "a phone's command ends the run with its status" "$code" 7 "$out $(cat "$root/run.err")"
says "its stdout is the run's, env and workdir reaching the shell" "$out" \
	'hello from sdk_gphone64_x86_64 in /data/local/tmp'
cases=$((cases + 1))
printf '%s\n' "$out" | grep -q '^Active default network: [0-9]' ||
	fail "a phone's command ran before the phone had a network" "$out"
says "its stderr is the run's stderr" "$(cat "$root/run.err")" 'err'
says "a volume is pushed into the phone" "$out" 'pushed-in'
says "a rw volume comes back with what the phone wrote" "$(cat "$root/vol/out.txt" 2>&1)" 'written'
cases=$((cases + 1))
[ ! -e "$root/ro/out.txt" ] || fail "a ro volume was pulled back" "$(ls "$root/ro")"
cases=$((cases + 1))
[ "$(leftovers)" = 0 ] || fail "the run left its directory or emulator" "$(ls "$root/run/hull")"

# A port: TCP at the machine's address, relayed into the phone. The
# phone's command listens on 7000 with toybox's nc and says a word to
# whoever connects; the test connects to 7070 at the address hull ps
# gives, retrying until the phone has booted and listens.
printf '%s\n' "(machine (backend mobile) (source \"$source\") (memory \"3G\")" \
	'  (ports (port (host 7070) (guest 7000)))' \
	'  (command "sh" "-c" "echo phone-says-hello | nc -l -p 7000"))' > "$root/port.conf"
timeout 900 "$hull" run -f port.conf > "$root/port.out" 2>&1 &
port_run=$!
heard=
tries=0
while [ -z "$heard" ] && [ "$tries" -lt 150 ]; do
	address=$(timeout 10 "$hull" ps 2>/dev/null | awk '/android-emulator/ { print $2; exit }')
	[ -n "$address" ] && heard=$(timeout 5 python3 -I -c 'import socket, sys
s = socket.create_connection((sys.argv[1], 7070), timeout=3)
print(s.recv(100).decode(errors="replace").strip())' "$address" 2> /dev/null)
	tries=$((tries + 1))
	sleep 2
done
says "a port at the machine's address reaches the phone" "$heard" 'phone-says-hello'
wait "$port_run" 2> /dev/null
cases=$((cases + 1))
[ "$(leftovers)" = 0 ] || fail "the port's run left its directory or emulator" "$(ls "$root/run/hull")"
printf '(machine (backend mobile) (source "%s") (ports (port (host 7071) (guest 53) (proto udp))) (command "true"))\n' \
	"$source" > "$root/udp.conf"
says "a UDP port is refused, saying why" "$(timeout 60 "$hull" run -f udp.conf 2>&1)" 'adb forwards no UDP'

# A phone with no command runs until it is stopped.
printf '(machine (backend mobile) (source "%s") (memory "3G") (ports (port (host 7072) (guest 7072))))\n' "$source" \
	> "$root/keep.conf"
timeout 1500 "$hull" run -f keep.conf > "$root/keep.out" 2>&1 &
keep=$!
tries=0
until timeout 10 "$hull" ps 2>/dev/null | grep -q 'running' || [ "$tries" -ge 60 ]; do
	tries=$((tries + 1))
	sleep 1
done
out=$(timeout 10 "$hull" ps 2>&1)
says "a phone with no command is held running" "$out" 'android-emulator'
id=$(printf '%s\n' "$out" | awk '/android-emulator/ { print $1; exit }')
# Once Android has booted, `hull exec` reaches it by adb shell: a
# command's output and status, its stdin, a touch; and `emu ...` the
# emulator's console, read back from Android itself.
# A minute on an idle host; on a loaded one 142 s were measured, and every
# case below failed as not booted.
tries=0
until timeout 20 "$hull" exec "$id" -- getprop sys.boot_completed 2>/dev/null | grep -q 1 ||
      [ "$tries" -ge 240 ]; do
	tries=$((tries + 1))
	sleep 2
done
out=$(timeout 30 "$hull" exec "$id" -- getprop ro.product.model 2>&1)
says "hull exec runs a command in the phone" "$out" 'sdk_gphone64_x86_64'
timeout 30 "$hull" exec "$id" -- sh -c 'exit 3' > /dev/null 2>&1
status "hull exec ends with the phone's command's status" "$?" 3 ""
out=$(printf 'piped in\n' | timeout 30 "$hull" exec "$id" -- cat 2>&1)
says "hull exec gives the command its stdin" "$out" 'piped in'
# This phone's (memory "3G") is the device's, and with no (cpus ...) it
# has a current phone's 4 cores (MemTotal a little under, rounded).
out=$(timeout 30 "$hull" exec "$id" -- sh -c 'echo "mem=$(awk "/MemTotal/ { print int(\$2 / 1048576 + 0.5) }" /proc/meminfo) cores=$(nproc)"' 2>&1)
says "a phone has the memory it is given, and 4 cores by default" "$out" 'mem=3 cores=4'
# An app in and out through hull exec alone, as hull-gui's Install App
# streams one: one of the phone's own, small APKs read out byte for byte,
# then installed back over itself by `pm install -S SIZE` from stdin.
apk=/system/app/PacProcessor/PacProcessor.apk
timeout 30 "$hull" exec "$id" -- cat "$apk" > "$root/app.apk" 2> /dev/null
says "an APK comes out of the phone byte for byte" \
	"$(timeout 30 "$hull" exec "$id" -- sha256sum "$apk" 2>&1)" "$(sha256sum < "$root/app.apk" | cut -c1-64)  $apk"
says "and goes back in by pm install from stdin" \
	"$(timeout 120 "$hull" exec "$id" -- pm install -r -g -S "$(stat -c %s "$root/app.apk")" < "$root/app.apk" 2>&1)" \
	'Success'
# hull commit of a phone refused for what it is, not as an exec of
# nothing.
says "hull commit of a phone says why it cannot" \
	"$(timeout 30 "$hull" commit "$id" test/phone 2>&1)" "whose system, its images, is no tree of hull's to commit"
# Its screen as a PNG by hull screenshot, the phone's own screencap.
timeout 60 "$hull" screenshot "$id" "$root/shot.png" > /dev/null 2>&1
status "hull screenshot takes a phone's screen" "$?" 0 ""
says "a PNG of the phone's screen" "$(file "$root/shot.png" 2>&1)" 'PNG image data, 1080 x 2400'
timeout 60 "$hull" screenshot "$id" - > "$root/shot-out.png" 2> "$root/shot-out.err"
says "and to stdout, for -" "$(file "$root/shot-out.png" 2>&1)" 'PNG image data, 1080 x 2400'
cases=$((cases + 1))
[ -s "$root/shot-out.err" ] && fail "a screenshot to stdout says nothing beside it" "$(cat "$root/shot-out.err")"
# With a terminal, `hull exec -t` and `hull ssh`'s shell: the phone's
# own, adb's -t, of the size of the terminal hull was run in (Goal 7).
if command -v script > /dev/null; then
	out=$(timeout 30 script -qc "stty cols 91 rows 33; '$hull' exec -t '$id' -- sh -c 'tty; stty size'" \
		/dev/null < /dev/null 2>&1 | tr -d '\r')
	says "hull exec -t gives the phone's command a terminal" "$out" '/dev/pts/'
	says "of the terminal's size" "$out" '33 91'
fi
# adb's door (Goal 7): the phone's adb at its address, port 5555, for
# any adb by `adb connect` -- a server of the test's own here, as a
# project's `make android-install ANDROID_SERIAL=ADDRESS:5555` reaches it.
address=$(timeout 10 "$hull" ps 2>/dev/null | awk '/android-emulator/ { print $2; exit }')
door_adb="env ANDROID_ADB_SERVER_PORT=5698 HOME=$root/door-home $sdk/platform-tools/adb"
mkdir -p "$root/door-home"
out=$($door_adb connect "$address:5555" 2>&1)
says "adb connects to the phone's door" "$out" "connected to $address:5555"
out=$(timeout 30 $door_adb -s "$address:5555" shell getprop ro.product.model 2>&1)
says "and reaches the phone by it" "$out" 'sdk_gphone64_x86_64'
$door_adb kill-server > /dev/null 2>&1
# A real phone (section 5.4), this one standing in for it: named by adb's
# name for it, reached by the user's own adb, here a server and a HOME of
# the test's, on a core of its own. Its command's output and end; held
# for one machine; and the phone left as it was, the command ended in it
# when the run is stopped, no file of hull's and no forward of adb's.
mkdir -p "$root/device-run"
chmod 700 "$root/device-run"
on_device() {
	env XDG_RUNTIME_DIR="$root/device-run" HOME="$root/door-home" ANDROID_ADB_SERVER_PORT=5698 \
		ANDROID_SDK_ROOT="$sdk" PATH="$sdk/platform-tools:$PATH" "$@"
}
phone="(source \"phone:$address:5555\") (backend mobile)"
printf '(machine %s (mutable direct) (env (GREETING "to a phone")) (command "sh" "-c" "echo $GREETING; exit 6"))\n' \
	"$phone" > "$root/device.conf"
out=$(on_device timeout 60 "$hull" run -f device.conf 2>&1)
status "a command on a phone by its serial" "$?" 6 "$out"
says "its output the run's" "$out" 'to a phone'
printf '(machine %s (command "true"))\n' "$phone" > "$root/device-over.conf"
says "a real phone is not thrown away" "$(on_device timeout 60 "$hull" run -f device-over.conf 2>&1)" \
	'a real phone keeps what is done to it'
# One file for both: an emulated phone's, given the phone by --phone, the
# emulated one's shape left out and said; and none to give it to, refused.
printf '%s\n' "(machine (source \"$source\") (backend android-emulator) (memory \"3G\")" \
	'  (tuning (mobile (width 1768) (height 2208) (density 420)))' \
	'  (command "sh" "-c" "echo on $(getprop ro.product.model); exit 7"))' > "$root/device-both.conf"
out=$(on_device timeout 60 "$hull" run -f device-both.conf --phone "$address:5555" 2>&1)
status "an emulated phone's file on a phone, by --phone" "$?" 7 "$out"
says "its output the run's" "$out" 'on sdk_gphone64_x86_64'
says "the emulated shape left out, and said" "$out" 'which has its own: memory, tuning not used'
printf '(machine (source "dir:.") (command "true"))\n' > "$root/device-nophone.conf"
says "--phone on a file with no phone" \
	"$(on_device timeout 60 "$hull" run -f device-nophone.conf --phone "$address:5555" 2>&1)" \
	'the file has no phone'
printf '(machine (source "phone:NOTHERE") (backend mobile) (mutable direct) (command "true"))\n' \
	> "$root/device-none.conf"
says "one that is not there, saying what is" \
	"$(on_device timeout 60 "$hull" run -f device-none.conf 2>&1)" 'adb has no phone NOTHERE'
printf '(machine %s (mutable direct) (hostname "held") %s %s)\n' "$phone" '(ports (port (host 8099) (guest 8099)))' \
	'(command "sh" "-c" "toybox nc -L -p 8099 echo from-the-phone & sleep 3111")' > "$root/device-held.conf"
on_device timeout 200 "$hull" run -f device-held.conf > "$root/device-held.out" 2>&1 &
held=$!
tries=0
until on_device timeout 20 "$hull" exec held -- true 2> /dev/null || [ "$tries" -ge 30 ]; do
	tries=$((tries + 1))
	sleep 1
done
says "a second machine is refused it" "$(on_device timeout 60 "$hull" run -f device.conf 2>&1)" \
	'another machine has this phone'
# The same phone by another name, as one on a cable and on the network has
# two: its address as one number.
number=$(python3 -I -c 'import ipaddress, sys; print(int(ipaddress.ip_address(sys.argv[1])))' "$address")
sed "s/phone:$address:/phone:$number:/" "$root/device.conf" > "$root/device-alias.conf"
says "nor by another name of the phone's" "$(on_device timeout 60 "$hull" run -f device-alias.conf 2>&1)" \
	'another machine has this phone'
out=$(on_device timeout 10 "$hull" ps 2>/dev/null | awk '$1 == "held" { print $2; exit }')
says "a port of the phone at the machine's address" \
	"$(timeout 20 python3 -c '
import socket, sys, time
for _ in range(15):
    try:
        s = socket.create_connection((sys.argv[1], 8099), 2)
        s.settimeout(5)
        print(s.recv(100).decode())
        break
    except OSError:
        time.sleep(1)' "$out" 2>&1)" 'from-the-phone'
# Its screen in hull-gui's Screen tab: no frame of it is here, so its own
# pictures, asked for while the tab shows it.
if [ -n "$gui" ] && command -v xvfb-run > /dev/null && command -v xdotool > /dev/null &&
   command -v import > /dev/null && python3 -I -c 'import PIL' 2> /dev/null; then
	mkdir -p "$root/gui-home" "$root/gui-config"
	cat > "$root/device-gui.sh" <<'GUI'
#!/bin/sh
gui=$1 hull=$2 root=$3
cd "$root" || exit 1
XDG_CONFIG_HOME=$root/gui-config QT_QPA_PLATFORM=xcb \
	timeout 120 "$gui" --hull "$hull" --gui --select held --tab Screen > "$root/device-gui.log" 2>&1 &
pid=$!
w=$(xdotool search --sync --limit 1 --name '^hull$')
xdotool windowmove "$w" 0 0 windowsize "$w" 900 560
sleep 25
import -window root "$root/device-tab.png"
kill "$pid"
GUI
	timeout 30 "$hull" exec "$id" -- input keyevent KEYCODE_HOME > /dev/null 2>&1
	on_device timeout 150 xvfb-run -a -s '-screen 0 1280x900x24' sh "$root/device-gui.sh" "$gui" "$hull" "$root" \
		> /dev/null 2>&1
	lit=$(python3 -I -c 'import sys
from PIL import Image
im = Image.open(sys.argv[1]).convert("L").crop((480, 145, 650, 535))
print(sum(1 for p in im.getdata() if p > 40))' "$root/device-tab.png" 2>&1)
	cases=$((cases + 1))
	[ "$lit" -gt 5000 ] 2> /dev/null || fail "a real phone's screen in hull-gui's Screen tab (lit pixels: $lit)" \
		"$(cat "$root/device-gui.log")"
fi
on_device timeout 60 "$hull" stop held > /dev/null 2>&1
wait "$held"
out=$(timeout 30 "$hull" exec "$id" -- sh -c 'ls -A /data/local/tmp | grep android-; ps -A -o ARGS | grep -E "[s]leep 3111|[n]c -L"; echo looked' 2>&1)
cases=$((cases + 1))
[ "$out" = looked ] || fail "a stopped run left its command or its file in the phone" "$out"
cases=$((cases + 1))
out=$($door_adb forward --list 2>&1)
[ -z "$out" ] || fail "a stopped run left a forward in the user's adb" "$out"
$door_adb kill-server > /dev/null 2>&1
# A phone for testing is awake and past its swipe lock screen.
out=$(timeout 30 "$hull" exec "$id" -- sh -c \
	'echo "awake=$(settings get global stay_on_while_plugged_in) unlocked=$(locksettings get-disabled) saver=$(settings get secure screensaver_enabled)"' 2>&1)
says "a phone stays awake while plugged in, with no swipe lock screen" "$out" 'awake=7 unlocked=true saver=0'
timeout 30 "$hull" exec "$id" -- input tap 540 1200 > /dev/null 2>&1
status "a touch on the screen, input tap" "$?" 0 ""
# An app's widget on hull's own home screen: listed, drawn at the size asked,
# touched, and the phone's launcher the home again after, one refused too.
if [ -f "$(dirname "$hull")/hull-phone-widget.apk" ]; then
	home() { timeout 60 "$hull" exec "$id" -- cmd package resolve-activity --brief \
		-a android.intent.action.MAIN -c android.intent.category.HOME 2>&1 | tail -1; }
	front() { timeout 60 "$hull" exec "$id" -- dumpsys activity activities 2>&1 |
		sed -n 's/.*topResumedActivity=//p' | head -1; }
	# An image of Google's is set up by an app that is the home till then.
	tries=0
	until launcher=$(home) && case $launcher in *auncher*) true ;; *) false ;; esac || [ "$tries" -ge 60 ]; do
		tries=$((tries + 1))
		sleep 2
	done
	clock=$(timeout 120 "$hull" exec "$id" -- widget 2>&1 | grep 'deskclock/.*DigitalAppWidgetProvider$' | head -1)
	cases=$((cases + 1))
	[ -n "$clock" ] && [ "$(home)" = "$launcher" ] ||
		fail "the widgets listed, the phone's launcher left its home" "clock '$clock', home $(home), was $launcher"
	out=$(timeout 200 "$hull" exec "$id" -- widget "${clock%%/*}" 2>&1)
	status "a widget not named among several is refused" "$?" 1 "$out"
	says "naming them" "$out" 'has several, name one: '
	cases=$((cases + 1))
	[ "$(home)" = "$launcher" ] || fail "a refused widget leaves the phone its launcher" "$(home)"
	# Stopped, as an app never run is: Android's mask over its widget, which
	# takes a touch and opens nothing, is not its widget drawn.
	timeout 60 "$hull" exec "$id" -- am force-stop "${clock%%/*}" > /dev/null 2>&1
	out=$(timeout 200 "$hull" exec "$id" -- widget "$clock" 250x110 2>&1)
	density=$(timeout 60 "$hull" exec "$id" -- wm density 2>&1 | sed -n 's/^Physical density: //p')
	cases=$((cases + 1))
	printf '%s\n' "$out" | awk -v d="${density:-0}" '/^ready / { w = $5 * 160 / d; h = $6 * 160 / d }
		END { exit !(w > 249 && w < 251 && h > 109 && h < 111) }' ||
		fail "a widget stands at the 250x110 dp asked, at $density dpi" "$out"
	at=$(printf '%s\n' "$out" | awk '/^ready / { print int($3 + $5 / 2), int($4 + $6 / 2) }')
	timeout 60 "$hull" exec "$id" -- input tap $at > /dev/null 2>&1
	tries=0
	until front | grep -q "${clock%%/*}" || [ "$tries" -ge 20 ]; do
		tries=$((tries + 1))
		sleep 1
	done
	says "a touch on the widget opens its app" "$(front)" "${clock%%/*}"
	timeout 60 "$hull" exec "$id" -- widget off > /dev/null 2>&1
	cases=$((cases + 1))
	[ "$(home)" = "$launcher" ] || fail "widget off gives the phone its launcher back" "$(home), was $launcher"
fi
# Its CPU asleep, in Android's Doze: the time that ran on is more than the
# time the CPU counted, by what is said; and after it the same system_server
# awake, its Wi-Fi joined again, a port of hull's into it open again.
serve='for g in /sys/fs/cgroup /acct; do echo $$ > $g/cgroup.procs; done 2> /dev/null; setsid nohup toybox nc -s 127.0.0.1 -p 7072 -L echo served > /dev/null 2>&1 < /dev/null &'
timeout 30 "$hull" exec "$id" -- su 0 sh -c "$serve" > /dev/null 2>&1
tries=0
until timeout 30 "$hull" exec "$id" -- ip -br addr show wlan0 2> /dev/null | grep -q ' UP ' || [ "$tries" -ge 40 ]; do
	tries=$((tries + 1))
	sleep 2
done
before=$(timeout 30 "$hull" exec "$id" -- pidof system_server 2>&1)
out=$(timeout 260 "$hull" exec "$id" -- asleep 60 doze 2>&1)
status "a phone put to sleep" "$?" 0 "$out"
slept=$(printf '%s\n' "$out" | sed -n 's/^asleep \([0-9]*\) of [0-9]* s, sleeps: [1-9].*/\1/p')
cases=$((cases + 1))
[ "${slept:-0}" -ge 3 ] || fail "a phone's CPU sleeps, some of 60 s" "$out"
out=$(timeout 30 "$hull" exec "$id" -- sh -c \
	'echo "$(pidof system_server) $(ip -br addr show wlan0 | grep -ow UP) $(dumpsys power | grep -o "mWakefulness=[A-Za-z]*") $(ls /data/local/tmp | grep -c asleep)"' 2>&1)
cases=$((cases + 1))
[ "$out" = "$before UP mWakefulness=Awake 0" ] || fail "a phone after its sleep is as it was" "$out, was $before UP"
served() { timeout 10 python3 -I -c 'import socket, sys
s = socket.create_connection((sys.argv[1], 7072), timeout=5)
print(s.recv(100).decode(errors="replace").strip())' "$address" 2>&1; }
address=$(timeout 10 "$hull" ps 2>/dev/null | awk '/android-emulator/ { print $2; exit }')
says "a port into the phone is open again after its sleep" "$(served)" 'served'
out=$(timeout 30 "$hull" exec "$id" -- asleep soon 2>&1)
says "a sleep of no number of seconds is refused" "$out" 'asleep is `asleep SECONDS`'
timeout 30 "$hull" exec "$id" -- emu power capacity 42 > /dev/null 2>&1
sleep 2
out=$(timeout 30 "$hull" exec "$id" -- dumpsys battery 2>&1)
says "the console's battery level is Android's" "$out" 'level: 42'
timeout 30 "$hull" exec "$id" -- emu sensor set acceleration 0:9.81:0 > /dev/null 2>&1
out=$(timeout 30 "$hull" exec "$id" -- emu sensor get acceleration 2>&1)
says "a sensor set by the console reads back" "$out" 'acceleration = 0:9.81:0'
# Its mobile data: with Wi-Fi off the cellular network is the default one,
# within a minute or two of booting, and reaches the host, 10.0.2.2. gsm data denied
# suspends it as Android sees it and stops its packets, roaming is told as
# roaming, and on brings it back as it was.
mobile() { # STATE WAITS: until the default network is MOBILE and in STATE
	tries=0
	until out=$(timeout 60 "$hull" exec "$id" -- dumpsys connectivity 2>&1) &&
		n=$(printf '%s\n' "$out" | sed -n 's/^Active default network: \([0-9][0-9]*\)$/\1/p' | head -1) &&
		printf '%s\n' "$out" | grep -q "NetworkAgentInfo{network{$n} .*ni{MOBILE.* $1 " || [ "$tries" -ge "$2" ]; do
		tries=$((tries + 1))
		sleep 3
	done
	[ "$tries" -lt "$2" ]
}
timeout 60 "$hull" exec "$id" -- svc wifi disable > /dev/null 2>&1
cases=$((cases + 1))
mobile CONNECTED 100 || fail "with its Wi-Fi off, a phone had no mobile data" \
	"$(printf '%s\n' "$out" | grep -E 'Active default|NetworkAgentInfo\{' | cut -c1-300)"
says "a phone's mobile data reaches the host" \
	"$(timeout 60 "$hull" exec "$id" -- ping -c 1 -W 20 10.0.2.2 2>&1)" '1 received'
timeout 60 "$hull" exec "$id" -- emu gsm data denied > /dev/null 2>&1
cases=$((cases + 1))
mobile SUSPENDED 40 || fail "gsm data denied did not suspend a phone's mobile data" \
	"$(printf '%s\n' "$out" | grep -E 'Active default|NetworkAgentInfo\{' | cut -c1-300)"
says "a phone's suspended mobile data carries nothing" \
	"$(timeout 60 "$hull" exec "$id" -- ping -c 3 -W 5 10.0.2.2 2>&1)" ' 0 received'
timeout 60 "$hull" exec "$id" -- emu gsm data roaming > /dev/null 2>&1
cases=$((cases + 1))
mobile 'CONNECTED ROAMING' 40 || fail "gsm data roaming is not told as roaming" \
	"$(printf '%s\n' "$out" | grep -E 'Active default|NetworkAgentInfo\{' | cut -c1-300)"
says "a phone's mobile data crosses as it roams" \
	"$(timeout 60 "$hull" exec "$id" -- ping -c 1 -W 20 10.0.2.2 2>&1)" '1 received'
timeout 60 "$hull" exec "$id" -- emu gsm data on > /dev/null 2>&1
cases=$((cases + 1))
mobile 'CONNECTED extra.*&NOT_ROAMING&.*' 40 ||
	fail "gsm data on did not bring a phone's mobile data back, at home" \
	"$(printf '%s\n' "$out" | grep -E 'Active default|NetworkAgentInfo\{' | cut -c1-300)"
# And as slow as the console is told: 300 ms more there and back; 1428 bytes
# at 50 kbit/s each way, 228 ms up and as many down; and neither again.
quickest() { # PING'S WORDS: the least of its times, in ms
	timeout 90 "$hull" exec "$id" -- ping -c 5 -W 20 "$@" 10.0.2.2 2>&1 | sed -n 's/^rtt [^=]* = \([0-9]*\)[.].*/\1/p'
}
timeout 60 "$hull" exec "$id" -- emu network delay 300 > /dev/null 2>&1
late=$(quickest)
timeout 60 "$hull" exec "$id" -- emu network delay none > /dev/null 2>&1
timeout 60 "$hull" exec "$id" -- emu network speed 50:50 > /dev/null 2>&1
slow=$(quickest -s 1400)
timeout 60 "$hull" exec "$id" -- emu network speed full > /dev/null 2>&1
quick=$(quickest -s 1400)
cases=$((cases + 1))
[ "${late:-0}" -ge 300 ] && [ "${slow:-0}" -ge 400 ] && [ "${quick:-999}" -lt 200 ] ||
	fail "a phone's network is not as slow as the console was told" \
	"a ping of 300 ms more: ${late:-none}; of 1400 bytes at 50 kbit/s: ${slow:-none}; of neither: ${quick:-none}"
timeout 60 "$hull" exec "$id" -- svc wifi enable > /dev/null 2>&1
# The GPU, auto, headless: software, the host's needing an X display.
out=$(timeout 30 "$hull" exec "$id" -- sh -c 'dumpsys SurfaceFlinger | grep -m1 "^GLES"' 2>&1)
says "gpu auto headless renders in software" "$out" 'SwiftShader'
# hull-gui's Screen tab on that phone, on an Xvfb of its own: its frame
# drawn, and a click on the launcher's Phone icon a tap that brings the
# dialer forward. The icon's place is this image's launcher's, in a 900
# by 560 window; a launcher that moves it fails here, saying so.
if [ -n "$gui" ] && command -v xvfb-run > /dev/null && command -v xdotool > /dev/null &&
   command -v import > /dev/null && python3 -I -c 'import PIL' 2> /dev/null; then
	# The launcher home and holding the focus, then a while for its icons,
	# which software rendering draws slowly after a boot.
	timeout 30 "$hull" exec "$id" -- input keyevent KEYCODE_HOME > /dev/null 2>&1
	tries=0
	until timeout 20 "$hull" exec "$id" -- sh -c 'dumpsys window | grep -m1 mCurrentFocus' 2>/dev/null |
	      grep -q -i launcher || [ "$tries" -ge 45 ]; do
		tries=$((tries + 1))
		sleep 2
	done
	sleep 20
	mkdir -p "$root/gui-home" "$root/gui-config"
	cat > "$root/gui.sh" <<'GUI'
#!/bin/sh
# run inside xvfb-run: the window on the phone's Screen tab, a picture,
# the click and the focus it gave, keys typed, the window ended.
gui=$1 hull=$2 id=$3 root=$4
cd "$root" || exit 1
HOME=$root/gui-home XDG_CONFIG_HOME=$root/gui-config QT_QPA_PLATFORM=xcb \
	timeout 120 "$gui" --hull "$hull" --gui --select "$id" --tab Screen > "$root/gui.log" 2>&1 &
pid=$!
sleep 6
w=$(xdotool search --sync --limit 1 --name '^hull$')
xdotool windowmove "$w" 0 0 windowsize "$w" 900 560
xdotool windowfocus --sync "$w"
sleep 4
import -window root "$root/phone-tab.png"
xdotool mousemove 504 465 click 1
# The dialer may take a while to come up on software rendering, the
# focus null between windows: asked until it holds or 30 s pass.
tries=0
until focus=$(timeout 20 "$hull" exec "$id" -- sh -c 'dumpsys window | grep -m1 mCurrentFocus' 2>&1) &&
      printf '%s' "$focus" | grep -q dialer || [ "$tries" -ge 15 ]; do
	tries=$((tries + 1))
	sleep 2
done
printf '%s\n' "$focus" > "$root/focus.txt"
# Keys into the phone, the click having given the view the focus, each
# looked for among the key presses Android's input dispatcher keeps,
# right after it is typed: it keeps ten events, a tap's among them.
pressed() {
	timeout 20 "$hull" exec "$id" -- sh -c 'dumpsys input' 2>&1 |
		sed -n '/RecentQueue:/,/^ *[A-Z][a-zA-Z]*Queue/p' |
		sed -n 's/.*action=DOWN.*keyCode=\([A-Z0-9_]*\)(.*/\1/p' | tr '\n' ' '
}
wait_for() {
	tries=0
	until keys=$(pressed) && printf ' %s' "$keys" | grep -q -- " $1" || [ "$tries" -ge 10 ]; do
		tries=$((tries + 1))
		sleep 2
	done
	printf '%s\n' "$keys" > "$2"
}
xdotool type 'a'
wait_for 'A ' "$root/keys-text.txt"
xdotool type ' 4'
wait_for 'SPACE 4 ' "$root/keys-space.txt"
xdotool key Escape
wait_for 'BACK ' "$root/keys-escape.txt"
kill "$pid"
GUI
	timeout 200 xvfb-run -a -s '-screen 0 1280x900x24' sh "$root/gui.sh" "$gui" "$hull" "$id" "$root" \
		> /dev/null 2>&1
	lit=$(python3 -I -c 'import sys
from PIL import Image
im = Image.open(sys.argv[1]).convert("L").crop((480, 145, 650, 535))
print(sum(1 for p in im.getdata() if p > 40))' "$root/phone-tab.png" 2>&1)
	cases=$((cases + 1))
	[ "$lit" -gt 5000 ] 2> /dev/null || fail "hull-gui's Screen tab shows no phone (lit pixels: $lit)" "$(cat "$root/gui.log")"
	says "a click on the phone's screen is a tap: the dialer comes forward" \
		"$(cat "$root/focus.txt" 2>&1)" 'dialer'
	# Keys typed in the Screen tab are the phone's: text by `input text`,
	# a space as one, in the order typed, and Escape as Back.
	says "a key typed in the Screen tab is the phone's" "$(cat "$root/keys-text.txt" 2>&1)" 'A '
	says "a space typed is the phone's, and in order" "$(cat "$root/keys-space.txt" 2>&1)" 'SPACE 4 '
	says "Escape in the Screen tab is the phone's Back" "$(cat "$root/keys-escape.txt" 2>&1)" 'BACK '
else
	printf 'android: no hull-gui, xvfb-run, xdotool, import or PIL: the Screen tab not tried\n'
fi
# Stopped while its CPU sleeps: what waits for the phone here ends with it,
# where the core had waited for that, answering nobody.
timeout 200 "$hull" exec "$id" -- asleep 90 doze > /dev/null 2>&1 &
sleeper=$!
sleep 15
timeout 60 "$hull" stop "$id" > /dev/null 2>&1
status "a phone stopped in its sleep" "$?" 0 ""
timeout 10 "$hull" ps > /dev/null 2>&1
status "the core answers after it" "$?" 0 ""
wait "$sleeper" 2> /dev/null
wait "$keep" 2> /dev/null
cases=$((cases + 1))
[ "$(leftovers)" = 0 ] || fail "a stopped phone left its directory or emulator" "$(ls "$root/run/hull")"

# The GPU by the run's X display with no window on it, on a server that
# asks for a cookie kept in ~/.Xauthority and nowhere else: the emulator's
# HOME is its own, so hull hands it the user's file. Without it the phone
# never booted and nothing said why. Xvfb's GL is Mesa's on the CPU.
if command -v Xvfb > /dev/null && command -v xauth > /dev/null && command -v mcookie > /dev/null; then
	mkdir -p "$root/xhome" "$root/xrun"
	chmod 700 "$root/xhome" "$root/xrun"
	cookie=$(mcookie)
	xauth -f "$root/xserver.auth" add :0 . "$cookie" 2> /dev/null
	timeout 400 Xvfb -displayfd 3 -screen 0 800x600x24 -nolisten tcp -auth "$root/xserver.auth" \
		3> "$root/xnumber" > /dev/null 2>&1 &
	xvfb=$!
	tries=0
	until [ -s "$root/xnumber" ] || [ "$tries" -ge 50 ]; do
		tries=$((tries + 1))
		sleep 0.2
	done
	number=$(cat "$root/xnumber")
	xauth -f "$root/xhome/.Xauthority" add ":$number" . "$cookie" 2> /dev/null
	printf '(machine (backend mobile) (source "%s") (memory "3G")\n  (command "sh" "-c" "dumpsys SurfaceFlinger | grep -m1 ^GLES"))\n' \
		"$source" > "$root/xgpu.conf"
	out=$(env -u XAUTHORITY HOME="$root/xhome" XDG_RUNTIME_DIR="$root/xrun" ANDROID_SDK_ROOT="$sdk" \
		DISPLAY=":$number" timeout 900 "$hull" run -f xgpu.conf 2>&1)
	status "a phone on a display whose cookie is in ~/.Xauthority" "$?" 0 "$out"
	says "renders by the host's GL, with no window" "$out" 'Android Emulator OpenGL ES Translator'
	cases=$((cases + 1))
	case $out in
	*SwiftShader*) fail "the phone's GPU is the display's, not SwiftShader" "$out" ;;
	esac
	kill "$xvfb" 2> /dev/null
	wait "$xvfb" 2> /dev/null
else
	printf 'android: no Xvfb, xauth or mcookie: the GPU by a display not tried\n'
fi

# Power Off, KILL to a phone with no command: its emulator's, as a PC's
# goes to its emulator; it had been told done and left running.
printf '(machine (backend mobile) (source "%s") (memory "3G"))\n' "$source" > "$root/off.conf"
(cd "$root" && exec timeout 900 "$hull" run -f off.conf > "$root/off.out" 2>&1) &
off=$!
tries=0
until timeout 10 "$hull" ps 2>/dev/null | grep -q " running" || [ "$tries" -ge 120 ]; do
	tries=$((tries + 1))
	sleep 1
done
off_id=$(timeout 10 "$hull" ps 2>/dev/null | awk '$NF == "running" { print $1; exit }')
timeout 10 "$hull" kill -s KILL "$off_id" > /dev/null 2>&1
tries=0
while kill -0 "$off" 2> /dev/null && [ "$tries" -lt 30 ]; do
	tries=$((tries + 1))
	sleep 1
done
cases=$((cases + 1))
if kill -0 "$off" 2> /dev/null; then
	fail "KILL to a phone with no command ends it" "$(timeout 10 "$hull" ps 2>&1)"
	timeout 60 "$hull" stop "$off_id" > /dev/null 2>&1
fi
wait "$off" 2> /dev/null
cases=$((cases + 1))
[ "$(leftovers)" = 0 ] || fail "a phone powered off left its directory or emulator" "$(ls "$root/run/hull")"

# A phone whose data is kept: (mutable direct) with a state directory;
# a first run writes a file in the phone, a second reads it back. The first
# is one of (network none): no network as it starts, and nothing crosses
# when its command switches them on; the second has them as they were.
printf '%s\n' "(machine (backend mobile) (source \"$source\") (memory \"3G\") (mutable direct)" \
	'  (tuning (mobile (state "./phone")))' \
	'  (command "sh" "-c" "cat /data/local/tmp/kept.txt 2>/dev/null; echo kept-$$ > /data/local/tmp/kept.txt; net() { dumpsys connectivity 2> /dev/null | grep -m1 -o Active.default.network:.[0-9a-z]*; ping -c 2 -W 5 10.0.2.2 2>&1 | grep received; }; net; if [ -e /data/local/tmp/again ]; then cmd wifi status | head -1; echo mobile data $(settings get global mobile_data); else touch /data/local/tmp/again; svc data enable; i=0; while net | grep -q none && [ $i -lt 30 ]; do sleep 2; i=$((i + 1)); done; echo switched on; net; fi"))' \
	> "$root/kept.conf"
sed 's/(mutable direct)/(mutable direct) (network none)/' "$root/kept.conf" > "$root/kept-none.conf"
timeout 900 "$hull" run -f kept-none.conf > "$root/kept1.out" 2>&1
out=$(cat "$root/kept1.out")
says "a phone of (network none) starts with none" "$out" 'network: none'
says "one switched on in it carries nothing" \
	"$(sed -n '/^switched on/,$p' "$root/kept1.out" | tr '\n' ' ')" ' 0 received'
out=$(timeout 900 "$hull" run -f kept.conf 2>&1)
says "a kept phone's data outlives the run" "$out" 'kept-'
says "its network is back" "$out" ' 2 received'
says "its Wi-Fi is on again" "$out" 'Wifi is enabled'
says "and its mobile data" "$out" 'mobile data 1'
cases=$((cases + 1))
[ -f "$root/phone/config.ini" ] || fail "the kept device is not in its state directory" "$(ls "$root/phone" 2>&1)"
printf '(machine (backend mobile) (source "%s") (mutable direct) (command "true"))\n' "$source" \
	> "$root/nostate.conf"
says "direct without a state directory is refused, naming the key" \
	"$(timeout 60 "$hull" run -f nostate.conf 2>&1)" '(tuning (mobile (state'

# Its screen, as a project's store AVD has it: 1080x1920 at 420 dpi,
# where a phone of hull's own is 1080x2400.
printf '%s\n' "(machine (backend mobile) (source \"$source\") (memory \"3G\")" \
	'  (tuning (mobile (width 1080) (height 1920) (density 420)))' \
	'  (command "sh" "-c" "wm size; wm density"))' > "$root/screen.conf"
out=$(timeout 900 "$hull" run -f screen.conf 2>&1)
says "a phone's screen is the one its spec gives" "$out" 'Physical size: 1080x1920'
says "at its density" "$out" 'Physical density: 420'
# A folding phone with a Galaxy Z Fold's two screens, its sound kept in a
# file: open as it boots, its outer screen the taller; each posture
# Android's and the display its screen's; a second of a tone played on its
# sound card in the file; and beside it a phone whose outer screen is too
# small to be one, refused.
printf '%s\n' "(machine (backend mobile) (source \"$source\") (memory \"3G\") (hostname \"fold\")" \
	'  (tuning (mobile (width 1768) (height 2208) (density 420) (fold (width 832) (height 2268))' \
	'    (speaker "./heard.wav") (microphone tone))))' > "$root/fold.conf"
# Its cameras see a video of a second of red and one of blue, where ffmpeg
# is there to make one.
turns=
if [ -n "$probe" ] && command -v ffmpeg > /dev/null &&
   timeout 60 ffmpeg -v error -y -f lavfi -i color=c=0xC04020:s=640x480:d=1:r=10 \
	-f lavfi -i color=c=0x3060C0:s=640x480:d=1:r=10 -filter_complex concat=n=2 -pix_fmt yuv420p \
	"$root/turns.mp4" < /dev/null 2> "$root/ffmpeg.err"; then
	turns=1
	sed -i 's/(microphone tone)/(microphone tone) (camera ".\/turns.mp4")/' "$root/fold.conf"
fi
timeout 900 "$hull" run -f fold.conf > "$root/fold.out" 2>&1 &
folding=$!
tries=0
until timeout 20 "$hull" exec fold -- getprop sys.boot_completed 2>/dev/null | grep -q 1 ||
      [ "$tries" -ge 240 ]; do
	tries=$((tries + 1))
	sleep 2
done
posture() { # WANTED WORDS...: the console's words, then Android's posture and display
	want=$1
	shift
	timeout 60 "$hull" exec fold -- emu "$@" > /dev/null 2>&1
	tries=0
	while :; do
		is=$(timeout 60 "$hull" exec fold -- sh -c \
			'echo "$(cmd device_state print-state | head -1) $(dumpsys window displays | grep -oE "cur=[0-9x]+" | head -1)"' 2>&1)
		[ "$is" = "$want" ] || [ "$tries" -ge 15 ] && break
		tries=$((tries + 1))
		sleep 2
	done
	printf '%s\n' "$is"
}
says "open as it boots, the inner screen" \
	"$(timeout 60 "$hull" exec fold -- sh -c 'dumpsys window displays | grep -oE "cur=[0-9x]+" | head -1' 2>&1)" \
	'cur=1768x2208'
says "folded, the outer screen" "$(posture '1 cur=832x2268' fold)" '1 cur=832x2268'
# In hull-gui's Screen tab that screen alone, and a click on it there: at
# the window's (566, 340), which is (416, 1207) of the outer screen's 832
# by 2268, drawn from the window's y 117 to 536; Android logs it on the
# whole display, in whose middle that screen is, 468 further right.
if [ -n "$gui" ] && command -v xvfb-run > /dev/null && command -v xdotool > /dev/null; then
	cat > "$root/fold-gui.sh" <<'GUI'
#!/bin/sh
gui=$1 hull=$2 root=$3
HOME=$root/gui-home XDG_CONFIG_HOME=$root/gui-config QT_QPA_PLATFORM=xcb \
	timeout 120 "$gui" --hull "$hull" --gui --select fold --tab Screen > "$root/fold-gui.log" 2>&1 &
pid=$!
w=$(xdotool search --sync --limit 1 --name '^hull$')
xdotool windowmove "$w" 0 0 windowsize "$w" 900 560
sleep 12
xdotool mousemove 566 340 click 1
sleep 6
kill "$pid"
GUI
	mkdir -p "$root/gui-home" "$root/gui-config"
	timeout 150 xvfb-run -a -s '-screen 0 1280x900x24' sh "$root/fold-gui.sh" "$gui" "$hull" "$root" > /dev/null 2>&1
	out=$(timeout 60 "$hull" exec fold -- sh -c 'dumpsys input' 2>&1 | grep -oE 'pointers=\[[^]]*\]' | tail -1)
	cases=$((cases + 1))
	printf '%s\n' "$out" | grep -Eq '\(88[0-9]\.0, 12[01][0-9]\.0\)' ||
		fail "a click on the folded phone in the Screen tab" "$out
$(cat "$root/fold-gui.log")"
fi
says "its microphone's tone asked of its sound driver" \
	"$(timeout 60 "$hull" exec fold -- getprop ro.boot.audio.tinyalsa.simulate_input 2>&1)" '1'
# Played round: more turns of colour than the video has, in 20 s of it.
if [ -n "$turns" ]; then
	timeout 60 "$hull" exec fold -- sh -c 'cat > /data/local/tmp/probe.dex' < "$probe"
	out=$(timeout 120 "$hull" exec fold -- su 0 sh -c \
		'CLASSPATH=/data/local/tmp/probe.dex app_process / phone_probe camera back 20' 2>&1)
	cases=$((cases + 1))
	[ "$(printf '%s\n' "$out" | sed -n 's/.* turns \([0-9]*\) .*/\1/p')" -ge 3 ] 2> /dev/null ||
		fail "a camera sees the video, played round" "$out"
fi
says "unfolded, the inner one" "$(posture '3 cur=1768x2208' unfold)" '3 cur=1768x2208'
says "half open, the inner one" "$(posture '2 cur=1768x2208' posture 2)" '2 cur=1768x2208'
says "closed by its posture's number, the outer one" "$(posture '1 cur=832x2268' posture 1)" '1 cur=832x2268'
python3 -I -c '
import math, struct, sys, wave
w = wave.open(sys.argv[1], "wb")
w.setnchannels(2); w.setsampwidth(2); w.setframerate(44100)
w.writeframes(b"".join(struct.pack("<hh", *2 * [int(12000 * math.sin(2 * math.pi * 440 * i / 44100))])
                       for i in range(44100 * 3)))
w.close()' "$root/tone.wav"
timeout 60 "$hull" exec fold -- sh -c 'cat > /data/local/tmp/tone.wav' < "$root/tone.wav"
timeout 60 "$hull" exec fold -- su 0 tinyplay /data/local/tmp/tone.wav > "$root/play.out" 2>&1
timeout 60 "$hull" stop fold > /dev/null 2>&1
wait "$folding"
cases=$((cases + 1))
out=$(python3 -I -c '
import struct, sys
data = open(sys.argv[1], "rb").read()[44:]
v = struct.unpack("<%dh" % (len(data) // 2), data[:len(data) // 2 * 2])
print(sum(1 for x in v if abs(x) > 5000))' "$root/heard.wav" 2>&1)
[ "$out" -gt 1000 ] 2> /dev/null || fail "what the phone played is in its file" "$out
$(cat "$root/play.out")"
sed 's/(fold (width 832)/(fold (width 83)/' "$root/fold.conf" > "$root/badfold.conf"
says "an outer screen too small is refused" "$(timeout 60 "$hull" run -f badfold.conf 2>&1)" \
	'240 to 7680 pixels a side'
printf '(machine (backend mobile) (source "%s") (tuning (mobile (width 1080))) (command "true"))\n' \
	"$source" > "$root/halfscreen.conf"
says "a width without a height is refused" "$(timeout 60 "$hull" run -f halfscreen.conf 2>&1)" \
	'(width W) and (height H) together'
printf '(machine (backend mobile) (source "%s") (tuning (mobile (density 5000))) (command "true"))\n' \
	"$source" > "$root/dense.conf"
says "a density past a phone's is refused" "$(timeout 60 "$hull" run -f dense.conf 2>&1)" \
	'100 to 1000 dots per inch'
printf '(machine (backend mobile) (source "%s") (tuning (mobile (accel tcg))) (command "true"))\n' \
	"$source" > "$root/tcg.conf"
says "an emulator phone under TCG is refused, saying why" "$(timeout 60 "$hull" run -f tcg.conf 2>&1)" \
	'under KVM only'

# What an app hears and sees, by the APIs it uses (test/phone_probe.java):
# a WAV file of a second each of 500, 1000 and 2000 Hz recorded whole and
# in order, from its beginning, at the pace of a clock; and a picture of one
# colour as both cameras' frames, its Y, U and V BT.601's within 12. A
# phone given neither hears nothing and sees the emulator's room, and fails
# each case (tried 2026-12-30). A twentieth of a second at a time, seven of
# a tone's twenty may be lost, and one of four recordings has to be whole: a
# phone just booted is busy, and a loaded host makes any phone late.
mkdir -p "$root/probe"
python3 -I -c '
import math, struct, sys, wave, zlib
for name, width in ("heard.wav", 2), ("deep.wav", 3):
    w = wave.open(sys.argv[1] + "/mic-" + name, "wb")
    w.setnchannels(1); w.setsampwidth(width); w.setframerate(44100)
    w.writeframes(b"".join(struct.pack("<i", int(12000 * math.sin(2 * math.pi * f * i / 44100)) << 8 * (width - 2))[:width]
                           for f in (500, 1000, 2000) for i in range(44100)))
    w.close()
row = b"\0" + bytes((0x30, 0x60, 0xc0)) * 640
def chunk(kind, data):
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
open(sys.argv[1] + "/seen.png", "wb").write(b"\x89PNG\r\n\x1a\n" +
    chunk(b"IHDR", struct.pack(">IIBBBBB", 640, 480, 8, 2, 0, 0, 0)) +
    chunk(b"IDAT", zlib.compress(row * 480)) + chunk(b"IEND", b""))' "$root"
if [ -n "$probe" ]; then
	cp "$probe" "$root/probe/probe.dex"
	printf '%s\n' "(machine (backend mobile) (source \"$source\") (memory \"3G\")" \
		'  (volumes (volume (host "./probe") (guest "/data/local/tmp/probe")))' \
		'  (tuning (mobile (microphone "./mic-heard.wav") (camera "./seen.png")))' \
		'  (command "su" "0" "sh" "-c" "cd /data/local/tmp/probe; export CLASSPATH=$PWD/probe.dex; for n in 1 2 3 4; do app_process / phone_probe record 4 $PWD/mic$n.pcm; sleep 10; done; app_process / phone_probe camera back 5; app_process / phone_probe camera front 5; chmod 666 mic?.pcm"))' \
		> "$root/senses.conf"
	timeout 1200 "$hull" run -f senses.conf > "$root/senses.out" 2>&1
	out=$(for n in 1 2 3 4; do python3 -I - "$root/probe/mic$n.pcm" "$root/senses.out" "$n" 2>&1 <<'PY'
import re, struct, sys
data = open(sys.argv[1], "rb").read()
v = struct.unpack("<%dh" % (len(data) // 2), data[:len(data) // 2 * 2])
step, seen = 2400, []
for k in range(0, len(v) - step + 1, step):
	s = v[k:k + step]
	hz = 20 * sum(1 for a, b in zip(s, s[1:]) if a < 0 <= b)
	seen.append(next((f for f in (500, 1000, 2000) if max(s) > 6000 and abs(hz - f) <= f * 0.08), 0))
print("heard", " ".join(map(str, seen)))
# Its three tones in their order: no other before one is done with.
at, whole = seen.index(500) if 500 in seen else 0, True
for f in (500, 1000, 2000):
	rest = seen[at:at + 26]
	mine = [i for i, x in enumerate(rest) if x == f]
	whole = whole and len(mine) >= 13
	at += mine[-1] + 1 if mine else 0
wall = [None, *re.finditer(r"seconds ([0-9.]+) opened_ms [0-9]+ wall_ms ([0-9]+)",
                           open(sys.argv[2]).read()), None][int(sys.argv[3])]
paced = wall and int(wall[2]) < 1500 * float(wall[1])
print("not whole or not in order" if not whole else "late" if not paced else "heard whole, in order and in time")
PY
	done)
	says "an app that records hears the file, whole, in order and at a clock's pace" "$out" \
		'heard whole, in order and in time'
	# From its beginning each time, a recording after the first too: at most
	# 0.2 s of the later tones, left in the phone from the one before, first.
	cases=$((cases + 1))
	printf '%s\n' "$out" | awk '/^heard [0-9]/ && nth++ > 0 { early = 0
			for (i = 2; i <= NF && $i != 500; i++) early += $i > 500
			if (i <= NF && early <= 4) good = 1 }
		END { exit !good }' || fail "each recording begins with the file's beginning" "$out"
	for camera in back front; do
		[ "$camera" = back ] && nth=1 || nth=2
		out=$(sed -n 's/^camera frames \([0-9]*\) .* last y \([0-9]*\) u \([0-9]*\) v \([0-9]*\)$/\1 \2 \3 \4/p' "$root/senses.out" | sed -n "${nth}p")
		cases=$((cases + 1))
		printf '%s\n' "$out" | awk 'function near(a, b) { return a - b <= 12 && b - a <= 12 }
			END { exit !($1 > 0 && near($2, 96) && near($3, 177) && near($4, 100)) }' ||
			fail "the $camera camera sees the picture: frames, Y, U and V $out, wanted 96 177 100" \
				"$(tail -20 "$root/senses.out")"
	done
fi
# (start warm): two at once with none saved, so that one saves the phone and
# the other waits for it; both begin from it, Android up for longer than they
# have run, at the host's time, and neither sees the other's file. A saved
# phone cut short is found out: the run has a phone all the same, and no
# later one is given what was cut.
warm() { # NAME: a warm run's output in warm-NAME.out, its seconds last
	sed "s/warm-phone/warm-$1/" "$root/warm.conf" > "$root/warm-$1.conf"
	sh -c 't0=$(date +%s); timeout 2400 "$1" run -f "$2" 2>&1; echo "exit $? ran $(($(date +%s) - t0))"' \
		sh "$hull" "warm-$1.conf" > "$root/warm-$1.out"
}
printf '%s\n' "(machine (backend mobile) (source \"$source\") (memory \"3G\") (hostname \"warm-phone\") (tuning (mobile (start warm)))" \
	'  (command "sh" "-c" "echo up $(cut -d. -f1 /proc/uptime) at $(date +%s); ls /data/local/tmp/mark; echo x > /data/local/tmp/mark; ping -c 2 -W 5 10.0.2.2; exit 7"))' \
	> "$root/warm.conf"
# By a core of its own: the one so far stays for 30 s after its last machine
# with the environment it began with, and saved these in the user's cache.
XDG_CACHE_HOME=$root/cache
ANDROID_SDK_ROOT=$sdk
runtime=$XDG_RUNTIME_DIR
XDG_RUNTIME_DIR=$root/run-warm
export XDG_CACHE_HOME ANDROID_SDK_ROOT XDG_RUNTIME_DIR
mkdir -m 700 "$XDG_RUNTIME_DIR"
# Making one clears away what nobody began from for a month: a whole one, one
# left half made, and not one of yesterday's.
mkdir -p cache/hull/phone-00000000000000a1 cache/hull/phone-00000000000000a2 cache/hull/phone-00000000000000a3
touch cache/hull/phone-00000000000000a3/ready
touch -d '40 days ago' cache/hull/phone-00000000000000a1/ready
touch -d '40 days ago' cache/hull/phone-00000000000000a2
warm one &
one=$!
warm two &
wait "$one" "$!"
warm three
for n in one two three; do
	out=$(cat "$root/warm-$n.out")
	says "a warm phone's command ran, its status the run's ($n)" "$out" 'exit 7 ran'
	says "it has the network it was saved with ($n)" "$out" ' 0% packet loss'
	says "it has nothing of another run's ($n)" "$out" 'mark: No such file'
done
cases=$((cases + 1))
[ "$(ls "$root/cache/hull" | grep -c '^phone-0*a[123]$')" = 1 ] && [ -d cache/hull/phone-00000000000000a3 ] ||
	fail "a saved phone unused for a month goes, and no other" "$(ls "$root/cache/hull")"
rm -r cache/hull/phone-00000000000000a3
cases=$((cases + 1))
[ "$(find "$root/cache/hull" -maxdepth 1 -name 'phone-*' | wc -l)" = 1 ] ||
	fail "one phone is saved for three runs" "$(ls "$root/cache/hull")"
cases=$((cases + 1))
awk '$1 == "up" { up = $2; at = $4 } $1 == "exit" { exit !(up > $4) }' "$root/warm-three.out" ||
	fail "a warm phone was up before its run" "$(cat "$root/warm-three.out")"
says "its clock is the host's" "$(awk -v now="$(stat -c %Y "$root/warm-three.out")" \
	'$1 == "up" { print now - $4 < 60 && $4 - now < 5 ? "the host'"'"'s" : now - $4 " s behind" }' "$root/warm-three.out")" "the host's"
truncate -s 1M "$root"/cache/hull/phone-*/avd/hull.avd/snapshots/hull/ram.bin
touch "$root/cut"
sleep 1
warm cut
out=$(cat "$root/warm-cut.out")
says "a saved phone cut short is not what the run gets" "$out" 'exit 7 ran'
cases=$((cases + 1))
[ -z "$(find "$root/cache/hull" -name ready ! -newer "$root/cut")" ] ||
	fail "a saved phone cut short is kept for the next run" "$out"
# And of an Android before 11, where one is fetched: it writes what networks
# it has another way, and was waited for until the run gave up.
for old in "$sdk" "$HOME/.cache/hull/android-sdk"; do
	set -- "$old"/system-images/android-2[0-9]/google_apis/x86_64
	[ -x "$old/emulator/emulator" ] && [ -d "$1" ] || continue
	old_source=android:$(basename "$(dirname "$(dirname "$1")")" | sed 's/^android-//')/google_apis/x86_64
	ANDROID_SDK_ROOT=$old
	XDG_RUNTIME_DIR=$root/run-old
	mkdir -m 700 "$XDG_RUNTIME_DIR"
	sed -i "s,$source,$old_source," "$root/warm.conf"
	warm old
	out=$(cat "$root/warm-old.out")
	says "a warm phone of $old_source has a network" "$out" ' 0% packet loss'
	says "and is not waited for in vain" "$out" 'exit 7 ran'
	cases=$((cases + 1))
	! printf '%s\n' "$out" | grep -q 'has no network after' || fail "its network is not seen" "$out"
	if [ -n "$probe" ]; then
		rm -f "$root"/probe/mic?.pcm
		sed -e "s,$source,$old_source," -e 's/ (camera "[^"]*")//' -e 's/ 2 3 4; do/; do/' \
			-e 's/; app_process . phone_probe camera [a-z]* 5//g' "$root/senses.conf" > "$root/old-heard.conf"
		timeout 1200 "$hull" run -f old-heard.conf > "$root/old-heard.out" 2>&1
		says "an app in a phone of $old_source hears the file" \
			"$(sed -n 's/^record .* peak 1[1-4][0-9][0-9][0-9] .*/it is loud/p' "$root/old-heard.out"; cat "$root/old-heard.out")" 'it is loud'
	fi
	break
done
ANDROID_SDK_ROOT=$sdk
chmod -R u+w "$root/cache"
rm -rf "$root/cache"
XDG_RUNTIME_DIR=$runtime
printf '(machine (backend mobile) (source "%s") (mutable direct) (tuning (mobile (start warm) (state "./kept"))) (command "true"))\n' \
	"$source" > "$root/warmkept.conf"
says "a warm phone that keeps its data is refused" "$(timeout 60 "$hull" run -f warmkept.conf 2>&1)" \
	'one or the other'

# Refusals, each naming what to do.
printf '(machine (backend mobile) (source "%s") (tuning (mobile (microphone "./seen.png"))) (command "true"))\n' \
	"$source" > "$root/notwav.conf"
says "a microphone's file that is no WAV file is refused" \
	"$(timeout 60 "$hull" run -f notwav.conf 2>&1)" 'is not a WAV file'
sed 's/seen.png/mic-deep.wav/' "$root/notwav.conf" > "$root/deep.conf"
says "one of 24 bits is refused, saying what is taken" "$(timeout 60 "$hull" run -f deep.conf 2>&1)" \
	'16-bit PCM, mono or stereo'
printf '(machine (backend mobile) (source "%s") (tuning (mobile (camera "./none.png"))) (command "true"))\n' \
	"$source" > "$root/unseen.conf"
says "a camera's file that is not there is refused" "$(timeout 60 "$hull" run -f unseen.conf 2>&1)" \
	'there is no such image or video'
printf '(machine (backend mobile) (source "android:999/google_apis/x86_64") (command "true"))\n' \
	> "$root/missing.conf"
out=$(timeout 60 "$hull" run -f missing.conf 2>&1)
says "a missing image names the sdkmanager line" "$out" 'sdkmanager "system-images;android-999;google_apis;x86_64"'
printf '(machine (backend mobile) (source "android:%s/google_apis/arm64-v8a") (command "true"))\n' \
	"$api" > "$root/arm.conf"
out=$(timeout 60 "$hull" run -f arm.conf 2>&1)
says "an arm64 image is refused, saying why" "$out" 'arm64 one it refuses'
printf '(machine (backend mobile) (source "android:../../etc/x86_64") (command "true"))\n' \
	> "$root/escape.conf"
out=$(timeout 60 "$hull" run -f escape.conf 2>&1)
says "a source that climbs out of the SDK is refused" "$out" 'android:API/TAG/ABI'

printf 'android: %d cases, %d failed\n' "$cases" "$failures"
[ "$failures" = 0 ]
