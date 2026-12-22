#!/bin/sh
# air_test.sh -- a roam between access points of one network (project.md
# section 8, Airs): two vms each an access point, hostapd, the same SSID and
# passphrase on channels 1 and 6, and a third the station, wpa_supplicant
# with background scans, all three on one air of the core's. The signals are
# set by `hull air`, each machine's view of the others: the station joins
# the access point it hears at -40 over the one at -75; swapped, it roams to
# the other; the first gone out of range, below -90, it never comes back.
# What the station reports, a line a second, is checked here.
#
# Not part of `make check`, which needs no KVM: `make check-air` runs it.
# It needs hostapd, wpa_supplicant and iw on the host, whose / the machines
# run on, read-only beneath an overlay. Every run is under `timeout`; the
# machines' own scripts end by their loops' counts, hostapd by its timeout.
# Its core is its own, its runtime directory under $BUILD_DIR, removed at
# the end with what the machines printed.

set -u

hull=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
dir=${BUILD_DIR:?}/test/air
case $dir in
*/test/air) rm -rf -- "$dir" ;;
esac
mkdir -p "$dir/run"
dir=$(cd "$dir" && pwd)
XDG_RUNTIME_DIR=$dir/run
export XDG_RUNTIME_DIR
export HULL_CORE_IDLE=5
chmod 700 "$XDG_RUNTIME_DIR"
cases=0
failures=0
air=roam-$$

fail() {
	failures=$((failures + 1))
	printf 'FAIL: %s\n' "$1"
	printf '%s\n' "$2" | sed 's/^/    /'
}

if [ ! -r /dev/kvm ] || [ ! -w /dev/kvm ] || [ ! -w /dev/vhost-vsock ]; then
	printf 'air: needs /dev/kvm and /dev/vhost-vsock open to this user\n'
	exit 1
fi
for tool in /usr/sbin/hostapd /usr/sbin/wpa_supplicant /usr/sbin/iw; do
	if [ ! -x "$tool" ]; then
		printf 'air: skipped: the host has no %s, which the machines run\n' "$tool"
		exit 0
	fi
done

ap() { # NAME CHANNEL ADDRESS
	printf '(machine (source "dir:/") (backend vm) (mutable overlay) (network none) (hostname "%s") (wifi (air "%s") (radios 1)) (command "/bin/sh" "-c" "printf %s > /tmp/h.conf; echo bssid=$(cat /sys/class/net/wlan0/address); ip addr add %s/24 dev wlan0; timeout 95 hostapd /tmp/h.conf > /dev/null"))\n' \
		"$1" "$air" "'interface=wlan0\\\\ndriver=nl80211\\\\nssid=house\\\\nhw_mode=g\\\\nchannel=$2\\\\nwpa=2\\\\nwpa_passphrase=password123\\\\nwpa_key_mgmt=WPA-PSK\\\\nrsn_pairwise=CCMP\\\\n'" \
		"$3" > "$dir/$1.conf"
}
ap ap1 1 192.168.77.1
ap ap2 6 192.168.77.3
# Scans every 3 s while the link is below -60, every 10 s above it.
printf '(machine (source "dir:/") (backend vm) (mutable overlay) (network none) (hostname "sta") (wifi (air "%s") (radios 1)) (command "/bin/sh" "-c" "printf %s > /tmp/w.conf; wpa_supplicant -B -i wlan0 -c /tmp/w.conf > /dev/null; ip addr add 192.168.77.2/24 dev wlan0; for i in $(seq 1 75); do sleep 1; echo t=$i $(iw dev wlan0 link | sed -n %s); [ $i != 15 ] || ping -c 3 -W 2 -s 1400 192.168.77.1 > /dev/null 2>&1 && [ $i = 15 ] && echo pinged; done"))\n' \
	"$air" "'network={\\\\n ssid=\\\"house\\\"\\\\n psk=\\\"password123\\\"\\\\n bgscan=\\\"simple:3:-60:10\\\"\\\\n}\\\\n'" \
	"'s/^Connected to \\\\([0-9a-f:]*\\\\).*/bssid=\\\\1/p; s/.*signal: \\\\(-[0-9]*\\\\) dBm/signal=\\\\1/p'" \
	> "$dir/sta.conf"

# `hull air` until the machine is on the air, ten seconds at most.
tell() { # RX SIGNALS...
	tries=0
	until "$hull" air "$air" signal "$@" > "$dir/tell.out" 2>&1; do
		tries=$((tries + 1))
		[ "$tries" -lt 20 ] || { cat "$dir/tell.out"; return 1; }
		sleep 0.5
	done
}

(cd / && timeout -k 2 110 "$hull" run -f "$dir/ap1.conf" > "$dir/ap1.out" 2>&1) &
ap1=$!
(cd / && timeout -k 2 110 "$hull" run -f "$dir/ap2.conf" > "$dir/ap2.out" 2>&1) &
ap2=$!
sleep 3
(cd / && timeout -k 2 110 "$hull" run -f "$dir/sta.conf" > "$dir/sta.out" 2>&1) &
sta=$!
told=""
# Near the first, far from the second; each hears the station as it is heard.
tell sta ap1=-40 ap2=-75 && tell ap1 sta=-40 && tell ap2 sta=-75 && told="near"
sleep 25
# Swapped: the second near, the first far but still in range.
tell sta ap1=-75 ap2=-40 && tell ap1 sta=-75 && tell ap2 sta=-40 && told="$told swapped"
sleep 25
# The first out of range: neither hears the other.
tell sta ap1=-95 ap2=-40 && tell ap1 sta=-95 && told="$told gone"
wait $sta
wait $ap1
wait $ap2

out=$(cat "$dir/sta.out")
bssid1=$(sed -n 's/^bssid=//p' "$dir/ap1.out" | head -1)
bssid2=$(sed -n 's/^bssid=//p' "$dir/ap2.out" | head -1)
# The times each step was taken in the station's own count: the first line
# after the swap and after the first went, by when the signals changed.
near=$(printf '%s\n' "$out" | grep -E '^t=([1-9]|1[0-9]|2[0-4]) ')
swapped=$(printf '%s\n' "$out" | grep -E '^t=(4[0-9]) ')
gone=$(printf '%s\n' "$out" | grep -E '^t=(5[5-9]|6[0-9]|7[0-5]) ')

cases=$((cases + 1))
[ "$told" = "near swapped gone" ] && [ -n "$bssid1" ] && [ -n "$bssid2" ] && [ "$bssid1" != "$bssid2" ] ||
	fail "the machines were not all on the air, or the access points named no BSSID" "told: $told
ap1: $(cat "$dir/ap1.out")
ap2: $(cat "$dir/ap2.out")
$out"
cases=$((cases + 1))
printf '%s\n' "$near" | grep -q "^t=[0-9]* bssid=$bssid1 signal=-40\$" ||
	fail "the station did not join the access point it heard at -40" "$out"
# Whole frames, a ping of 1400 bytes each way: the air carries more than
# Ethernet's 1500 would, an 802.11 frame and its 26 bytes before it.
cases=$((cases + 1))
printf '%s\n' "$out" | grep -qx 'pinged' ||
	fail "the station's pings of 1400 bytes were not answered over the air" "$out"
cases=$((cases + 1))
printf '%s\n' "$swapped" | grep -q "^t=[0-9]* bssid=$bssid2 signal=-40\$" ||
	fail "swapped, the station did not roam to the access point now near" "$out"
cases=$((cases + 1))
printf '%s\n' "$gone" | grep -q "bssid=$bssid2" && ! printf '%s\n' "$gone" | grep -q "bssid=$bssid1" ||
	fail "with the first out of range the station was on it, or on neither" "$out"

case $dir in
*/test/air) rm -rf -- "$dir" ;;
esac
printf 'air: %u cases, %u failed\n' "$cases" "$failures"
[ "$failures" -eq 0 ]
