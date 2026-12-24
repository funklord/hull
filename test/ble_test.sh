#!/bin/sh
# ble_test.sh -- Bluetooth LE between vms on an air (project.md section 8.3,
# Bluetooth): each machine's agent the controller behind /dev/vhci, the
# guests' own kernel and BlueZ tools above it. Two cases at once, on two
# airs, the machines placed by `hull air NAME place` at 0 dBm, as a BLE
# radio commonly sends:
#
#   scanning: an advertiser (btmgmt add-adv) and a scanner (btmgmt find)
#   5 m apart, where the path loss -- 40 dB at a metre, 30 dB for each
#   tenfold -- gives -61 dBm, which the scan reports; then the scanner 60 m
#   off (-93, below the air's -90) finds nothing.
#
#   a connection: a peripheral advertising and listening (l2test -r on LE
#   PSM 128) and a central 5 m off that finds it and sends to it over L2CAP
#   (l2test -s); walked 80 m off, the link drops on both sides by the
#   supervision timeout, as walking out of range does.
#
# Not part of `make check`, which needs no KVM: `make check-ble` runs it.
# It needs btmgmt, l2test, hcitool and script on the host, whose / the
# machines run on, read-only beneath an overlay; btmgmt is run under
# script, as it writes nothing and never ends without a terminal. Every run
# is under `timeout`, and every wait here is counted. Its core is its own,
# its runtime directory under $BUILD_DIR, removed at the end with what the
# machines printed.

set -u

hull=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
dir=${BUILD_DIR:?}/test/ble
case $dir in
*/test/ble) rm -rf -- "$dir" ;;
esac
mkdir -p "$dir/run"
dir=$(cd "$dir" && pwd)
XDG_RUNTIME_DIR=$dir/run
export XDG_RUNTIME_DIR
export HULL_CORE_IDLE=5
chmod 700 "$XDG_RUNTIME_DIR"
cases=0
failures=0
scan_air=scan-$$
link_air=link-$$

fail() {
	failures=$((failures + 1))
	printf 'FAIL: %s\n' "$1"
	printf '%s\n' "$2" | sed 's/^/    /'
}

if [ ! -r /dev/kvm ] || [ ! -w /dev/kvm ] || [ ! -w /dev/vhost-vsock ]; then
	printf 'ble: needs /dev/kvm and /dev/vhost-vsock open to this user\n'
	exit 1
fi
for tool in /usr/bin/btmgmt /usr/bin/l2test /usr/bin/hcitool /usr/bin/script; do
	if [ ! -x "$tool" ]; then
		printf 'ble: skipped: the host has no %s, which the machines run\n' "$tool"
		exit 0
	fi
done

# The machines' shell: btmgmt under a terminal, its carriage returns gone.
bt='bt() { timeout 15 script -qc \"btmgmt $*\" /dev/null < /dev/null | tr -d '"'\\\\r'"'; };'
# The advertiser's data, its complete local name: hull-ble.
name=090968756c6c2d626c65

# Each placed by its spec, X metres east at 0 dBm, before it starts: placed
# by the CLI once running, the scanner's first find could come before the
# places did and hear the default -50 (check-ble, 2026-12-24).
machine() { # NAME AIR X SCRIPT
	printf '(machine (source "dir:/") (backend vm) (mutable overlay) (network none) (hostname "%s") (bluetooth (air "%s")) (place (x %s) (y 0) (tx 0)) (command "/bin/sh" "-c" "%s"))\n' \
		"$1" "$2" "$3" "$bt $4" > "$dir/$1.conf"
}

# Not connectable, so the kernel advertises from a random address of its own.
machine adv "$scan_air" 0 "bt power on; bt add-adv -d $name 1; sleep 50"
# Finds once where it was put, says so, and finds again 8 s later.
machine scan "$scan_air" 5 "bt power on; sleep 3; echo first; bt find -l; echo between; sleep 8; echo second; bt find -l; echo done"
# Connectable, and listening on LE PSM 128; its links each second.
machine per "$link_air" 0 "bt power on; bt add-adv -c -d $name 1; timeout 55 l2test -r -V le_public -P 0x0080 > /tmp/l2.out 2>&1 & for i in \$(seq 1 55); do sleep 1; echo t=\$i links=\$(hcitool con | grep -c LE); done; tail -3 /tmp/l2.out"
# Finds the peripheral, connects and sends 40 bytes each 200 ms.
machine cen "$link_air" 5 "bt power on; a=\$(bt find -l | awk '/dev_found/ { print \$3; exit }'); echo peer=\$a; timeout 40 l2test -s -V le_public -P 0x0080 -b 40 -D 200 \$a > /tmp/l2.out 2>&1 & for i in \$(seq 1 40); do sleep 1; echo t=\$i links=\$(hcitool con | grep -c LE); done; grep -c 'Send failed' /tmp/l2.out | sed 's/^/failed=/'"

# `hull air` until the machine is on the air, ten seconds at most.
place() { # AIR MACHINE X Y
	tries=0
	until "$hull" air "$1" place "$2" "$3" "$4" tx=0 > "$dir/place.out" 2>&1; do
		tries=$((tries + 1))
		[ "$tries" -lt 20 ] || { cat "$dir/place.out"; return 1; }
		sleep 0.5
	done
}
# A line in a machine's output, waited for SECONDS at most.
wait_for() { # FILE PATTERN SECONDS
	tries=0
	until grep -q "$2" "$1" 2> /dev/null; do
		tries=$((tries + 1))
		[ "$tries" -lt $(($3 * 2)) ] || return 1
		sleep 0.5
	done
}

for m in adv scan per cen; do
	(cd / && timeout -k 2 80 "$hull" run -f "$dir/$m.conf" > "$dir/$m.out" 2>&1) &
	eval "pid_$m=\$!"
done
placed=yes
# The scanner 60 m off once its first find is done.
wait_for "$dir/scan.out" '^between' 40 && place "$scan_air" scan 60 0 && placed="$placed far"
# The central 80 m off, walked there in 2 s, once its link has carried 5 s.
wait_for "$dir/cen.out" '^t=[0-9]* links=1' 40 && sleep 5 &&
	"$hull" air "$link_air" move cen 80 0 2 > "$dir/move.out" 2>&1 && placed="$placed walked"
wait $pid_adv
wait $pid_scan
wait $pid_per
wait $pid_cen

scan=$(grep -v ': emulated: ' "$dir/scan.out")
first=$(printf '%s\n' "$scan" | sed -n '/^first/,/^between/p')
second=$(printf '%s\n' "$scan" | sed -n '/^second/,/^done/p')
cases=$((cases + 1))
[ "$placed" = "yes far walked" ] ||
	fail "the machines were not all placed, moved and connected" "placed: $placed $(cat "$dir/place.out" "$dir/move.out" 2> /dev/null)
$scan
$(cat "$dir/cen.out")"
cases=$((cases + 1))
printf '%s\n' "$first" | grep -q '^hci0 dev_found: [0-9A-F:]* type LE [A-Za-z]* rssi -61 ' &&
	printf '%s\n' "$first" | grep -qx 'name hull-ble' ||
	fail "5 m from the advertiser, the scan did not find it at -61 dBm by its name" "$scan
$(cat "$dir/adv.out")"
cases=$((cases + 1))
printf '%s\n' "$second" | grep -q 'discovering off' && ! printf '%s\n' "$second" | grep -q 'dev_found' ||
	fail "60 m from the advertiser, beyond the air's -90, the scan found it, or did not run" "$scan"

cen=$(grep -v ': emulated: ' "$dir/cen.out")
per=$(grep -v ': emulated: ' "$dir/per.out")
cases=$((cases + 1))
printf '%s\n' "$cen" | grep -q '^peer=48:55:4C:' && printf '%s\n' "$cen" | grep -q '^t=[0-9]* links=1$' &&
	printf '%s\n' "$per" | grep -q '^t=[0-9]* links=1$' &&
	printf '%s\n' "$per" | grep -Eq 'l2test\[[0-9]+\]: [1-9][0-9]* bytes in ' ||
	fail "5 m apart, the central did not connect to the peripheral and send to it over L2CAP" "$cen
$per"
# After the walk: neither has the link, the central's sends failing.
cases=$((cases + 1))
printf '%s\n' "$cen" | sed -n '/^t=[0-9]* links=1$/,$p' | grep -q '^t=[0-9]* links=0$' &&
	printf '%s\n' "$cen" | grep -q '^failed=[1-9]' &&
	printf '%s\n' "$per" | sed -n '/^t=[0-9]* links=1$/,$p' | grep -q '^t=[0-9]* links=0$' ||
	fail "walked 80 m off, the link did not drop on both sides" "$cen
$per"

case $dir in
*/test/ble) rm -rf -- "$dir" ;;
esac
printf 'ble: %u cases, %u failed\n' "$cases" "$failures"
[ "$failures" -eq 0 ]
