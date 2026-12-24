#!/bin/sh
# wpan_test.sh -- IEEE 802.15.4 between vms on an air (project.md section
# 8.4, 802.15.4): each machine's wpan0 one of mac802154_hwsim's radios, the
# agent its air through the other, and the guests' own 6LoWPAN above it
# (ip link add ... type lowpan). The machines are placed by their plans at
# 0 dBm, as an 802.15.4 radio commonly sends, on channel 15:
#
#   a responder at 0 m, and a pinger 10 m off (-70 dBm by the path loss,
#   40 dB at a metre and 30 for each tenfold) whose pings of 300 bytes,
#   three 6LoWPAN fragments each, are answered; moved 60 m off (-93,
#   below WiFi's and Bluetooth's -90 and above 802.15.4's -100), still
#   answered; moved 300 m off (-114), none answered.
#
#   a third machine 10 m off on channel 20, whose pings are never
#   answered: another channel is not heard.
#
# Not part of `make check`, which needs no KVM: `make check-wpan` runs it.
# It needs ip and ping on the host, whose / the machines run on, read-only
# beneath an overlay. Every run is under `timeout`, and every wait here is
# counted. Its core is its own, its runtime directory under $BUILD_DIR,
# removed at the end with what the machines printed.

set -u

hull=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
dir=${BUILD_DIR:?}/test/wpan
case $dir in
*/test/wpan) rm -rf -- "$dir" ;;
esac
mkdir -p "$dir/run"
dir=$(cd "$dir" && pwd)
XDG_RUNTIME_DIR=$dir/run
export XDG_RUNTIME_DIR
export HULL_CORE_IDLE=5
chmod 700 "$XDG_RUNTIME_DIR"
cases=0
failures=0
air=wpan-$$

fail() {
	failures=$((failures + 1))
	printf 'FAIL: %s\n' "$1"
	printf '%s\n' "$2" | sed 's/^/    /'
}

if [ ! -r /dev/kvm ] || [ ! -w /dev/kvm ] || [ ! -w /dev/vhost-vsock ]; then
	printf 'wpan: needs /dev/kvm and /dev/vhost-vsock open to this user\n'
	exit 1
fi
for tool in /usr/sbin/ip /usr/bin/ping; do
	if [ ! -x "$tool" ] && [ ! -x "/bin/$(basename "$tool")" ]; then
		printf 'wpan: skipped: the host has no %s, which the machines run\n' "$tool"
		exit 0
	fi
done

# 6LoWPAN on wpan0, and an address of the air's /64.
lowpan='ip link add link wpan0 name lowpan0 type lowpan && ip link set wpan0 up && ip link set lowpan0 up && ip addr add fd15::'
ping='ping -6 -c 4 -i 0.5 -W 2 -s 300 fd15::1 | grep -E \"transmitted|bytes from\";'

machine() { # NAME X Y CHANNEL ADDRESS SCRIPT
	printf '(machine (source "dir:/") (backend vm) (mutable overlay) (network none) (hostname "%s") (place (x %s) (y %s) (tx 0)) (wpan (air "%s") (channel %s)) (command "/bin/sh" "-c" "%s"))\n' \
		"$1" "$2" "$3" "$air" "$4" "$lowpan$5/64 dev lowpan0 && $6" > "$dir/$1.conf"
}

machine responder 0 0 15 1 "sleep 60"
# Pings where it was put, and again after each move the test makes.
machine pinger 10 0 15 2 "sleep 3; echo first; $ping echo between; sleep 4; echo second; $ping echo after; sleep 4; echo third; $ping echo done"
machine other 0 10 20 3 "sleep 3; $ping echo done"

# A line in a machine's output, waited for SECONDS at most.
wait_for() { # FILE PATTERN SECONDS
	tries=0
	until grep -q "$2" "$1" 2> /dev/null; do
		tries=$((tries + 1))
		[ "$tries" -lt $(($3 * 2)) ] || return 1
		sleep 0.5
	done
}

for m in responder pinger other; do
	(cd / && timeout -k 2 80 "$hull" run -f "$dir/$m.conf" > "$dir/$m.out" 2>&1) &
	eval "pid_$m=\$!"
done
moved=""
wait_for "$dir/pinger.out" '^between' 50 &&
	"$hull" air "$air" place pinger 60 0 tx=0 > "$dir/place.out" 2>&1 && moved=yes
wait_for "$dir/pinger.out" '^after' 30 &&
	"$hull" air "$air" place pinger 300 0 tx=0 >> "$dir/place.out" 2>&1 && moved="$moved far"
wait $pid_responder
wait $pid_pinger
wait $pid_other

pinger=$(grep -v ': emulated: ' "$dir/pinger.out")
first=$(printf '%s\n' "$pinger" | sed -n '/^first/,/^between/p')
second=$(printf '%s\n' "$pinger" | sed -n '/^second/,/^after/p')
third=$(printf '%s\n' "$pinger" | sed -n '/^third/,/^done/p')
other=$(grep -v ': emulated: ' "$dir/other.out")
cases=$((cases + 1))
[ "$moved" = "yes far" ] ||
	fail "the pinger was not moved twice" "moved: $moved $(cat "$dir/place.out" 2> /dev/null)
$pinger"
cases=$((cases + 1))
printf '%s\n' "$first" | grep -q '^308 bytes from fd15::1' &&
	printf '%s\n' "$first" | grep -q ' 4 received' ||
	fail "10 m apart, pings of 300 bytes over 6LoWPAN were not all answered" "$pinger
$(cat "$dir/responder.out")"
cases=$((cases + 1))
printf '%s\n' "$second" | grep -q '^308 bytes from fd15::1' ||
	fail "60 m apart, at -93 dBm, above 802.15.4's -100, no ping was answered" "$pinger"
cases=$((cases + 1))
printf '%s\n' "$third" | grep -q ' 0 received' && ! printf '%s\n' "$third" | grep -q 'bytes from' ||
	fail "300 m apart, at -114 dBm, a ping was answered, or none was sent" "$pinger"
cases=$((cases + 1))
printf '%s\n' "$other" | grep -q ' 0 received' && ! printf '%s\n' "$other" | grep -q 'bytes from' ||
	fail "on channel 20, a ping was answered from channel 15, or none was sent" "$other"

case $dir in
*/test/wpan) rm -rf -- "$dir" ;;
esac
printf 'wpan: %u cases, %u failed\n' "$cases" "$failures"
[ "$failures" -eq 0 ]
