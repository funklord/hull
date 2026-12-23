#!/bin/sh
# air_board_test.sh -- an emulated ESP32's WiFi on an air (project.md
# section 8.2, Airs): MicroPython's station, in hull's build of Espressif's
# qemu, joins an open access point hostapd runs in a vm on mac80211_hwsim,
# both on one air of the core's, and the access point pings it; a C3's
# the same, where hull's riscv32 qemu is built; then two
# such access points of one network, placed 400 m apart, and the board
# walked from the first to the second, where it joins anew as the first
# goes out of range -- what a person carrying it would see. The board runs
# under (icount 3), as check-board's do, its seconds its own: on a loaded
# host about half the host's, so its waits are long and its loops end by
# its count, which the host waits for.
#
# Run by `make check-air`, after air_test.sh: the access points are vms,
# which need KVM and hostapd as that suite does. It needs too the qemu `make
# esp-qemu-lora` builds, named by HULL_ESP_LORA_QEMU, and MicroPython for
# the ESP32, which `hull esp fetch micropython esp32` puts in the user's
# cache; without either it says so and passes, as check-board does. Every
# run is under `timeout`; the vms' scripts end by their loops' counts,
# hostapd by its timeout, the board's by the MicroPython loop's. Its core is
# its own, its runtime directory under $BUILD_DIR, removed at the end with
# what the machines printed.

set -u

hull=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
here=$(cd "$(dirname "$0")" && pwd)
dir=${BUILD_DIR:?}/test/air-board
case $dir in
*/test/air-board) rm -rf -- "$dir" ;;
esac
mkdir -p "$dir/run"
dir=$(cd "$dir" && pwd)
XDG_RUNTIME_DIR=$dir/run
export XDG_RUNTIME_DIR
export HULL_CORE_IDLE=5
chmod 700 "$XDG_RUNTIME_DIR"
cases=0
failures=0

fail() {
	failures=$((failures + 1))
	printf 'FAIL: %s\n' "$1"
	printf '%s\n' "$2" | sed 's/^/    /'
}

if [ ! -r /dev/kvm ] || [ ! -w /dev/kvm ] || [ ! -w /dev/vhost-vsock ]; then
	printf 'air-board: needs /dev/kvm and /dev/vhost-vsock open to this user\n'
	exit 1
fi
for tool in /usr/sbin/hostapd /usr/sbin/iw; do
	if [ ! -x "$tool" ]; then
		printf 'air-board: skipped: the host has no %s, which the access points run\n' "$tool"
		exit 0
	fi
done
if [ -z "${HULL_ESP_LORA_QEMU:-}" ] || [ ! -x "$HULL_ESP_LORA_QEMU" ]; then
	printf 'air-board: skipped: no qemu of make esp-qemu-lora named by HULL_ESP_LORA_QEMU\n'
	exit 0
fi
if ! mp=$(timeout 300 "$hull" esp fetch micropython esp32 2> "$dir/fetch.out") || [ ! -f "$mp" ]; then
	printf 'air-board: skipped: no MicroPython for the ESP32: %s\n' "$(cat "$dir/fetch.out")"
	exit 0
fi
ln -s "$mp" "$dir/mp.fw"

# ap NAME AIR CHANNEL SECONDS: an open access point, network "open-air", on
# 192.168.79.1, saying each second the stations joined to it and whether
# 192.168.79.2, the board, answers its ping.
ap() {
	printf '(machine (source "dir:/") (backend vm) (mutable overlay) (network none) (hostname "%s") (wifi (air "%s") (radios 1)) (command "/bin/sh" "-c" "printf %s > /tmp/h.conf; echo bssid=$(cat /sys/class/net/wlan0/address); ip addr add 192.168.79.1/24 dev wlan0; timeout %s hostapd /tmp/h.conf > /dev/null & for i in $(seq 1 %s); do sleep 1; echo t=$i $(iw dev wlan0 station dump | sed -n %s); ping -c 1 -W 1 192.168.79.2 > /dev/null 2>&1 && echo t=$i pinged; done"))\n' \
		"$1" "$2" "'interface=wlan0\\\\ndriver=nl80211\\\\nssid=open-air\\\\nhw_mode=g\\\\nchannel=$3\\\\n'" \
		"$4" "$4" "'s/^Station \\\\([0-9a-f:]*\\\\).*/sta=\\\\1/p'" > "$dir/$1.conf"
}
board() { # NAME AIR
	printf '(machine (backend pc) (hostname "%s") (source "image:./mp.fw") (tuning (pc (machine esp32-devkitc) (wifi (air "%s")) (icount 3))))\n' \
		"$1" "$2" > "$dir/$1.conf"
}
# Until the board's MicroPython is up, a minute at most.
booted() { # NAME
	tries=0
	until grep -aq 'MicroPython v' "$dir/$1.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
	sleep 2
}

# Joined, at the air's default signal, -50 dBm, with no table: the open
# access point's beacons heard on channel 1, the station authenticated and
# associated by hostapd's own answers, and pinged across.
air=open-$$
ap oap "$air" 1 260
board eb "$air"
(cd / && timeout -k 2 290 "$hull" run -f "$dir/oap.conf" > "$dir/oap.out" 2>&1) &
oap=$!
sleep 3
(cd "$dir" && HULL_ESP_LORA_QEMU=$HULL_ESP_LORA_QEMU exec timeout -k 2 290 "$hull" run -f "$dir/eb.conf" \
	> "$dir/eb.out" 2>&1) &
eb=$!
booted eb
said=$(timeout 230 python3 -I "$here/board/mp_air.py" "$hull" eb open-air 192.168.79.2 60 200 2>&1)
timeout 30 "$hull" stop eb > /dev/null 2>&1
timeout 30 "$hull" stop oap > /dev/null 2>&1
wait $eb
wait $oap
printf '%s\n' "$said" > "$dir/eb.said"
cases=$((cases + 1))
printf '%s\n' "$said" | grep -q '^t=[0-9]* wifi True 1010 -50$' && grep -aq 'esp32_wifi: air: the radio is on' "$dir/eb.out" ||
	fail "an ESP32 did not join the open access point on the air, at -50 dBm" "$said
$(grep -a 'esp32_wifi' "$dir/eb.out" | tail -5)"
cases=$((cases + 1))
grep -q '^t=[0-9]* sta=' "$dir/oap.out" && grep -q '^t=[0-9]* pinged$' "$dir/oap.out" ||
	fail "the access point did not have the ESP32 as its station, or its pings were not answered" "$(cat "$dir/oap.out")"

# And a C3's, lcgamboa's other MAC, on the same model of the air, where
# hull's riscv32 qemu is beside the xtensa one: joined and pinged, its RSSI
# the table's as the ESP32's is.
if [ -x "$(dirname "$HULL_ESP_LORA_QEMU")/qemu-system-riscv32" ] &&
   c3=$(timeout 300 "$hull" esp fetch micropython esp32c3 2> "$dir/fetch3.out") && [ -f "$c3" ]; then
	ln -s "$c3" "$dir/c3.fw"
	air=c3-$$
	ap cap "$air" 1 260
	sed 's/(hostname "eb")/(hostname "e3")/; s/mp\.fw/c3.fw/; s/(machine esp32-devkitc)/(machine esp32c3)/; s/(air "[^"]*")/(air "'"$air"'")/' \
		"$dir/eb.conf" > "$dir/e3.conf"
	(cd / && timeout -k 2 290 "$hull" run -f "$dir/cap.conf" > "$dir/cap.out" 2>&1) &
	cap=$!
	sleep 3
	(cd "$dir" && HULL_ESP_LORA_QEMU=$HULL_ESP_LORA_QEMU exec timeout -k 2 290 "$hull" run -f "$dir/e3.conf" \
		> "$dir/e3.out" 2>&1) &
	e3=$!
	booted e3
	said3=$(timeout 230 python3 -I "$here/board/mp_air.py" "$hull" e3 open-air 192.168.79.2 40 200 2>&1)
	timeout 30 "$hull" stop e3 > /dev/null 2>&1
	timeout 30 "$hull" stop cap > /dev/null 2>&1
	wait $e3
	wait $cap
	cases=$((cases + 1))
	printf '%s\n' "$said3" | grep -q '^t=[0-9]* wifi True 1010 -50$' && grep -q '^t=[0-9]* pinged$' "$dir/cap.out" ||
		fail "an ESP32-C3 did not join the open access point on the air and answer its pings" "$said3
$(cat "$dir/cap.out")"
else
	printf 'air-board: no C3 tried: no qemu-system-riscv32 beside %s, or no MicroPython for it\n' "$HULL_ESP_LORA_QEMU"
fi

# Walked: the access points of one network 400 m apart on channels 1 and
# 6, the board 5 m from the first. By the air's path loss, 40 dB at a metre
# and an exponent of 3, it hears the first at -41 and the second not at
# all; walked to 5 m from the second over 30 s, the first falls below -90
# past 215 m, its beacons stop, and the station joins the second, which it
# hears from 185 m on.
air=walk-$$
ap wap1 "$air" 1 450
ap wap2 "$air" 6 450
board ew "$air"
place() { # MACHINE X Y
	tries=0
	until "$hull" air "$air" place "$@" > "$dir/place.out" 2>&1; do
		tries=$((tries + 1))
		[ "$tries" -lt 40 ] || { cat "$dir/place.out"; return 1; }
		sleep 0.5
	done
}
(cd / && timeout -k 2 480 "$hull" run -f "$dir/wap1.conf" > "$dir/wap1.out" 2>&1) &
wap1=$!
(cd / && timeout -k 2 480 "$hull" run -f "$dir/wap2.conf" > "$dir/wap2.out" 2>&1) &
wap2=$!
(cd "$dir" && HULL_ESP_LORA_QEMU=$HULL_ESP_LORA_QEMU exec timeout -k 2 480 "$hull" run -f "$dir/ew.conf" \
	> "$dir/ew.out" 2>&1) &
ew=$!
placed=""
place wap1 0 0 && place wap2 400 0 && place ew 5 0 && placed=yes
booted ew
timeout 420 python3 -I "$here/board/mp_air.py" "$hull" ew open-air 192.168.79.2 120 400 > "$dir/ew.said" 2>&1 &
said=$!
# Joined to the first, then walked.
tries=0
until grep -q '^t=[0-9]* sta=' "$dir/wap1.out" 2> /dev/null || [ "$tries" -ge 90 ]; do
	tries=$((tries + 1))
	sleep 1
done
sleep 5
"$hull" air "$air" move ew 395 0 30 > "$dir/move.out" 2>&1 && placed="$placed moved"
wait $said
timeout 30 "$hull" stop ew > /dev/null 2>&1
timeout 30 "$hull" stop wap1 > /dev/null 2>&1
timeout 30 "$hull" stop wap2 > /dev/null 2>&1
wait $ew
wait $wap1
wait $wap2
walk=$(cat "$dir/ew.said")
cases=$((cases + 1))
[ "$placed" = "yes moved" ] && grep -q '^t=[0-9]* sta=' "$dir/wap1.out" && grep -q '^t=[0-9]* pinged$' "$dir/wap1.out" &&
	printf '%s\n' "$walk" | grep -q '^t=[0-9]* wifi True 1010 -41$' ||
	fail "placed 5 m from the first access point, the ESP32 did not join it at -41" "placed: $placed $(cat "$dir/move.out")
$(cat "$dir/wap1.out")
$walk"
cases=$((cases + 1))
grep -q '^t=[0-9]* sta=' "$dir/wap2.out" && grep -q '^t=[0-9]* pinged$' "$dir/wap2.out" &&
	printf '%s\n' "$walk" | grep '^t=[0-9]* wifi ' | tail -1 | grep -q ' wifi True 1010 -41$' ||
	fail "walked to 5 m from the second access point, the ESP32 did not join it there" "$(cat "$dir/wap2.out")
$walk
$(grep -a 'esp32_wifi' "$dir/ew.out" | tail -5)"

case $dir in
*/test/air-board) rm -rf -- "$dir" ;;
esac
printf 'air-board: %u cases, %u failed\n' "$cases" "$failures"
[ "$failures" -eq 0 ]
