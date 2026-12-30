#!/bin/sh
# cuttlefish_test.sh -- the mobile class's Cuttlefish engine (project.md
# section 5.4): AOSP's virtual device, rootless, its KeyMint, Gatekeeper
# and OEM lock on the TPM secure_env simulates. Not part of `make check`:
# `make check-cuttlefish` runs it, and says so and passes where there is no
# Cuttlefish directory -- CUTTLEFISH_DIR, else the newest
# ~/.cache/hull/cuttlefish-*/cf holding bin/launch_cvd, not the
# cuttlefish-arm64-* one, which its own case below takes. Its argument is
# build/hull. It writes only under $BUILD_DIR/test/cuttlefish, removed at
# its start and left on failure, and the phone's working tree -- 17 GB
# assembled by launch_cvd -- under its cache/. One phone is booted, held,
# reached by `hull exec` and stopped: a few minutes under KVM, MOVBE
# emulated where the CPU lacks it; a quarter of an hour under TCG.

set -u

hull=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
here=$(cd "$(dirname "$0")" && pwd)
dir=${BUILD_DIR:?}/test/cuttlefish
case $dir in
*/test/cuttlefish) ;;
*) printf 'cuttlefish: refusing to clear %s\n' "$dir"; exit 1 ;;
esac
rm -rf "$dir"
mkdir -p "$dir/run" "$dir/cache"
chmod 700 "$dir/run"
root=$(cd "$dir" && pwd)
XDG_RUNTIME_DIR=$root/run
XDG_CACHE_HOME=$root/cache
HULL_CORE_IDLE=1
export XDG_RUNTIME_DIR XDG_CACHE_HOME HULL_CORE_IDLE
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

cvd=${CUTTLEFISH_DIR:-}
if [ -z "$cvd" ]; then
	# The x86_64 phone's set: cuttlefish-arm64-* is the arm64 one's, below.
	for try in "$HOME"/.cache/hull/cuttlefish-*/cf; do
		case $try in */cuttlefish-arm64-*) continue ;; esac
		[ -x "$try/bin/launch_cvd" ] && cvd=$try
	done
fi
if [ -z "$cvd" ] || [ ! -x "$cvd/bin/launch_cvd" ] || [ ! -w /dev/kvm ] || ! command -v passt > /dev/null; then
	printf 'cuttlefish: no Cuttlefish directory (CUTTLEFISH_DIR), no /dev/kvm or no passt: not tried\n'
	exit 0
fi
source="cuttlefish:$cvd"

# What a run can leave: its directory in the cache, its instance's file,
# its short TMPDIR in /tmp -- named for the test's own core, whose pid its
# log gives -- and processes of its working tree, whose HOME is the test's.
leftovers() {
	n=$(find "$root/cache/hull" "$root/run/hull" -maxdepth 1 -name 'cvd-*' 2>/dev/null | wc -l)
	for core in $(sed -n 's/^hull core \([0-9]*\): started$/\1/p' "$root/run/hull/core.log" 2>/dev/null); do
		n=$((n + $(find /tmp -maxdepth 1 -name "hull-cvd-$core-*" 2>/dev/null | wc -l)))
	done
	for p in $(pgrep -u "$(id -u)" 2>/dev/null); do
		[ "$p" = "$$" ] && continue
		{ tr '\0' '\n' < "/proc/$p/environ"; } 2>/dev/null | grep -q "^HOME=$root/" && n=$((n + 1))
	done
	printf '%s\n' "$n"
}

cd "$root" || exit 1

# The plan: the class chooses the engine that takes the source.
printf '(machine (backend mobile) (source "%s") (command "true"))\n' "$source" > "$root/plan.conf"
out=$(timeout 60 "$hull" plan --explain -f plan.conf 2>&1)
says "a cuttlefish: source plans on the cuttlefish engine" "$out" 'machine on cuttlefish (mobile): ok'
says "the source is the directory's" "$out" 'source.cuttlefish.overlay: native'
printf '(machine (backend mobile) (source "%s") (tuning (mobile (gpu host))) (command "true"))\n' "$source" \
	> "$root/gpu.conf"
says "gpu host is refused, saying why" "$(timeout 60 "$hull" plan --explain -f gpu.conf 2>&1)" \
	'mobile.gpu.host: rejected'
printf '(machine (backend mobile) (source "%s") (tuning (mobile (microphone "./a.wav") (camera "./a.png"))) (command "true"))\n' \
	"$source" > "$root/senses.conf"
out=$(timeout 60 "$hull" plan --explain -f senses.conf 2>&1)
says "a microphone's file is given as on the emulator" "$out" 'mobile.microphone.path: emulated'
says "a camera's file is refused, saying whose cameras take one" "$out" 'mobile.camera.path: rejected'
mkdir -p "$root/empty"
printf '(machine (backend mobile) (source "cuttlefish:./empty") (command "true"))\n' > "$root/empty.conf"
says "a directory with no host package is refused at start, saying why" \
	"$(timeout 60 "$hull" run -f empty.conf 2>&1)" 'unpack cvd-host_package.tar.gz'
# A build whose host tools are cuttlefish-base's stubs (17087704's, past
# the pinned 16968706): refused at once, not left to hang until the boot
# limit -- hull does not use cuttlefish-base (the holder's word).
mkdir -p "$root/stubbed/bin"
for tool in launch_cvd stop_cvd adb; do
	printf '#!/bin/sh\nexit 1\n' > "$root/stubbed/bin/$tool"
	chmod 755 "$root/stubbed/bin/$tool"
done
printf 'Migrated executable, use `launch_cvd` or `cvd create`. See go/cf-host-tool-mixing\n' \
	> "$root/stubbed/bin/cf_vhost_user_input"
: > "$root/stubbed/super.img"
printf '(machine (backend mobile) (source "cuttlefish:./stubbed") (command "true"))\n' > "$root/stubbed.conf"
says "a build of cuttlefish-base's stub tools is refused at start, saying why" \
	"$(timeout 60 "$hull" run -f stubbed.conf 2>&1)" "run only inside cuttlefish-base's own installation"
printf '(machine (backend mobile) (source "android:36/google_apis/x86_64") (command "true"))\n' \
	> "$root/android.conf"
says "an android: source stays the emulator's" "$(timeout 60 "$hull" plan --explain -f android.conf 2>&1)" \
	'machine on android-emulator (mobile)'

# A phone held running, its screen by VNC: booted, then reached by hull
# exec.
printf '(machine (backend mobile) (source "%s") (memory "4G") (display vnc))\n' "$source" > "$root/keep.conf"
timeout 4000 "$hull" run -f keep.conf > "$root/keep.out" 2>&1 &
keep=$!
tries=0
until timeout 10 "$hull" ps 2>/dev/null | grep -q 'cuttlefish' || [ "$tries" -ge 60 ]; do
	tries=$((tries + 1))
	sleep 1
done
out=$(timeout 10 "$hull" ps 2>&1)
says "a phone with no command is held running" "$out" 'cuttlefish'
id=$(printf '%s\n' "$out" | awk '/cuttlefish/ { print $1; exit }')
# Boot, as long as the engine's own limit: an hour under TCG.
tries=0
until timeout 30 "$hull" exec "$id" -- getprop sys.boot_completed 2>/dev/null | grep -q 1 ||
      [ "$tries" -ge 360 ] || ! kill -0 "$keep" 2> /dev/null; do
	tries=$((tries + 1))
	sleep 10
done
out=$(timeout 30 "$hull" exec "$id" -- getprop ro.product.model 2>&1)
says "hull exec runs a command in the phone" "$out" 'Cuttlefish'
# Under KVM, not TCG, wherever /dev/kvm is open: the qemu wrapper the
# engine wrote keeps -accel kvm, and tells the guest it has MOVBE where
# the host lacks it -- KVM emulates it, and Android's init needs it.
wrap=$(cat "$root"/cache/hull/cvd-*/qemu-wrap 2>&1)
cases=$((cases + 1))
case $wrap in
*b=tcg*) fail "the phone ran under TCG though /dev/kvm is open" "$wrap" ;;
esac
if ! grep -qw movbe /proc/cpuinfo; then
	says "a host without MOVBE has KVM emulate it" "$wrap" 'b=host,+movbe,x-force-features=on'
fi
timeout 30 "$hull" exec "$id" -- sh -c 'exit 3' > /dev/null 2>&1
status "hull exec ends with the phone's command's status" "$?" 3 ""
out=$(printf 'piped in\n' | timeout 30 "$hull" exec "$id" -- cat 2>&1)
says "hull exec gives the command its stdin" "$out" 'piped in'
# Its screen as a PNG by hull screenshot, the phone's own screencap, at
# launch_cvd's 720x1280 where none is given.
timeout 60 "$hull" screenshot "$id" "$root/shot.png" > /dev/null 2>&1
status "hull screenshot takes a phone's screen" "$?" 0 ""
says "a PNG of the phone's screen" "$(file "$root/shot.png" 2>&1)" 'PNG image data, 720 x 1280'
# (display vnc): the phone's screen at the machine's address, port 5900,
# a picture of Android's (its wallpaper alone has hundreds of colours, a
# blank screen one), and a key typed by VNC the phone's own keyboard's.
address=$(timeout 10 "$hull" ps 2>/dev/null | awk '/cuttlefish/ { print $2; exit }')
out=$(timeout 60 python3 -I "$here/rfb.py" "$address" 5900 --colours 2>&1)
cases=$((cases + 1))
[ "${out##* }" -ge 50 ] 2> /dev/null || fail "the phone's screen by VNC is no picture" "$out"
# Typed once the engine has put the keyguard away: it does so after the
# door opens, so just after boot, and a key arriving while focus moves
# from the keyguard has no window to go to -- 1 of 3 runs lost it
# (2026-12-03).
tries=0
until timeout 30 "$hull" exec "$id" -- sh -c 'dumpsys window policy | grep -A2 KeyguardServiceDelegate' 2>&1 |
      grep -q 'showing=false' || [ "$tries" -ge 20 ]; do
	tries=$((tries + 1))
	sleep 3
done
timeout 60 python3 -I "$here/rfb.py" "$address" 5900 --type 'q' > /dev/null 2>&1
tries=0
until keys=$(timeout 30 "$hull" exec "$id" -- sh -c 'dumpsys input' 2>&1 |
             sed -n '/RecentQueue:/,/^ *[A-Z][a-zA-Z]*Queue/p') &&
      printf '%s' "$keys" | grep -q 'action=DOWN.*keyCode=Q(' || [ "$tries" -ge 10 ]; do
	tries=$((tries + 1))
	sleep 3
done
says "a key typed by VNC is the phone's" "$keys" 'keyCode=Q('
# hull-gui's Screen tab on the phone, on an Xvfb of its own: its VNC
# frame drawn, and a click a tap on Android's touchscreen -- the phone
# has a mouse by VNC, no touchscreen but WebRTC's -- where it fell: the
# view's centre, the frame drawn centred in it, the phone's (360, 640).
gui=$(dirname "$hull")/hull-gui
if [ -x "$gui" ] && command -v xvfb-run > /dev/null && command -v xdotool > /dev/null; then
	mkdir -p "$root/gui-home" "$root/gui-config"
	cat > "$root/gui.sh" <<'GUI'
#!/bin/sh
gui=$1 hull=$2 id=$3 root=$4
export HOME=$root/gui-home XDG_CONFIG_HOME=$root/gui-config QT_QPA_PLATFORM=xcb
timeout 120 "$gui" --hull "$hull" --gui --select "$id" --tab Screen > "$root/gui.log" 2>&1 &
pid=$!
sleep 8
w=$(xdotool search --sync --limit 1 --name '^hull$')
xdotool windowmove "$w" 0 0 windowsize "$w" 900 900
sleep 5
# The Screen tab's view: right of the list, below the note; its centre.
xdotool mousemove 566 509 click 1
sleep 20
kill "$pid"
GUI
	timeout 200 xvfb-run -a -s '-screen 0 1280x1000x24' sh "$root/gui.sh" "$gui" "$hull" "$id" "$root" \
		> /dev/null 2>&1
	touch=$(timeout 60 "$hull" exec "$id" -- sh -c 'dumpsys input' 2>&1 |
		sed -n '/RecentQueue:/,/^ *[A-Z][a-zA-Z]*Queue/p' | grep 'source=TOUCHSCREEN.*action=DOWN' |
		tail -1 | sed -n 's/.*pointers=\[0: (\([0-9]*\)\.[0-9]*, \([0-9]*\)\.[0-9]*)\].*/\1 \2/p')
	cases=$((cases + 1))
	printf '%s\n' "$touch" | awk '{ exit !($1 > 330 && $1 < 390 && $2 > 580 && $2 < 700) }' ||
		fail "a click in hull-gui's Screen tab is a tap where it fell (got: $touch)" "$(cat "$root/gui.log")"
else
	printf 'cuttlefish: no hull-gui, xvfb-run or xdotool: the Screen tab not tried\n'
fi
# adb's door (Goal 7): the phone's adb at its address, port 5555, for an
# adb of the test's own by `adb connect`, through the relay into the
# phone's network namespace.
door_adb="env ANDROID_ADB_SERVER_PORT=5697 HOME=$root/door-home $cvd/bin/adb"
mkdir -p "$root/door-home"
out=$($door_adb connect "$address:5555" 2>&1)
says "adb connects to the phone's door" "$out" "connected to $address:5555"
out=$(timeout 60 $door_adb -s "$address:5555" shell getprop ro.product.model 2>&1)
says "and reaches the phone by it" "$out" 'Cuttlefish'
$door_adb kill-server > /dev/null 2>&1
# A phone for testing is awake and past its swipe lock screen: else it
# locks after a minute, and an app installed then runs behind it.
out=$(timeout 60 "$hull" exec "$id" -- sh -c \
	'echo "awake=$(settings get global stay_on_while_plugged_in) unlocked=$(locksettings get-disabled) saver=$(settings get secure screensaver_enabled)"' 2>&1)
says "a phone stays awake while plugged in, with no swipe lock screen" "$out" 'awake=7 unlocked=true saver=0'
out=$(timeout 60 "$hull" exec "$id" -- sh -c 'dumpsys window policy | grep -A2 KeyguardServiceDelegate' 2>&1)
says "and its keyguard is gone, not only disabled" "$out" 'showing=false'
says "launch_cvd's notice is in the run's log" "$(cat "$root/run/hull/core.log")" 'agree to Google Terms of Service'

# The security chip: secure_env serves KeyMint, Gatekeeper and the OEM
# lock from its TPM, and Android takes the remote HALs that reach it.
impls=
for p in $(pgrep -x secure_env); do
	{ tr '\0' '\n' < "/proc/$p/environ"; } 2>/dev/null | grep -q "^HOME=$root/" &&
		impls=$(tr '\0' ' ' < "/proc/$p/cmdline")
done
says "secure_env's KeyMint is the TPM's" "$impls" '-keymint_impl=tpm'
says "secure_env's Gatekeeper is the TPM's" "$impls" '-gatekeeper_impl=tpm'
says "secure_env's OEM lock is the TPM's" "$impls" '-oemlock_impl=tpm'
out=$(timeout 30 "$hull" exec "$id" -- sh -c 'service list | grep -E "keymint.IKeyMintDevice/default|IGatekeeper/default"' 2>&1)
says "Android has KeyMint" "$out" 'IKeyMintDevice/default'
says "Android has Gatekeeper" "$out" 'IGatekeeper/default'
# KeyMint: a key made in the TEE, signing and verifying -- and the TPM's
# non-volatile memory, NVChip in the instance's directory, written by a
# signature, as an idle interval leaves it.
nvchip=$(find "$root/cache/hull" -path '*/cuttlefish/instances/cvd-*/NVChip' 2>/dev/null | head -1)
out=$(timeout 60 "$hull" exec "$id" -- su 0 keystore_cli_v2 generate --name=hull --seclevel=tee 2>&1)
says "KeyMint makes a key in the TEE" "$out" 'GenerateKey: success'
says "the key's characteristics are the hardware's" "$out" 'Hardware:'
touch "$root/mark"
sleep 8
cases=$((cases + 1))
[ -n "$nvchip" ] && [ ! "$nvchip" -nt "$root/mark" ] || fail "the TPM's NVChip changed while idle, or is not there" "$nvchip"
touch "$root/mark"
sleep 1
out=$(timeout 60 "$hull" exec "$id" -- su 0 keystore_cli_v2 sign-verify --name=hull 2>&1)
says "the key signs and verifies" "$out" 'Verify: OK'
sleep 6
cases=$((cases + 1))
[ -n "$nvchip" ] && [ "$nvchip" -nt "$root/mark" ] || fail "a signature did not reach the TPM's NVChip" "$nvchip"
# Gatekeeper: a PIN enrolled, verified, a wrong one refused -- after
# KeyMint's control, as the PIN's derivation, minutes under TCG, goes on
# writing the TPM in system_server after its command is gone.
out=$(timeout 600 "$hull" exec "$id" -- locksettings set-pin 1234 2>&1)
says "a PIN is enrolled with Gatekeeper" "$out" "Pin set to '1234'"
out=$(timeout 600 "$hull" exec "$id" -- locksettings verify --old 1234 2>&1)
says "the PIN verifies" "$out" 'verified successfully'
timeout 600 "$hull" exec "$id" -- locksettings verify --old 9999 > /dev/null 2>&1
wrong=$?
cases=$((cases + 1))
[ "$wrong" != 0 ] || fail "a wrong PIN verified" ""

# (network nat): passt behind the mobile tap. The phone's data call has
# the modem's address on buried_eth0, waited for as the call comes up --
# five minutes after the boot under TCG, measured 2026-12-01; and
# the phone reaches the host, whose loopback passt maps to the gateway,
# the address before the phone's -- asked again while Android has the
# address and not yet its routes, "Network is unreachable".
tries=0
until address=$(timeout 30 "$hull" exec "$id" -- ip -4 -o addr show buried_eth0 2>&1) &&
      printf '%s' "$address" | grep -q 'inet ' || [ "$tries" -ge 120 ]; do
	tries=$((tries + 1))
	sleep 5
done
says "the phone's data call has the modem's address" "$address" 'inet 192.168.97.'
gateway=$(printf '%s\n' "$address" | sed -n 's|.*inet \([0-9.]*\)\.\([0-9]*\)/30.*|\1.\2|p' |
	awk -F. '{ printf "%s.%s.%s.%d", $1, $2, $3, $4 - 1 }')
python3 -I -c 'import socket
s = socket.socket()
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("127.0.0.1", 0))
s.listen(1)
print(s.getsockname()[1], flush=True)
s.settimeout(300)
c, _ = s.accept()
c.sendall(b"host-says-hello\n")
c.close()' > "$root/listen.out" 2>&1 &
listener=$!
# Its port once it has written it: a loaded host starts it late.
tries=0
until port=$(head -1 "$root/listen.out" 2> /dev/null) && [ -n "$port" ] || [ "$tries" -ge 60 ]; do
	tries=$((tries + 1))
	sleep 1
done
tries=0
until out=$(timeout 60 "$hull" exec "$id" -- sh -c "nc $gateway $port < /dev/null" 2>&1) &&
      printf '%s' "$out" | grep -q 'host-says-hello' || [ "$tries" -ge 24 ]; do
	tries=$((tries + 1))
	sleep 5
done
says "the phone reaches the host through passt" "$out" 'host-says-hello'
kill "$listener" 2> /dev/null
wait "$listener" 2> /dev/null

timeout 300 "$hull" stop "$id" > /dev/null 2>&1
wait "$keep" 2> /dev/null
cases=$((cases + 1))
[ "$(leftovers)" = 0 ] || fail "a stopped phone left its directory or processes" \
	"$(ls "$root/cache/hull" "$root/run/hull" 2>&1)"

# (accel tcg): qemu's TCG with its max CPU less AVX, MOVBE kept --
# under max, Qt's AVX2 blending faults in a vpmaskmovd (project.md 5.4).
# Read from the qemu wrapper the engine writes before launch_cvd starts;
# the phone is stopped long before it boots.
printf '(machine (backend mobile) (source "cuttlefish:%s") (memory "4G") (tuning (mobile (accel tcg))))\n' \
	"$cvd" > "$root/tcg.conf"
timeout 600 "$hull" run -f tcg.conf > "$root/tcg.out" 2>&1 &
tcg=$!
tries=0
until wrap=$(cat "$root"/cache/hull/cvd-*/qemu-wrap 2> /dev/null) && [ -n "$wrap" ] ||
      [ "$tries" -ge 60 ] || ! kill -0 "$tcg" 2> /dev/null; do
	tries=$((tries + 1))
	sleep 2
done
says "under (accel tcg) qemu emulates the CPU" "$wrap" 'b=tcg,thread=multi'
says "max less AVX, as an emu guest's" "$wrap" 'b=max,-avx,-avx2,-fma,-f16c,-avx-vnni,-vaes,-vpclmulqdq '
tcg_id=$(timeout 10 "$hull" ps 2>/dev/null | awk '/cuttlefish/ { print $1; exit }')
[ -n "$tcg_id" ] && timeout 300 "$hull" stop "$tcg_id" > /dev/null 2>&1
wait "$tcg" 2> /dev/null
cases=$((cases + 1))
[ "$(leftovers)" = 0 ] || fail "the stopped TCG phone left its directory or processes" \
	"$(ls "$root/cache/hull" "$root/run/hull" 2>&1)"

# An arm64 phone on this x86 host, where `hull cuttlefish fetch arm64` has
# kept one (or CUTTLEFISH_ARM64_DIR names one): the engine reads its
# boot.img's kernel as arm64's and runs the package's qemu-system-aarch64
# behind its wrapper, under TCG. Started, its qemu found by this test's
# directory and read -- a virt machine, a max CPU -- and stopped; its boot,
# about 17 minutes, is not waited for (project.md section 5.4 measured it).
arm=${CUTTLEFISH_ARM64_DIR:-}
if [ -z "$arm" ]; then
	for try in "$HOME"/.cache/hull/cuttlefish-arm64-*/cf; do
		[ -x "$try/bin/launch_cvd" ] && arm=$try
	done
fi
if [ -n "$arm" ] && [ -x "$arm/bin/launch_cvd" ]; then
	printf '(machine (backend mobile) (source "cuttlefish:%s") (memory "4G"))\n' "$arm" > "$root/arm.conf"
	timeout 900 "$hull" run -f arm.conf > "$root/arm.out" 2>&1 &
	armrun=$!
	cmd=
	tries=0
	while [ -z "$cmd" ] && [ "$tries" -lt 90 ] && kill -0 "$armrun" 2> /dev/null; do
		for p in $(ps -eo pid= -o comm= | awk '$2 == "qemu-real" { print $1 }'); do
			c=$(tr '\0' ' ' < "/proc/$p/cmdline" 2> /dev/null)
			case $c in *"$root"*) cmd=$c ;; esac
		done
		tries=$((tries + 1))
		sleep 5
	done
	says "an arm64 phone's qemu is emulating a virt machine" "$cmd" '-machine virt'
	says "with a max CPU" "$cmd" '-cpu max'
	arm_id=$(timeout 10 "$hull" ps 2>/dev/null | awk '/cuttlefish/ { print $1; exit }')
	[ -n "$arm_id" ] && timeout 300 "$hull" stop "$arm_id" > /dev/null 2>&1
	wait "$armrun" 2> /dev/null
	cases=$((cases + 1))
	[ "$(leftovers)" = 0 ] || fail "the stopped arm64 phone left its directory or processes" \
		"$(ls "$root/cache/hull" "$root/run/hull" 2>&1)"
else
	printf 'cuttlefish: no arm64 phone (hull cuttlefish fetch arm64), not tried\n'
fi

printf 'cuttlefish: %d cases, %d failed\n' "$cases" "$failures"
[ "$failures" = 0 ] || { cat "$root/run/hull/core.log" 2> /dev/null | tail -20; exit 1; }
rm -rf "$root"
