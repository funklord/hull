#!/bin/sh
# air_ap_wpa3.sh CONF SECONDS FORGE DEAUTH -- an access point of
# test/air_board_test.sh, run inside its vm: hostapd by CONF (which names
# /tmp/hctl its control socket) on wlan0, 192.168.79.1, and wlan1 a monitor
# on channel 1. Each second it says the station joined to it and whether
# 192.168.79.2 answers a ping, its data "hull" over and over; when the
# station has joined, the AKM it joined by; FORGE seconds after that,
# air_forge.py's unprotected deauthentications; DEAUTH seconds after,
# hostapd's own, reason 5, protected where the station's management frames
# are; 0
# for neither. Bounded: SECONDS turns of its loop, hostapd by `timeout`.
conf=$1
seconds=$2
forge=$3
deauth=$4
here=$(dirname "$0")
bssid=$(cat /sys/class/net/wlan0/address)
echo bssid=$bssid
ip addr add 192.168.79.1/24 dev wlan0
iw dev wlan1 set type monitor
ip link set wlan1 up
iw dev wlan1 set channel 1
timeout "$seconds" hostapd "$conf" | sed -nu 's/.*\(AP-STA-CONNECTED\|AP-STA-DISCONNECTED\).*/hostapd: \1/p' &
joined=0
for i in $(seq 1 "$seconds"); do
	sleep 1
	sta=$(iw dev wlan0 station dump | sed -n 's/^Station \([0-9a-f:]*\).*/\1/p' | head -n 1)
	echo "t=$i sta=$sta"
	[ -n "$sta" ] && [ "$joined" -eq 0 ] && joined=$i
	# The AKM once its handshake has had time: 00-0f-ac-8 SAE, -2 a PSK, -18 OWE.
	if [ -n "$sta" ] && [ "$i" -eq $((joined + 3)) ]; then
		echo "t=$i akm=$(hostapd_cli -p /tmp/hctl sta "$sta" | sed -n 's/^AKMSuiteSelector=//p')"
	fi
	# Each ping begins with a broadcast ARP, as air_board_test.sh's do: a
	# C3 under MicroPython, in modem sleep, misses unicast its access point
	# holds for it (project.md, the air's WiFi), and wakes for a broadcast.
	ip neigh flush dev wlan0
	ping -c 1 -W 1 -p 68756c6c 192.168.79.2 > /dev/null 2>&1 && echo "t=$i pinged"
	if [ -n "$sta" ] && [ "$forge" -gt 0 ] && [ "$i" -eq $((joined + forge)) ]; then
		echo "t=$i $(python3 -I "$here/air_forge.py" wlan1 "$sta" "$bssid")"
	fi
	if [ -n "$sta" ] && [ "$deauth" -gt 0 ] && [ "$i" -eq $((joined + deauth)) ]; then
		hostapd_cli -p /tmp/hctl deauthenticate "$sta" reason=5 > /dev/null && echo "t=$i deauthenticated"
	fi
done
