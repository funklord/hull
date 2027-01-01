#!/bin/sh
# air_phone_test.sh -- an emulated phone's Wi-Fi on an air (project.md
# section 8.2): Android's own stack and wpa_supplicant on its kernel's
# hwsim radio, hull the medium, and hostapd in a vm 5 m from it, WPA2 and
# 802.11n:
#
#   the phone's scan finds the access point at -61 dBm; told its password it
#   joins, is given an address, and pings across; the access point hears it
#   at the same -61 and sends to it at a rate of 802.11n's;
#
#   the vm is the way out to the host's network, as a router at home, and
#   the phone's default network; walked 120 m off, the phone goes over to
#   mobile data, and walked back it joins again by itself, its screen off
#   all the while, as in a pocket. Where the host is on no internet Android
#   has no use for such a network by itself: then it is told to join again,
#   and a line says so;
#
#   and walked slowly to a second access point of the same network it goes
#   over to it by itself;
#
#   and with its hotspot switched on it is the access point: a vm joins by
#   the password, is given an address, and reaches the host the phone's
#   mobile data leads to, 10.0.2.2, through it.
#
# Its Bluetooth is on the same air, so that one process carries both.
#
# Run by `make check-air` with hull. It needs KVM, an Android SDK with an
# x86_64 Google APIs image, and hostapd, dnsmasq, iw and python3 on the host,
# whose / the access point's vm has; the hotspot wpa_supplicant and busybox
# too, and is left out without them. Without one of these it says so and
# passes. Every run is under `timeout` and every wait counted. Its core is
# its own, its runtime directory under $BUILD_DIR, removed at the end with
# what the machines printed.

set -u

hull=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
dir=${BUILD_DIR:?}/test/air-phone
case $dir in
*/test/air-phone) rm -rf -- "$dir" ;;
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
air=phone-$$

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
for tool in /usr/sbin/hostapd /usr/sbin/dnsmasq /usr/sbin/iw /usr/bin/python3; do
	[ -x "$tool" ] || image=
done
if [ -z "$image" ] || [ ! -w /dev/kvm ]; then
	printf 'air-phone: skipped: no SDK with an emulator and an x86_64 Google APIs image, no hostapd, dnsmasq, iw or python3, or no /dev/kvm\n'
	exit 0
fi
api=$(basename "$(dirname "$(dirname "$image")")" | sed 's/^android-//')

# In the access point's vm: an address, a way out, hostapd, and DHCP.
cat > "$dir/ap.sh" <<'AP'
cat > /tmp/h.conf <<'CONF'
interface=wlan0
ssid=hull-phone
hw_mode=g
channel=6
ieee80211n=1
wmm_enabled=1
wpa=2
wpa_key_mgmt=WPA-PSK
rsn_pairwise=CCMP
wpa_passphrase=password123
CONF
ip addr add 192.168.79.1/24 dev wlan0
echo 1 > /proc/sys/net/ipv4/ip_forward
nft "add table ip n; add chain ip n p { type nat hook postrouting priority 100 ; }; add rule ip n p oifname eth0 masquerade" ||
	iptables -t nat -A POSTROUTING -o eth0 -j MASQUERADE
# 64 KiB under way in a connection at most (project.md section 8.2, *A way
# out behind an access point*).
nft "add table ip w; add chain ip w f { type filter hook forward priority mangle; }; add rule ip w f tcp flags syn reset tcp option window" ||
	iptables -t mangle -A FORWARD -p tcp --tcp-flags SYN SYN -j TCPOPTSTRIP --strip-options wscale
timeout 1400 hostapd /tmp/h.conf &
timeout 1400 dnsmasq -d -C /dev/null -p 0 -i wlan0 --bind-interfaces -F 192.168.79.100,192.168.79.150,1h \
	-O option:dns-server,10.0.2.3 \
	--dhcp-leasefile=/tmp/leases --user=root &
i=0
while [ ! -e /tmp/end ] && [ "$i" -lt 1400 ]; do
	sleep 1
	i=$((i + 1))
done
AP
# What it sends the phone: 2 MB to whoever connects, once.
cat > "$dir/give.py" <<'GIVE'
import socket
s = socket.create_server(("", 5001))
s.settimeout(60)
print("listening", flush=True)
c = s.accept()[0]
c.settimeout(60)
c.sendall(bytes(2000000))
c.shutdown(socket.SHUT_WR)
c.recv(1)
GIVE
printf '(machine (source "dir:/") (backend vm) (mutable overlay) (network nat) (hostname "ap") (wifi (air "%s") (radios 1)) (place (x 0) (y 0) (tx 0)) (command "/bin/sh" "-c" "echo %s | base64 -d > /tmp/ap.sh; echo %s | base64 -d > /tmp/give.py; exec sh /tmp/ap.sh"))\n' \
	"$air" "$(base64 -w0 "$dir/ap.sh")" "$(base64 -w0 "$dir/give.py")" > "$dir/ap.conf"
printf '(machine (backend mobile) (hostname "p") (source "android:%s/google_apis/x86_64") (memory "3G") (wifi (air "%s") (radios 1)) (bluetooth (air "%s")) (place (x 5) (y 0) (tx 0)) (command "sh" "-c" "echo up; while [ ! -e /data/local/tmp/end ]; do sleep 1; done"))\n' \
	"$api" "$air" "$air" > "$dir/p.conf"
cat > "$dir/st.sh" <<'ST'
printf 'network={\n ssid="hull spot"\n psk="password123"\n}\n' > /tmp/w.conf
printf '#!/bin/sh\n[ "$1" = bound ] && ip addr add $ip/$mask dev wlan0 && ip route add default via $router && echo "router $router"\n' > /tmp/u.sh
chmod 755 /tmp/u.sh
ip link set wlan0 up
/usr/sbin/wpa_supplicant -B -i wlan0 -c /tmp/w.conf -f /tmp/w.log
i=0; until grep -q CTRL-EVENT-CONNECTED /tmp/w.log || [ $i -ge 60 ]; do sleep 1; i=$((i + 1)); done
busybox udhcpc -i wlan0 -s /tmp/u.sh -n -q -t 10
i=0; until ping -c 1 -W 2 10.0.2.2 > /dev/null || [ $i -ge 20 ]; do sleep 1; i=$((i + 1)); done
echo "out $(ping -c 5 -W 5 10.0.2.2 | grep received)"
/usr/sbin/iw dev wlan0 link
tail -n 5 /tmp/w.log
ST
printf '(machine (source "dir:/") (backend vm) (mutable overlay) (network none) (hostname "st") (wifi (air "%s") (radios 1)) (place (x 45) (y 10) (tx 0)) (command "/bin/sh" "-c" "echo %s | base64 -d > /tmp/st.sh; exec sh /tmp/st.sh"))\n' \
	"$air" "$(base64 -w0 "$dir/st.sh")" > "$dir/st.conf"
sed 's/(hostname "ap")/(hostname "ap2")/; s/(place (x 0)/(place (x 45)/' "$dir/ap.conf" > "$dir/ap2.conf"

in_phone() { # SECONDS SHELL
	timeout "$1" "$hull" exec p -- sh -c "$2" 2>&1 | tr -d '\r'
}
wait_for() { # FILE PATTERN SECONDS
	tries=0
	until grep -aq "$2" "$1" 2> /dev/null; do
		tries=$((tries + 1))
		[ "$tries" -lt $(($3 * 2)) ] || return 1
		sleep 0.5
	done
}
radio() {
	cat "$dir"/run/hull/android-*/radio.log 2>&1 | tail -n 20
}
# Told the network and its password, and the address it is then given; its
# pings say which way they go, mobile data being Android's choice where a
# network leads nowhere.
join='cmd wifi connect-network hull-phone wpa2 password123
i=0
until ip -4 addr show wlan0 | grep -q "inet 192.168.79." || [ $i -ge 60 ]; do sleep 1; i=$((i + 1)); done
ip -4 addr show wlan0 | sed -n "s/^ *inet \([0-9.]*\).*/address \1/p"
ping -c 5 -W 5 -I wlan0 192.168.79.1 | grep received
cmd wifi status | grep -E "^Wifi is connected|^WifiInfo"'

for m in ap p; do
	(cd / && timeout -k 2 1500 "$hull" run -f "$dir/$m.conf" > "$dir/$m.out" 2>&1) &
	eval "pid_$m=\$!"
done
up=yes
wait_for "$dir/ap.out" 'AP-ENABLED' 180 || up="$up, but not the access point"
wait_for "$dir/p.out" '^up' 600 || up="$up, but not the phone"
late=$(grep 'has no network' "$dir/run/hull/core.log")
cases=$((cases + 1))
on=$(in_phone 120 'logcat -G 64M; cmd wifi set-wifi-enabled enabled; cmd bluetooth_manager wait-for-state:STATE_ON')
[ "$up" = yes ] && [ -z "$late" ] && printf '%s\n' "$on" | grep -q 'STATE_ON: Success' ||
	fail "the phone's radios and the access point did not start, its command waiting for no network" "up: $up
$late
$on
$(tail -n 10 "$dir/p.out" "$dir/ap.out" 2>&1)
$(radio)"

if [ "$failures" -eq 0 ]; then
	seen=$(in_phone 120 'i=0; until cmd wifi list-scan-results | grep hull-phone || [ $i -ge 10 ]; do cmd wifi start-scan > /dev/null; sleep 5; i=$((i + 1)); done')
	cases=$((cases + 1))
	printf '%s\n' "$seen" | grep -Eq '^ *02(:[0-9a-f]{2}){5} +2437 +-61 .* hull-phone ' ||
		fail "the phone's scan did not find the access point at -61 dBm" "$seen
$(radio)"

	joined=$(in_phone 150 "$join")
	station=$(timeout 30 "$hull" exec ap -- iw dev wlan0 station dump 2>&1)
	cases=$((cases + 1))
	printf '%s\n' "$joined" | grep -q '^address 192.168.79.1' && printf '%s\n' "$joined" | grep -q ' 5 received' &&
		printf '%s\n' "$joined" | grep -q 'RSSI: -61,' && printf '%s\n' "$station" | grep -q 'signal:[[:space:]]*-61 dBm' ||
		fail "the phone did not join, ping across and be heard at -61 dBm both ways" "$joined
$station
$(tail -n 20 "$dir/ap.out")"

	# Mobile data off, so that what is fetched comes over the Wi-Fi: its
	# sender's rate control climbs, which it did not once two stations had
	# agreed on block acks (agent/air.c, asks_block_ack).
	timeout 120 "$hull" exec ap -- python3 /tmp/give.py > "$dir/give.out" 2>&1 &
	giving=$!
	wait_for "$dir/give.out" listening 30
	got=$(in_phone 100 'svc data disable
i=0
until ip route get 192.168.79.1 2> /dev/null | grep -q wlan0 || [ $i -ge 30 ]; do sleep 1; i=$((i + 1)); done
timeout 60 toybox nc 192.168.79.1 5001 < /dev/null | wc -c
svc data enable')
	wait "$giving"
	station=$(timeout 30 "$hull" exec ap -- iw dev wlan0 station dump 2>&1)
	cases=$((cases + 1))
	[ "$got" = 2000000 ] && printf '%s\n' "$station" | grep -q 'tx bitrate:.*MCS' ||
		fail "the phone was not sent 2 MB over its Wi-Fi at a rate of 802.11n's" "got $got
$(cat "$dir/give.out")
$station"

	# Out of the house and back, a line of each network Android has, the
	# default one first, and whether the internet answers.
	networks='dumpsys connectivity | sed -n "s/^Active default network: \([0-9]*\).*/default \1/p; s/.*network{\([0-9]*\)}.*ni{\([A-Z]*\).*/\1 \2/p" | sort -u'
	default_is() { # WIFI|MOBILE SECONDS: whether it came to be that
		tries=0
		until now=$(in_phone 30 "$networks"); n=$(printf '%s\n' "$now" | sed -n 's/^default //p')
		      printf '%s\n' "$now" | grep -qx "${n:-none} $1"; do
			tries=$((tries + 1))
			[ "$tries" -lt $(($2 / 3)) ] || return 1
			sleep 2
		done
	}
	out=$(in_phone 30 'dumpsys connectivity | grep "ni{WIFI"')
	if printf '%s\n' "$out" | grep -q '[&]IS_VALIDATED'; then
		home=yes
		default_is WIFI 30 || home="its default network at home: $now"
		in_phone 30 'input keyevent KEYCODE_SLEEP' > /dev/null
		"$hull" air "$air" move p 120 0 15 > "$dir/place.out" 2>&1
		default_is MOBILE 90 || home="$home
120 m off: $now"
		"$hull" air "$air" move p 5 0 10 >> "$dir/place.out" 2>&1
		default_is WIFI 200 || home="$home
back: $now"
		again=$(in_phone 40 'ping -c 5 -W 5 -I wlan0 192.168.79.1 | grep received')
	else
		printf 'air-phone: no internet by the access point: the phone told to join again\n'
		home=yes
		"$hull" air "$air" place p 120 0 tx=0 > "$dir/place.out" 2>&1
		in_phone 90 'i=0; while cmd wifi status | grep -q "^Wifi is connected" && [ $i -lt 40 ]; do sleep 1; i=$((i + 1)); done; cmd wifi status' |
			grep -q '^Wifi is connected' && home="still joined 120 m off"
		"$hull" air "$air" place p 5 0 tx=0 >> "$dir/place.out" 2>&1
		again=$(in_phone 150 "$join")
	fi
	cases=$((cases + 1))
	[ "$home" = yes ] && printf '%s\n' "$again" | grep -q ' 5 received' ||
		fail "the phone walked off did not lose the access point, or back did not join it again" "$home
$again
$(cat "$dir/place.out")
$(radio)"

	# A second access point of the same network, walked to slowly: Android
	# looks around as the first grows faint, and goes over by itself, which
	# it says in its log, and is not without one on the way.
	(cd / && timeout -k 2 900 "$hull" run -f "$dir/ap2.conf" > "$dir/ap2.out" 2>&1) &
	pid_ap2=$!
	wait_for "$dir/ap2.out" 'AP-ENABLED' 180
	second=$(timeout 30 "$hull" exec ap2 -- cat /sys/class/net/wlan0/address 2>&1)
	in_phone 30 'input keyevent KEYCODE_WAKEUP' > /dev/null
	"$hull" air "$air" move p 45 5 120 > "$dir/place.out" 2>&1
	went=$(in_phone 260 "i=0; until cmd wifi status | grep -F '$second' || [ \$i -ge 48 ]; do sleep 5; i=\$((i + 1)); done; cmd wifi status | grep -E '^Wifi is|^WifiInfo'; logcat -d | grep -F -e CMD_START_ROAM -e CTRL-EVENT-DISCONNECTED")
	cases=$((cases + 1))
	printf '%s\n' "$went" | grep -q "CMD_START_ROAM.*$second" && printf '%s\n' "$went" | grep -q "^WifiInfo.*$second" ||
		fail "the phone walked to a second access point of its network did not go over to it" "second: $second
$went
$(in_phone 60 'logcat -d | grep -F -e NetworkMonitor -e VALIDATED -e "data stall" -e NO_INTERNET' | cut -c1-260 | tail -n 60)
$(in_phone 60 'logcat -d -s WifiConnectivityManager WifiNetworkSelector WifiClientModeImpl' | cut -c1-200 | tail -n 60)
$(cat "$dir/place.out")
$(radio)"
	timeout 30 "$hull" exec ap2 -- touch /tmp/end > /dev/null 2>&1
	wait "$pid_ap2"

	if [ ! -f "$(dirname "$hull")/hull-phone-hotspot.dex" ]; then
		printf 'air-phone: the hotspot not tried: no hull-phone-hotspot.dex beside hull, which wants javac and an Android SDK\n'
	elif [ -x /usr/sbin/wpa_supplicant ] && busybox udhcpc --help > /dev/null 2>&1; then
		spot=$(timeout 90 "$hull" exec p -- hotspot 'hull spot' password123 2>&1)
		through=$(cd / && timeout -k 2 300 "$hull" run -f "$dir/st.conf" 2>&1)
		spot="$spot
$(timeout 90 "$hull" exec p -- hotspot off 2>&1)"
		cases=$((cases + 1))
		printf '%s\n' "$spot" | grep -q '^on: [0-9.]* on wlan0' && printf '%s\n' "$spot" | grep -qx off &&
			printf '%s\n' "$through" | grep -q "^router $(printf '%s\n' "$spot" | sed -n 's/^on: \([0-9.]*\) .*/\1/p')" &&
			printf '%s\n' "$through" | grep -q '^out .* 5 received' ||
			fail "a vm did not join the phone's hotspot and get out through it" "$spot
$through
$(radio)"
	else
		printf "air-phone: no wpa_supplicant or busybox: the phone's hotspot not tried\\n"
	fi
fi

timeout 30 "$hull" exec p -- touch /data/local/tmp/end > /dev/null 2>&1
timeout 30 "$hull" exec ap -- touch /tmp/end > /dev/null 2>&1
if [ "$failures" -ne 0 ]; then
	timeout 60 "$hull" stop p > /dev/null 2>&1
	timeout 60 "$hull" stop ap > /dev/null 2>&1
	timeout 60 "$hull" stop ap2 > /dev/null 2>&1
fi
wait "$pid_p"
status=$?
wait "$pid_ap"
left=$(pgrep -f 'hull --hull-phone-radio' | while read -r p; do
	tr '\0' '\n' < "/proc/$p/environ" 2> /dev/null | grep -qx "XDG_RUNTIME_DIR=$XDG_RUNTIME_DIR" && echo "$p"
done)
if [ "$failures" -eq 0 ]; then
	cases=$((cases + 1))
	[ "$status" -eq 0 ] && [ -z "$left" ] ||
		fail "the phone did not end, its radios' process with it" "exit $status, still running: $left"
fi

if [ "$failures" -eq 0 ]; then
	case $dir in
	*/test/air-phone) rm -rf -- "$dir" ;;
	esac
fi
printf 'air-phone: %u cases, %u failed\n' "$cases" "$failures"
[ "$failures" -eq 0 ]
