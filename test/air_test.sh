#!/bin/sh
# air_test.sh -- a roam between access points of one network (project.md
# section 8, Airs): two vms each an access point, hostapd, the same SSID and
# passphrase on channels 1 and 6, and a third the station, wpa_supplicant
# with background scans, all three on one air of the core's. The signals are
# set by `hull air`, each machine's view of the others: the station joins
# the access point it hears at -40 over the one at -75; swapped, it roams to
# the other; the first gone out of range, below -90, it never comes back.
# What the station reports, a line a second, is checked here.
# Then air time: three stations of one access point sharing its channel,
# and a fourth on another channel that does not (`hull air NAME channels`).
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

ap() { # NAME CHANNEL ADDRESS [FORMS]
	printf '(machine (source "dir:/") (backend vm) (mutable overlay) (network none) (hostname "%s") (wifi (air "%s") (radios 1))%s (command "/bin/sh" "-c" "printf %s > /tmp/h.conf; echo bssid=$(cat /sys/class/net/wlan0/address); ip addr add %s/24 dev wlan0; timeout 95 hostapd /tmp/h.conf > /dev/null"))\n' \
		"$1" "$air" "${4:-}" "'interface=wlan0\\\\ndriver=nl80211\\\\nssid=house\\\\nhw_mode=g\\\\nchannel=$2\\\\nwpa=2\\\\nwpa_passphrase=password123\\\\nwpa_key_mgmt=WPA-PSK\\\\nrsn_pairwise=CCMP\\\\n'" \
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
# places, and all of them in the spec -- the access points 60 m apart, the
# station 5 m from the first, its walk from when it runs: 25 s still, then
# to 5 m from the second over 15 s. By the path loss, 40 dB at a metre and
# an exponent of 3, it hears the near one at -41 and the far one at -72,
# so it joins the first and roams to the second as it walks, as a person
# carrying it would see. Then a wall of 20 dB, placed by `hull air NAME
# wall` before the station ran, x = 57.5 from y = 1 to 10, beside the
# second: the station steps 4 m north, behind it (the path to the second
# crosses x = 57.5 at y = 2), hears it at -64 for 10 s, and steps back out
# to -41.
air=walk-$$
ap ap4 1 192.168.77.1 ' (place (x 0) (y 0))'
ap ap5 6 192.168.77.3 ' (place (x 60) (y 0))'
sed 's/(hostname "sta")/(hostname "sta2")/; s/(air "[^"]*")/(air "'"$air"'")/; s/(radios 1))/(radios 1)) (place (x 5) (y 0) (walk (to (x 5) (y 0) (seconds 25)) (to (x 55) (y 0) (seconds 15)) (to (x 55) (y 0) (seconds 8)) (to (x 55) (y 4) (seconds 2)) (to (x 55) (y 4) (seconds 10)) (to (x 55) (y 0) (seconds 2))))/' \
	"$dir/sta.conf" > "$dir/sta2.conf"
(cd / && timeout -k 2 110 "$hull" run -f "$dir/ap4.conf" > "$dir/ap4.out" 2>&1) &
ap4=$!
(cd / && timeout -k 2 110 "$hull" run -f "$dir/ap5.conf" > "$dir/ap5.out" 2>&1) &
ap5=$!
sleep 3
placed=""
# The record and the wall before the station is made, so that both see it
# from its start; ten seconds for the core to be up.
tries=0
until "$hull" air "$air" record "$dir/walk.rec" > "$dir/record.out" 2>&1; do
	tries=$((tries + 1))
	[ "$tries" -lt 20 ] || break
	sleep 0.5
done
[ "$tries" -lt 20 ] && placed="recorded"
"$hull" air "$air" wall 57.5 1 57.5 10 20 > "$dir/wall.out" 2>&1 && placed="$placed walled"
(cd / && timeout -k 2 130 "$hull" run -f "$dir/sta2.conf" > "$dir/sta2.out" 2>&1) &
sta2=$!
# Behind the wall, asked where it is and marked in the record: 120 s for
# it to boot and walk there.
tries=0
while [ "$tries" -lt 240 ]; do
	"$hull" air "$air" where sta2 > "$dir/where.out" 2>&1
	grep -q '^place sta2 55\.0 4\.0 ' "$dir/where.out" && break
	tries=$((tries + 1))
	sleep 0.5
done
[ "$tries" -lt 240 ] && "$hull" air "$air" mark sta2 behind the wall > "$dir/mark.out" 2>&1 && placed="$placed behind"
wait $sta2
"$hull" air "$air" record stop >> "$dir/record.out" 2>&1 && placed="$placed stopped"
"$hull" air "$air" record stop > "$dir/stop2.out" 2>&1 || placed="$placed once"
wait $ap4
wait $ap5
walk=$(cat "$dir/sta2.out")
bssid4=$(sed -n 's/^bssid=//p' "$dir/ap4.out" | head -1)
bssid5=$(sed -n 's/^bssid=//p' "$dir/ap5.out" | head -1)
cases=$((cases + 1))
[ "$placed" = "recorded walled behind stopped once" ] && [ -n "$bssid4" ] && [ -n "$bssid5" ] &&
	printf '%s\n' "$walk" | grep -E '^t=(1[0-9]|2[0-4]) ' | grep -q "bssid=$bssid4 signal=-41\$" ||
	fail "placed 5 m from the first access point, the station did not join it at -41" "placed: $placed
$(cat "$dir/record.out" "$dir/wall.out" "$dir/where.out" "$dir/mark.out" 2> /dev/null)
$walk"
cases=$((cases + 1))
printf '%s\n' "$walk" | grep -E '^t=(5[5-9]|6[0-9]|7[0-5]) ' | grep -q "bssid=$bssid5" &&
	! printf '%s\n' "$walk" | grep -E '^t=(6[5-9]|7[0-5]) ' | grep -q "bssid=$bssid4" ||
	fail "walked to 5 m from the second access point, the station did not roam to it" "$walk"
# Behind the wall it heard the second at -64, and stepping out at -41 again.
cases=$((cases + 1))
printf '%s\n' "$walk" | grep -E '^t=(49|5[0-9]|6[0-2]) ' | grep -q "bssid=$bssid5 signal=-64\$" &&
	printf '%s\n' "$walk" | grep -E '^t=(6[4-9]|7[0-5]) ' | grep -q "bssid=$bssid5 signal=-41\$" ||
	fail "behind a 20 dB wall the station did not hear the access point at -64, then -41 out of it" "$walk"
# And the record of it (hull air NAME record FILE): each table as the
# station heard it, where it stood, with its time -- 5 m from the first at
# -41 and -72, then steps between, then 5 m from the second at -72 and -41,
# the times rising -- so a test can say where a roam happened. Lines of
# other kinds begin with a word, so the tables are the lines beginning
# with a digit, as before. A table is told where it changes, so the last step
# that changed one may be just short of the end.
cases=$((cases + 1))
rec=$(cat "$dir/walk.rec" 2> /dev/null)
between=$(printf '%s\n' "$rec" | awk '$2 == "sta2" && $3 > 6 && $3 < 54' | wc -l)
printf '%s\n' "$rec" | head -1 | grep -q '^# hull air .*: MS RX X Y TX=DBM' &&
	printf '%s\n' "$rec" | grep -Eq '^[0-9]+ sta2 5\.0 0\.0 (ap4=-41 ap5=-72|ap5=-72 ap4=-41)$' &&
	printf '%s\n' "$rec" | grep -Eq '^[0-9]+ sta2 (54\.[5-9]|55\.0) 0\.0 (ap4=-72 ap5=-41|ap5=-41 ap4=-72)$' &&
	[ "$between" -ge 20 ] &&
	printf '%s\n' "$rec" | awk '/^[0-9]/ { if ($1 < last) bad = 1; last = $1 } END { exit bad }' ||
	fail "the air's record did not show the walk, each step with its time and place" \
		"$between steps between; $(cat "$dir/record.out" "$dir/stop2.out")
$rec"
# Its new kinds: each step's wall-clock time, the wall, the station's table
# and link once behind it -- 2 m north and more, 5.5 to 6.4 m off, 62 to 64
# dB of path loss and 20 of wall -- and out of it, the test's mark; every
# link's parts adding up to its dBm; and every line either a comment, a
# table or one of them. A table is written as it changes, so the station's
# last steps north may not be: at 3.8 m it hears what it hears at 4.
cases=$((cases + 1))
utc='[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}\.[0-9]{3}Z'
printf '%s\n' "$rec" | grep -Eq "^step [0-9]+ $utc( late=[0-9]+)?\$" &&
	printf '%s\n' "$rec" | grep -Eq '^wall [0-9]+ 57\.50 1\.00 57\.50 10\.00 20\.0$' &&
	printf '%s\n' "$rec" | grep -Eq '^[0-9]+ sta2 55\.0 [2-4]\.[0-9] (ap4=-72 ap5=-6[2-4]|ap5=-6[2-4] ap4=-72)$' &&
	printf '%s\n' "$rec" | grep -Eq '^link [0-9]+ sta2 ap5 d=(5\.[5-9]|6\.[0-4]) tx=20 loss=6[2-4]\.[0-9] shadow=\+0\.0 walls=20\.0 fading=\+0\.0 dbm=-6[2-4]\.[0-9]$' &&
	printf '%s\n' "$rec" | grep -Eq '^link [0-9]+ sta2 ap5 d=5\.[0-9] tx=20 loss=6[01]\.[0-9] shadow=\+0\.0 walls=0\.0 fading=\+0\.0 dbm=-4[01]\.[0-9]$' &&
	printf '%s\n' "$rec" | grep -Eq "^mark [0-9]+ $utc sta2 behind the wall\$" &&
	printf '%s\n' "$rec" | awk '$1 == "link" { n++; for (i = 5; i <= 11; i++) { split($i, kv, "="); v[kv[1]] = kv[2] }
		d = v["tx"] - v["loss"] + v["shadow"] - v["walls"] + v["fading"] - v["dbm"]; if (d > 0.2 || d < -0.2) bad = 1 }
		END { exit bad || n == 0 }' &&
	! printf '%s\n' "$rec" | grep -Ev '^(# |[0-9]+ |step |link |wall |walls |mark )' | grep -q . ||
	fail "the air's record had no step times, wall, link behind it or mark, or a line of no kind" "$rec"
cases=$((cases + 1))
grep -Eq '^place sta2 55\.0 4\.0 tx=20( |$)' "$dir/where.out" &&
	grep -Eq '^link sta2 ap5 d=6\.4 tx=20 loss=64\.2 shadow=\+0\.0 walls=20\.0 fading=\+0\.0 dbm=-64\.2$' "$dir/where.out" &&
	grep -Eq '^link ap5 sta2 d=6\.4 tx=20 loss=64\.2 shadow=\+0\.0 walls=20\.0 fading=\+0\.0 dbm=-64\.2$' "$dir/where.out" ||
	fail "hull air NAME where did not say the station stood behind the wall, both ways" "$(cat "$dir/where.out")"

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

# Air time (section 8.2): each frame holds its channel for its air time,
# by the rate it went at, after what the channel carries already, so the
# stations of one access point share what it carries. Rates held to 6
# Mbit/s by the access points' rate sets, so the air and not the machines
# is what limits: one station's TCP alone, then two and three at once,
# each getting about a half and a third; and an access point on another
# channel, whose station sends beside the first at its whole rate. What
# each channel carried is `hull air NAME channels`.
air=share-$$
ap_share() { # NAME CHANNEL ADDRESS SSID
	printf '(machine (source "dir:/") (backend vm) (mutable overlay) (network none) (hostname "%s") (wifi (air "%s") (radios 1)) (command "/bin/sh" "-c" "printf %s > /tmp/h.conf; ip addr add %s/24 dev wlan0; timeout 150 hostapd -B /tmp/h.conf > /dev/null; for p in 5201 5202 5203; do iperf3 -s -D -p $p; done; sleep 150"))\n' \
		"$1" "$air" "'interface=wlan0\\\\ndriver=nl80211\\\\nssid=$4\\\\nhw_mode=g\\\\nchannel=$2\\\\nsupported_rates=60\\\\nbasic_rates=60\\\\nwpa=2\\\\nwpa_passphrase=password123\\\\nwpa_key_mgmt=WPA-PSK\\\\nrsn_pairwise=CCMP\\\\n'" \
		"$3" > "$dir/$1.conf"
}
sta_share() { # NAME ADDRESS SSID
	printf '(machine (source "dir:/") (backend vm) (mutable overlay) (network none) (hostname "%s") (wifi (air "%s") (radios 1)) (command "/bin/sh" "-c" "printf %s > /tmp/w.conf; wpa_supplicant -B -i wlan0 -c /tmp/w.conf > /dev/null; ip addr add %s/24 dev wlan0; sleep 150"))\n' \
		"$1" "$air" "'network={\\\\n ssid=\\\"$3\\\"\\\\n psk=\\\"password123\\\"\\\\n}\\\\n'" "$2" > "$dir/$1.conf"
}
ap_share ap6 1 192.168.79.1 share1
ap_share ap7 11 192.168.80.1 share2
sta_share s1 192.168.79.2 share1
sta_share s2 192.168.79.3 share1
sta_share s3 192.168.79.4 share1
sta_share s4 192.168.80.2 share2
pids=""
for m in ap6 ap7; do
	(cd / && timeout -k 2 170 "$hull" run -f "$dir/$m.conf" > "$dir/$m.out" 2>&1) &
	pids="$pids $!"
done
sleep 3
for m in s1 s2 s3 s4; do
	(cd / && timeout -k 2 170 "$hull" run -f "$dir/$m.conf" > "$dir/$m.out" 2>&1) &
	pids="$pids $!"
done
# Each station on its access point, 60 s at most.
joined=""
for m in s1 s2 s3 s4; do
	tries=0
	until timeout 10 "$hull" exec "$m" -- iw dev wlan0 link 2> /dev/null | grep -q '^Connected'; do
		tries=$((tries + 1))
		[ "$tries" -lt 60 ] || break
		sleep 1
	done
	[ "$tries" -lt 60 ] && joined="$joined $m"
done
# TCP from a station to its access point for 6 s: what the receiver had,
# in kbit/s, into the file named.
send() { # STATION ADDRESS PORT FILE
	timeout 30 "$hull" exec "$1" -- iperf3 -c "$2" -p "$3" -t 6 -f k > "$4.raw" 2>&1
	awk '/receiver/ { print int($(NF - 2)) }' "$4.raw" > "$4"
}
kbit() { v=$(cat "$dir/$1" 2> /dev/null); printf '%s\n' "${v:-0}"; }
busy() { # the busy_us of 2412 MHz
	timeout 10 "$hull" air "$air" channels 2> /dev/null | awk '$1 == 2412 { sub(/busy_us=/, "", $3); print $3 }'
}
sleep 2
# Meanwhile the fourth pings its own access point on its quiet channel: what
# another carries costs it nothing, or a machine's agent is behind by it.
timeout 30 "$hull" exec s4 -- ping -c 20 -i 0.3 -W 5 192.168.80.1 > "$dir/quiet.out" 2>&1 & p4=$!
send s1 192.168.79.1 5201 "$dir/alone"
wait $p4
quiet=$(sed -n 's|^rtt [^=]*= [0-9.]*/\([0-9]*\)[0-9.]*/.*|\1|p' "$dir/quiet.out")
# How often its rate control was told a frame had to be sent again.
again=$(timeout 10 "$hull" exec s1 -- iw dev wlan0 station dump 2>&1 |
	awk '/tx packets:/ { packets = $3 } /tx retries:/ { retries = $3 } END { print packets + 0, retries + 0 }')
send s4 192.168.80.1 5201 "$dir/alone4"
send s1 192.168.79.1 5201 "$dir/two1" & p1=$!
send s2 192.168.79.1 5202 "$dir/two2" & p2=$!
wait $p1 $p2
before=$(busy)
began=$(date +%s%N)
send s1 192.168.79.1 5201 "$dir/three1" & p1=$!
send s2 192.168.79.1 5202 "$dir/three2" & p2=$!
send s3 192.168.79.1 5203 "$dir/three3" & p3=$!
wait $p1 $p2 $p3
after=$(busy)
ended=$(date +%s%N)
send s1 192.168.79.1 5201 "$dir/apart1" & p1=$!
send s4 192.168.80.1 5201 "$dir/apart4" & p4=$!
wait $p1 $p4
channels=$(timeout 10 "$hull" air "$air" channels 2>&1)
# What the switch dropped, a socket full or a channel too full, by port.
ports=$(timeout 10 "$hull" segment "air-$air" 2>&1 | awk '{ printf "%s %s", $1, $2; for (i = 3; i <= NF; i++) if ($i ~ /^(frames|full|overflow)=/) printf " %s", $i; print "" }')
for m in s1 s2 s3 s4 ap6 ap7; do
	timeout 20 "$hull" stop "$m" > /dev/null 2>&1
done
for p in $pids; do
	wait "$p"
done
alone=$(kbit alone)
alone4=$(kbit alone4)
two1=$(kbit two1)
two2=$(kbit two2)
three1=$(kbit three1)
three2=$(kbit three2)
three3=$(kbit three3)
apart1=$(kbit apart1)
apart4=$(kbit apart4)
# The channel's busy share while three sent, per cent of the wall clock.
share=$(( (${after:-0} - ${before:-0}) * 100 / ((ended - began) / 1000 + 1) ))
measured="joined:$joined; kbit/s: alone $alone $alone4; two $two1 $two2; three $three1 $three2 $three3; apart $apart1 $apart4; 2412 MHz busy $share% while three sent
$channels
$ports
$(for v in alone alone4 two1 two2 three1 three2 three3 apart1 apart4; do
	[ -s "$dir/$v" ] || { printf '%s said:\n' "$v"; tail -4 "$dir/$v.raw"; }
done 2>&1)
$(grep -h 'air: ' "$dir"/ap6.out "$dir"/ap7.out "$dir"/s[1-4].out 2> /dev/null)"
printf 'air: time: %s\n' "$measured" | head -1
cases=$((cases + 1))
[ "$joined" = " s1 s2 s3 s4" ] && [ "$alone" -gt 1500 ] && [ "$alone" -lt 6000 ] &&
	[ "$alone4" -gt 1500 ] && [ "$alone4" -lt 6000 ] ||
	fail "a station alone at 6 Mbit/s did not send between 1.5 and 6 Mbit/s" "$measured
$(cat "$dir/alone.raw" 2> /dev/null)"
cases=$((cases + 1))
[ "${again% *}" -gt 100 ] && [ "${again#* }" -le $((${again% *} / 10)) ] ||
	fail "a station alone was told its frames, each acknowledged, had to be sent again" "packets and retries: $again"
cases=$((cases + 1))
[ "${quiet:-9999}" -lt 250 ] ||
	fail "a station's pings waited on another channel's traffic" "$(tail -4 "$dir/quiet.out")"
cases=$((cases + 1))
for v in $two1 $two2; do
	[ $((v * 10)) -ge $((alone * 3)) ] && [ $((v * 10)) -le $((alone * 7)) ] || v=bad
	[ "$v" != bad ] || break
done
[ "$v" != bad ] || fail "two stations at once did not get about a half each" "$measured"
cases=$((cases + 1))
sum=$((three1 + three2 + three3))
[ $((sum * 10)) -ge $((alone * 6)) ] && [ $((sum * 10)) -le $((alone * 13)) ] &&
	[ $((three1 * 2)) -lt "$alone" ] && [ $((three2 * 2)) -lt "$alone" ] && [ $((three3 * 2)) -lt "$alone" ] ||
	fail "three stations at once did not share what one gets alone" "$measured"
cases=$((cases + 1))
[ $((apart1 * 10)) -ge $((alone * 7)) ] && [ $((apart4 * 10)) -ge $((alone4 * 7)) ] ||
	fail "stations of access points on channels 1 and 11 shared air time" "$measured"
cases=$((cases + 1))
[ "$share" -ge 70 ] && printf '%s\n' "$channels" | grep -q '^2412 frames=' &&
	printf '%s\n' "$channels" | grep -q '^2462 frames=' ||
	fail "the air's channels did not show 2412 MHz busy while three sent, and 2462 MHz" "$measured"
cases=$((cases + 1))
grep -h 'lost before this machine' "$dir"/*.out > "$dir/lost" 2> /dev/null &&
	fail "a machine's agent lost frames of the air unread" "$(cat "$dir/lost")"

case $dir in
*/test/air) rm -rf -- "$dir" ;;
esac
printf 'air: %u cases, %u failed\n' "$cases" "$failures"
[ "$failures" -eq 0 ]
