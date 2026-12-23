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

# Walked between them (section 8.2, places): no table set by hand, only
# places -- the access points 60 m apart, the station 5 m from the first --
# and then the station walking to 5 m from the second over 15 s. By the
# path loss, 40 dB at a metre and an exponent of 3, it hears the near one
# at -41 and the far one at -72, so it joins the first and roams to the
# second as it walks, as a person carrying it would see.
air=walk-$$
ap ap4 1 192.168.77.1
ap ap5 6 192.168.77.3
sed 's/(hostname "sta")/(hostname "sta2")/; s/(air "[^"]*")/(air "'"$air"'")/' "$dir/sta.conf" > "$dir/sta2.conf"
place() { # MACHINE X Y
	tries=0
	until "$hull" air "$air" place "$@" > "$dir/place.out" 2>&1; do
		tries=$((tries + 1))
		[ "$tries" -lt 20 ] || { cat "$dir/place.out"; return 1; }
		sleep 0.5
	done
}
(cd / && timeout -k 2 110 "$hull" run -f "$dir/ap4.conf" > "$dir/ap4.out" 2>&1) &
ap4=$!
(cd / && timeout -k 2 110 "$hull" run -f "$dir/ap5.conf" > "$dir/ap5.out" 2>&1) &
ap5=$!
sleep 3
(cd / && timeout -k 2 110 "$hull" run -f "$dir/sta2.conf" > "$dir/sta2.out" 2>&1) &
sta2=$!
placed=""
place ap4 0 0 && place ap5 60 0 && place sta2 5 0 && placed=yes
"$hull" air "$air" record "$dir/walk.rec" > "$dir/record.out" 2>&1 && placed="$placed recorded"
sleep 25
"$hull" air "$air" move sta2 55 0 15 > "$dir/move.out" 2>&1 && placed="$placed moved"
sleep 17
"$hull" air "$air" record stop >> "$dir/record.out" 2>&1 && placed="$placed stopped"
"$hull" air "$air" record stop > "$dir/stop2.out" 2>&1 || placed="$placed once"
wait $sta2
wait $ap4
wait $ap5
walk=$(cat "$dir/sta2.out")
bssid4=$(sed -n 's/^bssid=//p' "$dir/ap4.out" | head -1)
bssid5=$(sed -n 's/^bssid=//p' "$dir/ap5.out" | head -1)
cases=$((cases + 1))
[ "$placed" = "yes recorded moved stopped once" ] && [ -n "$bssid4" ] && [ -n "$bssid5" ] &&
	printf '%s\n' "$walk" | grep -E '^t=(1[0-9]|2[0-4]) ' | grep -q "bssid=$bssid4 signal=-41\$" ||
	fail "placed 5 m from the first access point, the station did not join it at -41" "placed: $placed $(cat "$dir/move.out")
$walk"
cases=$((cases + 1))
printf '%s\n' "$walk" | grep -E '^t=(5[5-9]|6[0-9]|7[0-5]) ' | grep -q "bssid=$bssid5" &&
	! printf '%s\n' "$walk" | grep -E '^t=(6[5-9]|7[0-5]) ' | grep -q "bssid=$bssid4" ||
	fail "walked to 5 m from the second access point, the station did not roam to it" "$walk"
# And the record of it (hull air NAME record FILE): each table as the
# station heard it, where it stood, with its time -- 5 m from the first at
# -41 and -72, then steps between, then 5 m from the second at -72 and -41,
# the times rising -- so a test can say where a roam happened.
cases=$((cases + 1))
rec=$(cat "$dir/walk.rec" 2> /dev/null)
between=$(printf '%s\n' "$rec" | awk '$2 == "sta2" && $3 > 6 && $3 < 54' | wc -l)
printf '%s\n' "$rec" | head -1 | grep -q '^# hull air .*: MS RX X Y TX=DBM' &&
	printf '%s\n' "$rec" | grep -Eq '^[0-9]+ sta2 5\.0 0\.0 (ap4=-41 ap5=-72|ap5=-72 ap4=-41)$' &&
	printf '%s\n' "$rec" | grep -Eq '^[0-9]+ sta2 55\.0 0\.0 (ap4=-72 ap5=-41|ap5=-41 ap4=-72)$' &&
	[ "$between" -ge 20 ] &&
	printf '%s\n' "$rec" | awk 'NR > 1 && $1 < last { bad = 1 } NR > 1 { last = $1 } END { exit bad }' ||
	fail "the air's record did not show the walk, each step with its time and place" \
		"$between steps between; $(cat "$dir/record.out" "$dir/stop2.out")
$rec"

# WPA3-Personal on an air: an access point of SAE alone, management frames
# protected (ieee80211w=2), and two stations at the air's default signal,
# one with its password, which completes SAE and pings across, and one
# with another, which never gets on.
air3=sae-$$
printf '(machine (source "dir:/") (backend vm) (mutable overlay) (network none) (hostname "ap3") (wifi (air "%s") (radios 1)) (command "/bin/sh" "-c" "printf %s > /tmp/h.conf; ip addr add 192.168.78.1/24 dev wlan0; timeout 50 hostapd /tmp/h.conf > /dev/null"))\n' \
	"$air3" "'interface=wlan0\\\\ndriver=nl80211\\\\nssid=house3\\\\nhw_mode=g\\\\nchannel=1\\\\nwpa=2\\\\nwpa_key_mgmt=SAE\\\\nsae_password=password123\\\\nrsn_pairwise=CCMP\\\\nieee80211w=2\\\\n'" \
	> "$dir/ap3.conf"
sta3() { # NAME PASSWORD ADDRESS
	printf '(machine (source "dir:/") (backend vm) (mutable overlay) (network none) (hostname "%s") (wifi (air "%s") (radios 1)) (command "/bin/sh" "-c" "printf %s > /tmp/w.conf; wpa_supplicant -B -i wlan0 -c /tmp/w.conf > /dev/null; ip addr add %s/24 dev wlan0; sleep 14; wpa_cli -i wlan0 status | grep -E %s; ping -c 3 -W 2 192.168.78.1 > /dev/null 2>&1 && echo pinged"))\n' \
		"$1" "$air3" "'ctrl_interface=/run/wpa_supplicant\\\\nnetwork={\\\\n ssid=\\\"house3\\\"\\\\n key_mgmt=SAE\\\\n sae_password=\\\"$2\\\"\\\\n ieee80211w=2\\\\n}\\\\n'" \
		"$3" "'^(wpa_state|key_mgmt|pmf)='" > "$dir/$1.conf"
}
sta3 good3 password123 192.168.78.2
sta3 bad3 password456 192.168.78.3
(cd / && timeout -k 2 70 "$hull" run -f "$dir/ap3.conf" > "$dir/ap3.out" 2>&1) &
ap3=$!
sleep 4
(cd / && timeout -k 2 60 "$hull" run -f "$dir/good3.conf" > "$dir/good3.out" 2>&1) &
good3=$!
(cd / && timeout -k 2 60 "$hull" run -f "$dir/bad3.conf" > "$dir/bad3.out" 2>&1) &
bad3=$!
wait $good3
wait $bad3
wait $ap3
good=$(grep -v ': emulated: ' "$dir/good3.out")
bad=$(grep -v ': emulated: ' "$dir/bad3.out")
cases=$((cases + 1))
printf '%s\n' "$good" | grep -qx 'wpa_state=COMPLETED' && printf '%s\n' "$good" | grep -qx 'key_mgmt=SAE' &&
	printf '%s\n' "$good" | grep -qx 'pmf=2' && printf '%s\n' "$good" | grep -qx 'pinged' ||
	fail "a station with the password did not join WPA3-SAE, frames protected, and ping across" "$good"
cases=$((cases + 1))
! printf '%s\n' "$bad" | grep -qx 'wpa_state=COMPLETED' && ! printf '%s\n' "$bad" | grep -qx 'pinged' &&
	printf '%s\n' "$bad" | grep -q '^wpa_state=' ||
	fail "a station with another password got onto the WPA3 network, or said nothing" "$bad"

case $dir in
*/test/air) rm -rf -- "$dir" ;;
esac
printf 'air: %u cases, %u failed\n' "$cases" "$failures"
[ "$failures" -eq 0 ]
