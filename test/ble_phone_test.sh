#!/bin/sh
# ble_phone_test.sh -- an emulated phone's Bluetooth LE on an air (project.md
# section 8.3, Bluetooth): Android's own stack on hull's controller, and an
# ESP32-C3 on MicroPython's NimBLE 5 m from it:
#
#   an app's calls in the phone (test/phone_probe.java) find the C3 by its
#   name at -61 dBm, connect, read and write its characteristics, pair and
#   read again; a bond the C3 has not kept is refused, and the phone
#   connects afterwards all the same;
#
#   the C3 finds the phone's advertiser, reads and writes its server's
#   characteristics, and loses the link as the phone is put 80 m off.
#
# Run by `make check-ble` with hull and the probe's dex. It needs KVM, an
# Android SDK with an x86_64 Google APIs image, the qemu `make esp-qemu-lora`
# builds, named by HULL_ESP_LORA_QEMU, and MicroPython, which `hull esp fetch
# micropython` puts in the user's cache. Without one of these it says so and
# passes. Every run is under `timeout` and every wait counted. Its core is
# its own, its runtime directory under $BUILD_DIR, removed at the end with
# what the machines printed.

set -u

hull=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
here=$(cd "$(dirname "$0")" && pwd)
probe=
[ -n "${2:-}" ] && probe=$(cd "$(dirname "$2")" && pwd)/$(basename "$2")
dir=${BUILD_DIR:?}/test/ble-phone
case $dir in
*/test/ble-phone) rm -rf -- "$dir" ;;
esac
mkdir -p "$dir/run"
dir=$(cd "$dir" && pwd)
XDG_RUNTIME_DIR=$dir/run
export XDG_RUNTIME_DIR
export HULL_CORE_IDLE=5
unset DISPLAY
chmod 700 "$XDG_RUNTIME_DIR"
cases=0
failures=0
air=ble-$$

fail() {
	failures=$((failures + 1))
	printf 'FAIL: %s\n' "$1"
	printf '%s\n' "$2" | sed 's/^/    /'
}

image=
for sdk in "${ANDROID_SDK_ROOT:-}" "${ANDROID_HOME:-}" "$HOME/Android/Sdk" \
	"${XDG_CACHE_HOME:-$HOME/.cache}/hull/android-sdk"; do
	if [ -n "$sdk" ] && [ -x "$sdk/emulator/emulator" ]; then
		for d in "$sdk"/system-images/android-*/google_apis/x86_64; do
			[ -d "$d" ] && image=$d
		done
		break
	fi
done
if [ -z "$image" ] || [ -z "$probe" ] || [ ! -w /dev/kvm ]; then
	printf 'ble-phone: skipped: no SDK with an emulator and an x86_64 Google APIs image, no probe built, or no /dev/kvm\n'
	exit 0
fi
if [ -z "${HULL_ESP_LORA_QEMU:-}" ] || [ ! -x "$(dirname "$HULL_ESP_LORA_QEMU")/qemu-system-riscv32" ]; then
	printf 'ble-phone: skipped: no qemu of make esp-qemu-lora, for the C3, named by HULL_ESP_LORA_QEMU\n'
	exit 0
fi
if ! mp=$(timeout 300 "$hull" esp fetch micropython esp32c3 2> "$dir/fetch.out") || [ ! -f "$mp" ]; then
	printf 'ble-phone: skipped: no MicroPython for the ESP32-C3: %s\n' "$(cat "$dir/fetch.out")"
	exit 0
fi
ln -s "$mp" "$dir/c3.fw"
api=$(basename "$(dirname "$(dirname "$image")")" | sed 's/^android-//')

printf '(machine (backend mobile) (hostname "p") (source "android:%s/google_apis/x86_64") (memory "3G") (bluetooth (air "%s")) (place (x 5) (y 0) (tx 0)) (command "sh" "-c" "echo up; while [ ! -e /data/local/tmp/end ]; do sleep 1; done"))\n' \
	"$api" "$air" > "$dir/p.conf"
printf '(machine (backend pc) (hostname "c3") (source "image:./c3.fw") (bluetooth (air "%s")) (place (x 0) (y 0) (tx 0)) (tuning (pc (machine esp32c3) (icount 3))))\n' \
	"$air" > "$dir/c3.conf"

# What the C3 prints of a line typed to it: say.py's LINE PATTERN pairs.
say() { # SECONDS LINE PATTERN ...
	wait=$1
	shift
	timeout 600 python3 -I "$here/board/say.py" "$hull" c3 "$dir/c3.out" "$wait" "$@"
}
in_phone() { # SECONDS WORDS: the probe with these
	timeout "$1" "$hull" exec p -- sh -c \
		"CLASSPATH=/data/local/tmp/probe.dex app_process / phone_probe $2" 2>&1 | tr -d '\r'
}
wait_for() { # FILE PATTERN SECONDS
	tries=0
	until grep -aq "$2" "$1" 2> /dev/null; do
		tries=$((tries + 1))
		[ "$tries" -lt $(($3 * 2)) ] || return 1
		sleep 0.5
	done
}
advertise() {
	say 60 "b.gap_advertise(100000, b'\\x02\\x01\\x06\\x05\\x09huc3'); print('adver', 'tising')" '^adver tising' > "$dir/say.out"
}
# hull's controller's own account of the phone's Bluetooth.
radio() {
	cat "$dir"/run/hull/android-*/radio.log 2>&1 | tail -n 30
}

for m in p c3; do
	(cd / && timeout -k 2 1500 "$hull" run -f "$dir/$m.conf" > "$dir/$m.out" 2>&1) &
	eval "pid_$m=\$!"
done
up=yes
wait_for "$dir/c3.out" '^>>> ' 180 || up="$up, but not the C3"
wait_for "$dir/p.out" '^up' 600 || up="$up, but not the phone"
timeout 60 "$hull" exec p -- sh -c 'cat > /data/local/tmp/probe.dex' < "$probe"
started=$(say 60 "import bluetooth; b = bluetooth.BLE(); b.active(True); print('address', b.config('mac')[1].hex(':'))" \
	'^address .*' \
	"b.irq(lambda e, d: print('irq', e, [bytes(x) if isinstance(x, memoryview) else x for x in d]))" '^>>>' \
	"U = bluetooth.UUID; ((r, w),) = b.gatts_register_services(((U(0x180f), ((U(0x2a19), 0x12), (U(0x2a1a), 0x08))),)); b.gatts_write(r, b'hello from the C3'); b.config(io=3, bond=False, mitm=False, le_secure=True); print('serving', r, w)" \
	'^serving .*')
c3=$(printf '%s\n' "$started" | sed -n '1s/^address //p' | tr a-f A-F)
on=$(timeout 120 "$hull" exec p -- sh -c \
	'i=0; until [ "$(cmd bluetooth_manager wait-for-state:STATE_ON 2>&1 | grep -c Success)" -eq 1 ] || [ $i -ge 20 ]; do sleep 1; i=$((i + 1)); done; dumpsys bluetooth_manager | sed -n 1,4p' 2>&1)
cases=$((cases + 1))
[ "$up" = yes ] && [ -n "$c3" ] && printf '%s\n' "$on" | grep -q 'state: ON' ||
	fail "the phone's Bluetooth and the C3's did not start" "up: $up
$started
$on
$(tail -n 10 "$dir/p.out" "$dir/c3.out" 2>&1)
$(radio)"
if [ "$failures" -ne 0 ]; then
	for m in p c3; do
		timeout 60 "$hull" stop "$m" > /dev/null 2>&1
	done
	wait "$pid_p" "$pid_c3"
	printf 'ble-phone: %u cases, %u failed, the rest not tried\n' "$cases" "$failures"
	exit 1
fi

# The phone serves, before any bond: the C3 finds it, reads it and tells it.
in_phone 150 "serve huphone 100" > "$dir/serve.out" &
serving=$!
sleep 15
scan=$(say 60 "b.gap_scan(8000, 30000, 30000, True)" 'irq 5 .*huphone.*' "" 'irq 6 .*')
at=$(printf '%s\n' "$scan" | sed -n "s/.*irq 5 \[\([01]\), \(b['\"].*['\"]\), [04], -[0-9]*, .*/\1, \2/p" | head -n 1)
cases=$((cases + 1))
printf '%s\n' "$scan" | grep -q 'irq 5 .*, 0, -61, .*huphone' ||
	fail "the C3's scan did not find the phone at -61 dBm by its name" "$scan"
met=$(say 60 "b.gap_connect(${at:-0, bytes(6)}, 30000)" 'irq [78] .*')
n=$(printf '%s\n' "$met" | sed -n 's/.*irq 7 \[\([0-9]*\),.*/\1/p')
n=${n:-0}
met="$met
$(say 60 "b.gattc_discover_characteristics($n, 1, 65535)" 'irq 12 .*')"
value() { # UUID: its value's handle
	sed -n "s/.*irq 11 \[$n, [0-9]*, \([0-9]*\), [0-9]*, UUID($1)\].*/\1/p" "$dir/c3.out" | tail -n 1
}
r=$(value 0x2a19)
w=$(value 0x2a1a)
told=$(say 60 "b.gattc_read($n, ${r:-0})" 'irq 15 .*' "b.gattc_write($n, ${w:-0}, b'from the C3', 1)" 'irq 17 .*')
cases=$((cases + 1))
printf '%s\n' "$told" | grep -q "irq 15 .*hello from the phone" && printf '%s\n' "$told" | grep -q "irq 17 \[$n, ${w:-none}, 0\]" ||
	fail "the C3 did not connect to the phone's server, read it and write to it" "$met
$told
$(radio)"
"$hull" air "$air" place p 80 0 tx=0 > "$dir/place.out" 2>&1
lost=$(say 60 "print('walk', 'ed')" '^walk ed' "" 'walk ed
(.*
)*.*irq 8 .*' | tail -n 1)
wait "$serving"
served=$(cat "$dir/serve.out")
cases=$((cases + 1))
printf '%s\n' "$lost" | grep -q 'irq 8 ' && printf '%s\n' "$served" | grep -q "^was told from the C3" &&
	printf '%s\n' "$served" | grep -q "^left by $c3" ||
	fail "the phone 80 m off, the link did not drop on both sides" "$lost
$served
$(cat "$dir/place.out")"

# The phone's scan, 80 m off and back at 5.
advertise
far=$(in_phone 90 "ble huc3")
"$hull" air "$air" place p 5 0 tx=0 > "$dir/place.out" 2>&1
near=$(in_phone 150 "ble huc3 bond")
cases=$((cases + 1))
printf '%s\n' "$far" | grep -q '^bluetooth on' && ! printf '%s\n' "$far" | grep -q '^found' &&
	printf '%s\n' "$near" | grep -qx "found huc3 $c3 at -61 dBm" ||
	fail "the phone did not hear the C3 by where it stands" "80 m: $far
5 m: $near"
wrote=$(say 30 "print('written', b.gatts_read(w))" '^written .*')
cases=$((cases + 1))
printf '%s\n' "$near" | grep -qx 'read 0 hello from the C3' && [ "$wrote" = "written b'from the phone'" ] ||
	fail "the phone did not read and write the C3's characteristics" "$near
$wrote
$(radio)"
cases=$((cases + 1))
printf '%s\n' "$near" | grep -qx 'paired' && printf '%s\n' "$near" | grep -qx 'after it, read 0 hello from the C3' &&
	grep -aEq 'irq 28 \[[0-9]+, 1, 0, 0, 16\]' "$dir/c3.out" ||
	fail "the phone did not pair with the C3 and read it over the encrypted link" "$near
$(tail -n 10 "$dir/c3.out")
$(radio)"

# The phone has a key, the C3 none: encryption refused, which Android calls
# an authentication failure (5) and hangs up on. Its stack asks for that,
# a read and an update all at once, and a controller that passed them on so
# had the C3 end the link (8), and the phone in no state to connect again.
advertise
refused=$(in_phone 150 "ble huc3 pair")
advertise
after=$(in_phone 150 "ble huc3")
cases=$((cases + 1))
printf '%s\n' "$refused" | grep -qx 'lost 5' && printf '%s\n' "$after" | grep -qx 'read 0 hello from the C3' ||
	fail "a bond the C3 had not kept was not refused, or nothing connected after it" "$refused
then: $after
$(radio)"

timeout 30 "$hull" exec p -- touch /data/local/tmp/end > /dev/null 2>&1
timeout 60 "$hull" stop c3 > /dev/null 2>&1
wait "$pid_p"
status=$?
wait "$pid_c3"
left=$(pgrep -f 'hull --hull-phone-radio' | while read -r p; do
	tr '\0' '\n' < "/proc/$p/environ" 2> /dev/null | grep -qx "XDG_RUNTIME_DIR=$XDG_RUNTIME_DIR" && echo "$p"
done)
cases=$((cases + 1))
[ "$status" -eq 0 ] && [ -z "$left" ] ||
	fail "the phone did not end, its controller with it" "exit $status, still running: $left"

if [ "$failures" -eq 0 ]; then
	case $dir in
	*/test/ble-phone) rm -rf -- "$dir" ;;
	esac
fi
printf 'ble-phone: %u cases, %u failed\n' "$cases" "$failures"
[ "$failures" -eq 0 ]
