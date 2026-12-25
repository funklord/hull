#!/bin/sh
# air_wpa3_test.sh -- an emulated ESP32's and C3's WiFi on an air (project.md
# section 8.2, Airs) by WPA3 and OWE, against hostapd in a vm: management
# frames protected (802.11w) -- SA Query, a deauthentication's CCMP, a
# group's BIP -- which the ESP32's driver seals in software and the C3's
# leaves to the MAC's CCMP, as its key slot says; SAE by hash-to-element;
# OWE; and WPA2/WPA3 transition mode.
#
#   - An ESP32 under test/board/idf_sta (ESP-IDF 5.2.2's station) joins by
#     SAE with hash-to-element alone (sae_pwe=1), PMF required, and answers
#     pings; deauthentications forged without the keys, to it and to every
#     station, are ignored after an SA Query its access point answers; the
#     access point's own, protected, is honoured; the air's capture holds
#     protected data and management frames, and not the pings' pattern.
#   - Another password never joins (MicroPython, hunting and pecking).
#   - A C3 under MicroPython joins SAE with PMF required, answers, and
#     ignores the same forgeries, its SA Queries sealed by the MAC.
#   - The ESP32 joins an OWE network, its frames protected.
#   - MicroPython's ESP32 joins a network of WPA2 and WPA3 by its password.
#
# Run by `make check-air`, after air_board_test.sh, and needing what it
# needs: KVM, hostapd and iw on the host, whose / the vms run on, the qemu of
# `make esp-qemu-lora` named by HULL_ESP_LORA_QEMU, and MicroPython from
# `hull esp fetch`. idf_sta's image, which `make` builds where ESP-IDF 5.2.2
# is in the user's cache, is named by HULL_IDF_STA; without it its cases
# are skipped, said. Every run is under `timeout`; the access points' loops
# end by their counts, hostapd by its timeout, the boards' by their loops.
# Its core is its own, its runtime directory under $BUILD_DIR, removed at
# the end with what the machines printed.

set -u

hull=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
here=$(cd "$(dirname "$0")" && pwd)
dir=${BUILD_DIR:?}/test/air-wpa3
case $dir in
*/test/air-wpa3) rm -rf -- "$dir" ;;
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
	printf 'air-wpa3: needs /dev/kvm and /dev/vhost-vsock open to this user\n'
	exit 1
fi
for tool in /usr/sbin/hostapd /usr/sbin/hostapd_cli /usr/sbin/iw; do
	if [ ! -x "$tool" ]; then
		printf 'air-wpa3: skipped: the host has no %s, which the access points run\n' "$tool"
		exit 0
	fi
done
if [ -z "${HULL_ESP_LORA_QEMU:-}" ] || [ ! -x "$HULL_ESP_LORA_QEMU" ]; then
	printf 'air-wpa3: skipped: no qemu of make esp-qemu-lora named by HULL_ESP_LORA_QEMU\n'
	exit 0
fi
if ! mp=$(timeout 300 "$hull" esp fetch micropython esp32 2> "$dir/fetch.out") || [ ! -f "$mp" ]; then
	printf 'air-wpa3: skipped: no MicroPython for the ESP32: %s\n' "$(cat "$dir/fetch.out")"
	exit 0
fi
ln -s "$mp" "$dir/mp.fw"
idf=""
if [ -n "${HULL_IDF_STA:-}" ] && [ -f "$HULL_IDF_STA" ]; then
	ln -s "$(cd "$(dirname "$HULL_IDF_STA")" && pwd)/$(basename "$HULL_IDF_STA")" "$dir/idf.fw"
	idf=yes
else
	printf 'air-wpa3: no ESP-IDF station named by HULL_IDF_STA: its cases (SAE-H2E, OWE) skipped\n'
fi

# ap NAME AIR SECONDS FORGE DEAUTH LINES: an access point of hostapd's, its
# configuration LINES after the common ones, run by air_ap_wpa3.sh (which
# says what FORGE and DEAUTH do), on channel 1 of AIR.
ap() {
	printf 'interface=wlan0\ndriver=nl80211\nctrl_interface=/tmp/hctl\nhw_mode=g\nchannel=1\n%s\n' "$6" > "$dir/$1.hostapd"
	printf '(machine (source "dir:/") (backend vm) (mutable overlay) (network none) (hostname "%s") (wifi (air "%s") (radios 2)) (command "/bin/sh" "%s/air_ap_wpa3.sh" "%s/%s.hostapd" "%s" "%s" "%s"))\n' \
		"$1" "$2" "$here" "$dir" "$1" "$3" "$4" "$5" > "$dir/$1.conf"
}
board() { # NAME AIR FIRMWARE CHIP
	printf '(machine (backend pc) (hostname "%s") (source "image:./%s") (tuning (pc (machine %s) (wifi (air "%s")) (icount 3))))\n' \
		"$1" "$3" "$4" "$2" > "$dir/$1.conf"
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
# start AP BOARD SECONDS: both machines run, the air captured into
# $dir/BOARD.pcap; their pids in $ap_pid and $board_pid.
start() {
	(cd / && timeout -k 2 "$3" "$hull" run -f "$dir/$1.conf" > "$dir/$1.out" 2>&1) &
	ap_pid=$!
	sleep 3
	(cd "$dir" && HULL_ESP_LORA_QEMU=$HULL_ESP_LORA_QEMU exec timeout -k 2 "$3" "$hull" run -f "$dir/$2.conf" \
		> "$dir/$2.out" 2>&1) &
	board_pid=$!
	tries=0
	until "$hull" segment "air-$air" capture all in "$dir/$2.pcap" frames=20000 > "$dir/$2.capture" 2>&1; do
		tries=$((tries + 1))
		[ "$tries" -lt 40 ] || break
		sleep 0.5
	done
}
finish() { # AP BOARD
	"$hull" segment "air-$air" capture stop > /dev/null 2>&1
	timeout 30 "$hull" stop "$2" > /dev/null 2>&1
	timeout 30 "$hull" stop "$1" > /dev/null 2>&1
	wait "$board_pid"
	wait "$ap_pid"
}
# The seconds the access point's pings were answered, from FROM to TO.
pinged() { # FILE FROM TO
	sed -n 's/^t=\([0-9]*\) pinged$/\1/p' "$1" | awk -v from="$2" -v to="$3" '$1 >= from && $1 <= to' | wc -l
}
# The access point's second at which a line ending in WHAT was said, 0 if none.
second() { # FILE WHAT
	sed -n "s/^t=\\([0-9]*\\) $2\$/\\1/p" "$1" | head -n 1 | grep . || echo 0
}
sniff() { # BOARD
	python3 -I "$here/air_ccmp_pcap.py" "$dir/$1.pcap" 2>&1
}

# SAE by hash-to-element alone, management frames protected, an ESP32
# under ESP-IDF's station: joined by the access point's SAE (AKM 8) and
# pinged; six deauthentications forged 15 s after it joined, unprotected,
# which its driver answers by an SA Query and then ignores, pings answered
# on; 35 s after, the access point's own with reason 5, protected, which
# it honours; and on the air, every data frame protected, management
# frames protected too, and not the pings' pattern.
if [ -n "$idf" ]; then
	air=h2e-$$
	ap ah2e "$air" 200 15 35 'ssid=wpa3-air
wpa=2
wpa_key_mgmt=SAE
rsn_pairwise=CCMP
ieee80211w=2
sae_pwe=1
sae_password=air-secret-3'
	board eh2e "$air" idf.fw esp32-devkitc
	start ah2e eh2e 290
	said=$(timeout 260 python3 -I "$here/board/idf_air.py" "$hull" eh2e h2e 150 wpa3-air 240 air-secret-3 2>&1)
	finish ah2e eh2e
	printf '%s\n' "$said" > "$dir/eh2e.said"
	joined=$(sed -n 's/^t=\([0-9]*\) sta=..*/\1/p' "$dir/ah2e.out" | head -n 1)
	forged=$(second "$dir/ah2e.out" 'forged 6')
	deauthenticated=$(second "$dir/ah2e.out" deauthenticated)
	cases=$((cases + 1))
	grep -q '^t=[0-9]* akm=00-0f-ac-8$' "$dir/ah2e.out" && [ "$(pinged "$dir/ah2e.out" 0 "$forged")" -ge 1 ] &&
		printf '%s\n' "$said" | grep -q '^t=[0-9]* wifi True -50 wpa3 ' ||
		fail "an ESP32 did not join an access point of SAE by hash-to-element alone, PMF required, and answer" "$said
$(cat "$dir/ah2e.out")"
	cases=$((cases + 1))
	[ "$forged" -gt 0 ] && [ "$(pinged "$dir/ah2e.out" $((forged + 1)) $((joined + 34)))" -ge 5 ] &&
		printf '%s\n' "$said" | grep -q 'SA query' && ! printf '%s\n' "$said" | grep -q '^event disconnected reason 7$' ||
		fail "an ESP32 with PMF did not ignore deauthentications forged without the keys" "forged at $forged, joined at $joined
$said
$(cat "$dir/ah2e.out")"
	cases=$((cases + 1))
	[ "$deauthenticated" -gt 0 ] && printf '%s\n' "$said" | grep -q '^event disconnected reason 5$' ||
		fail "an ESP32 with PMF did not honour its access point's protected deauthentication" "$said
$(cat "$dir/ah2e.out")"
	cases=$((cases + 1))
	sniffed=$(sniff eh2e)
	printf '%s\n' "$sniffed" | grep -q '^protected [1-9][0-9]* clear-data 0 marker 0$' &&
		printf '%s\n' "$sniffed" | grep -q '^management protected [1-9]' ||
		fail "the air's capture of a WPA3 network has data in the clear, the pings' pattern, or no protected management frame" "$sniffed
$(cat "$dir/eh2e.capture")"
fi

# Another password: SAE's confirm does not verify, and MicroPython's
# ESP32 never joins.
air=wrong-$$
ap awrong "$air" 170 0 0 'ssid=wpa3-air
wpa=2
wpa_key_mgmt=SAE
rsn_pairwise=CCMP
ieee80211w=2
sae_pwe=2
sae_password=air-secret-3'
board ewrong "$air" mp.fw esp32-devkitc
start awrong ewrong 230
booted ewrong
said=$(timeout 180 python3 -I "$here/board/mp_air.py" "$hull" ewrong wpa3-air 192.168.79.2 50 170 "not-the-secret" 2>&1)
finish awrong ewrong
cases=$((cases + 1))
printf '%s\n' "$said" | grep -q '^loop end' && ! printf '%s\n' "$said" | grep -q '^t=[0-9]* wifi True' &&
	! grep -q '^t=[0-9]* pinged$' "$dir/awrong.out" ||
	fail "an ESP32 joined a WPA3 access point on the air by another password" "$said
$(cat "$dir/awrong.out")"

# A C3's, under MicroPython: SAE, PMF required, joined and pinged, and the
# forged deauthentications ignored, pings answered after them.
if [ -x "$(dirname "$HULL_ESP_LORA_QEMU")/qemu-system-riscv32" ] &&
   c3=$(timeout 300 "$hull" esp fetch micropython esp32c3 2> "$dir/fetch3.out") && [ -f "$c3" ]; then
	ln -s "$c3" "$dir/c3.fw"
	air=c3-$$
	ap ac3 "$air" 200 15 0 'ssid=wpa3-air
wpa=2
wpa_key_mgmt=SAE
rsn_pairwise=CCMP
ieee80211w=2
sae_pwe=2
sae_password=air-secret-3'
	board ec3 "$air" c3.fw esp32c3
	start ac3 ec3 290
	booted ec3
	said=$(timeout 240 python3 -I "$here/board/mp_air.py" "$hull" ec3 wpa3-air 192.168.79.2 90 230 air-secret-3 2>&1)
	finish ac3 ec3
	forged=$(second "$dir/ac3.out" 'forged 6')
	cases=$((cases + 1))
	grep -q '^t=[0-9]* akm=00-0f-ac-8$' "$dir/ac3.out" && printf '%s\n' "$said" | grep -q '^t=[0-9]* wifi True 1010 -50$' &&
		[ "$(pinged "$dir/ac3.out" 0 "$forged")" -ge 1 ] ||
		fail "an ESP32-C3 did not join a WPA3 access point on the air, PMF required, and answer" "$said
$(cat "$dir/ac3.out")"
	cases=$((cases + 1))
	[ "$forged" -gt 0 ] && [ "$(pinged "$dir/ac3.out" $((forged + 1)) 200)" -ge 5 ] ||
		fail "an ESP32-C3 with PMF did not ignore deauthentications forged without the keys" "forged at $forged
$said
$(cat "$dir/ac3.out")"
else
	printf 'air-wpa3: no C3 tried: no qemu-system-riscv32 beside %s, or no MicroPython for it\n' "$HULL_ESP_LORA_QEMU"
fi

# OWE: no password, the keys by Diffie-Hellman in the association (AKM 18),
# management frames protected; joined, pinged, and its frames protected.
if [ -n "$idf" ]; then
	air=owe-$$
	ap aowe "$air" 170 0 0 'ssid=owe-air
wpa=2
wpa_key_mgmt=OWE
rsn_pairwise=CCMP
ieee80211w=2'
	board eowe "$air" idf.fw esp32-devkitc
	start aowe eowe 230
	said=$(timeout 200 python3 -I "$here/board/idf_air.py" "$hull" eowe owe 80 owe-air 190 2>&1)
	finish aowe eowe
	cases=$((cases + 1))
	grep -q '^t=[0-9]* akm=00-0f-ac-18$' "$dir/aowe.out" && grep -q '^t=[0-9]* pinged$' "$dir/aowe.out" &&
		printf '%s\n' "$said" | grep -q '^t=[0-9]* wifi True -50 owe ' ||
		fail "an ESP32 did not join an OWE access point on the air and answer" "$said
$(cat "$dir/aowe.out")"
	cases=$((cases + 1))
	sniff eowe | grep -q '^protected [1-9][0-9]* clear-data 0 marker 0$' ||
		fail "the air's capture of an OWE network has data in the clear, or the pings' pattern" "$(sniff eowe)"
fi

# Transition mode: WPA2's PSK and SAE both offered, PMF capable; the ESP32's
# MicroPython joins by the password, by SAE, and answers.
air=mixed-$$
ap amixed "$air" 170 0 0 'ssid=mixed-air
wpa=2
wpa_key_mgmt=WPA-PSK SAE
rsn_pairwise=CCMP
ieee80211w=1
sae_pwe=2
wpa_passphrase=air-secret-3'
board emixed "$air" mp.fw esp32-devkitc
start amixed emixed 230
booted emixed
said=$(timeout 180 python3 -I "$here/board/mp_air.py" "$hull" emixed mixed-air 192.168.79.2 60 170 air-secret-3 2>&1)
finish amixed emixed
cases=$((cases + 1))
grep -q '^t=[0-9]* akm=00-0f-ac-8$' "$dir/amixed.out" && grep -q '^t=[0-9]* pinged$' "$dir/amixed.out" &&
	printf '%s\n' "$said" | grep -q '^t=[0-9]* wifi True 1010 -50$' ||
	fail "an ESP32 did not join a WPA2/WPA3 transition network on the air by SAE and answer" "$said
$(cat "$dir/amixed.out")"

case $dir in
*/test/air-wpa3) rm -rf -- "$dir" ;;
esac
printf 'air-wpa3: %u cases, %u failed\n' "$cases" "$failures"
[ "$failures" -eq 0 ]
