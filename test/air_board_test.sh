#!/bin/sh
# air_board_test.sh -- an emulated ESP32's WiFi on an air (project.md
# section 8.2, Airs): MicroPython's station, in hull's build of Espressif's
# qemu, joins an open access point hostapd runs in a vm on mac80211_hwsim,
# both on one air of the core's, and the access point pings it; then a
# WPA2 one, CCMP between hostapd's mac80211 and the board's modelled MAC,
# the group's key renewed, the air captured, and another password refused;
# a C3's the same by WPA2, where hull's riscv32 qemu is built; an S3's and a
# C6's; a C3, an S3 and a C6 in modem sleep, answering pings their access
# point holds for them, which they take when they wake at a TBTT; each chip an
# access point 40 MHz wide, heard on its primary channel and joined; then two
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

# ap_wpa NAME AIR CHANNEL SECONDS: the same, network "wpa-air" by WPA2's
# password "air secret", CCMP for both keys and the group's renewed every 5
# s; forgetting its neighbours each second, so each ping begins with a
# broadcast ARP under the group's key of the moment -- unless a fifth
# argument, "keep", has it keep them, so each ping is a unicast its access
# point holds for a station asleep; its pings' data "hull" over and over;
# and saying each group handshake hostapd finishes.
ap_wpa() {
	flush='ip neigh flush dev wlan0; '
	[ "${5:-}" = keep ] && flush=
	printf '(machine (source "dir:/") (backend vm) (mutable overlay) (network none) (hostname "%s") (wifi (air "%s") (radios 1)) (command "/bin/sh" "-c" "printf %s > /tmp/h.conf; echo bssid=$(cat /sys/class/net/wlan0/address); ip addr add 192.168.79.1/24 dev wlan0; timeout %s hostapd /tmp/h.conf | sed -nu %s & for i in $(seq 1 %s); do sleep 1; %secho t=$i $(iw dev wlan0 station dump | sed -n %s); ping -c 1 -W 1 -p 68756c6c 192.168.79.2 > /dev/null 2>&1 && echo t=$i pinged; done"))\n' \
		"$1" "$2" "'interface=wlan0\\\\ndriver=nl80211\\\\nssid=wpa-air\\\\nhw_mode=g\\\\nchannel=$3\\\\nwpa=2\\\\nwpa_key_mgmt=WPA-PSK\\\\nrsn_pairwise=CCMP\\\\nwpa_passphrase=air secret\\\\nwpa_group_rekey=5\\\\n'" \
		"$4" "'s/.*\\\\(group key handshake completed\\\\).*/hostapd: \\\\1/p'" \
		"$4" "$flush" "'s/^Station \\\\([0-9a-f:]*\\\\).*/sta=\\\\1/p'" > "$dir/$1.conf"
}
# pings_late FILE: the pings answered past the first 20 s, by which the
# group's key has been renewed at least twice.
pings_late() {
	sed -n 's/^t=\([0-9]*\) pinged$/\1/p' "$1" | awk '$1 > 20' | wc -l
}

# WPA2 on the air: the ESP32 joins hostapd's network by its password, its
# MAC encrypting and decrypting by CCMP with the keys its driver put in the
# MAC's key table, so mac80211 in the vm reads its frames with its own CCMP
# and the board reads the access point's. Pinged past two renewals of the
# group's key, each ping's ARP a broadcast under the newest. What the
# machines send on the air is captured: the board's data frames are
# protected, and none holds the pings' pattern.
air=wpa-$$
ap_wpa wap "$air" 1 260
board ewpa "$air"
(cd / && timeout -k 2 290 "$hull" run -f "$dir/wap.conf" > "$dir/wap.out" 2>&1) &
wap=$!
sleep 3
(cd "$dir" && HULL_ESP_LORA_QEMU=$HULL_ESP_LORA_QEMU exec timeout -k 2 290 "$hull" run -f "$dir/ewpa.conf" \
	> "$dir/ewpa.out" 2>&1) &
ewpa=$!
tries=0
until "$hull" segment "air-$air" capture all in "$dir/wpa.pcap" frames=20000 > "$dir/capture.out" 2>&1; do
	tries=$((tries + 1))
	[ "$tries" -lt 40 ] || break
	sleep 0.5
done
booted ewpa
said=$(timeout 230 python3 -I "$here/board/mp_air.py" "$hull" ewpa wpa-air 192.168.79.2 80 220 "air secret" 2>&1)
"$hull" segment "air-$air" capture stop > /dev/null 2>&1
timeout 30 "$hull" stop ewpa > /dev/null 2>&1
timeout 30 "$hull" stop wap > /dev/null 2>&1
wait $ewpa
wait $wap
cases=$((cases + 1))
printf '%s\n' "$said" | grep -q '^t=[0-9]* wifi True 1010 -50$' && grep -q '^t=[0-9]* pinged$' "$dir/wap.out" &&
	grep -aq 'esp32_wifi: CCMP: ' "$dir/ewpa.out" ||
	fail "an ESP32 did not join a WPA2 access point on the air by CCMP and answer its pings" "$said
$(cat "$dir/wap.out")
$(grep -a 'esp32_wifi' "$dir/ewpa.out" | tail -8)"
cases=$((cases + 1))
late=$(pings_late "$dir/wap.out")
[ "$(grep -c 'hostapd: group key handshake completed' "$dir/wap.out")" -ge 2 ] && [ "$late" -ge 5 ] ||
	fail "the ESP32 did not keep answering on the air as the group's key was renewed" "$late pings past 20 s
$(cat "$dir/wap.out")"
cases=$((cases + 1))
sniffed=$(python3 -I "$here/air_ccmp_pcap.py" "$dir/wpa.pcap" "$dir/wpa-wlan.pcap" 2>&1)
printf '%s\n' "$sniffed" | grep -q '^protected [1-9][0-9]* clear-data 0 marker 0$' ||
	fail "the air's capture of a WPA2 network has data in the clear, or the pings' pattern" "$sniffed
$(cat "$dir/capture.out")"
# And Wireshark, another's CCMP, given the password and the handshake it
# saw, reads the board's answers to the pings, pattern and all.
if command -v tshark > /dev/null 2>&1; then
	cases=$((cases + 1))
	opened=$(timeout 120 tshark -r "$dir/wpa-wlan.pcap" -o wlan.enable_decryption:TRUE \
		-o 'uat:80211_keys:"wpa-pwd","air secret:wpa-air"' -T fields -e data.data \
		-Y 'icmp.type == 0 && ip.src == 192.168.79.2' 2> /dev/null | grep -c '68756c6c68756c6c')
	[ "$opened" -ge 1 ] ||
		fail "Wireshark did not open the ESP32's CCMP frames by the network's password" "$opened answers read"
fi

# And by another password: the station's second message fails hostapd's
# MIC, and it never joins nor answers.
air=wrong-$$
ap_wpa wwap "$air" 1 200
board ewrong "$air"
(cd / && timeout -k 2 230 "$hull" run -f "$dir/wwap.conf" > "$dir/wwap.out" 2>&1) &
wwap=$!
sleep 3
(cd "$dir" && HULL_ESP_LORA_QEMU=$HULL_ESP_LORA_QEMU exec timeout -k 2 230 "$hull" run -f "$dir/ewrong.conf" \
	> "$dir/ewrong.out" 2>&1) &
ewrong=$!
booted ewrong
said=$(timeout 180 python3 -I "$here/board/mp_air.py" "$hull" ewrong wpa-air 192.168.79.2 50 170 "not the secret" 2>&1)
timeout 30 "$hull" stop ewrong > /dev/null 2>&1
timeout 30 "$hull" stop wwap > /dev/null 2>&1
wait $ewrong
wait $wwap
cases=$((cases + 1))
printf '%s\n' "$said" | grep -q '^loop end' && ! printf '%s\n' "$said" | grep -q '^t=[0-9]* wifi True' &&
	! grep -q '^t=[0-9]* pinged$' "$dir/wwap.out" ||
	fail "an ESP32 joined a WPA2 access point on the air by another password" "$said
$(cat "$dir/wwap.out")"

# And a C3's, lcgamboa's other MAC, on the same model of the air, where
# hull's riscv32 qemu is beside the xtensa one: WPA2 joined, its key table
# the ESP32's, and pinged across, its RSSI the table's as the ESP32's is.
if [ -x "$(dirname "$HULL_ESP_LORA_QEMU")/qemu-system-riscv32" ] &&
   c3=$(timeout 300 "$hull" esp fetch micropython esp32c3 2> "$dir/fetch3.out") && [ -f "$c3" ]; then
	ln -s "$c3" "$dir/c3.fw"
	air=c3-$$
	ap_wpa cap "$air" 1 260
	sed 's/(hostname "eb")/(hostname "e3")/; s/mp\.fw/c3.fw/; s/(machine esp32-devkitc)/(machine esp32c3)/; s/(air "[^"]*")/(air "'"$air"'")/' \
		"$dir/eb.conf" > "$dir/e3.conf"
	(cd / && timeout -k 2 290 "$hull" run -f "$dir/cap.conf" > "$dir/cap.out" 2>&1) &
	cap=$!
	sleep 3
	(cd "$dir" && HULL_ESP_LORA_QEMU=$HULL_ESP_LORA_QEMU exec timeout -k 2 290 "$hull" run -f "$dir/e3.conf" \
		> "$dir/e3.out" 2>&1) &
	e3=$!
	booted e3
	said3=$(timeout 230 python3 -I "$here/board/mp_air.py" "$hull" e3 wpa-air 192.168.79.2 60 220 "air secret" 2>&1)
	timeout 30 "$hull" stop e3 > /dev/null 2>&1
	timeout 30 "$hull" stop cap > /dev/null 2>&1
	wait $e3
	wait $cap
	cases=$((cases + 1))
	printf '%s\n' "$said3" | grep -q '^t=[0-9]* wifi True 1010 -50$' && grep -q '^t=[0-9]* pinged$' "$dir/cap.out" &&
		grep -aq 'esp32_wifi: CCMP: ' "$dir/e3.out" ||
		fail "an ESP32-C3 did not join a WPA2 access point on the air by CCMP and answer its pings" "$said3
$(cat "$dir/cap.out")
$(grep -a 'esp32_wifi' "$dir/e3.out" | tail -8)"
else
	printf 'air-board: no C3 tried: no qemu-system-riscv32 beside %s, or no MicroPython for it\n' "$HULL_ESP_LORA_QEMU"
fi

# And an S3's and a C6's, hull's own MACs, on the same air by WPA2: each
# joins, its MAC sealing by the keys its driver put in its table at 0x1400
# and 0x1800 into the MAC, as the C3's layout has them; pinged across; and
# the air's capture all protected, with the pings' pattern in none.
# wpa_chip NAME CHIP MACHINE EMULATOR [MEMORY]
wpa_chip() {
	if [ ! -x "$4" ] || ! fw=$(timeout 300 "$hull" esp fetch micropython "$2" 2> "$dir/fetch-$1.out") || [ ! -f "$fw" ]; then
		printf 'air-board: no %s tried: no %s, or no MicroPython for it\n' "$2" "$4"
		return
	fi
	ln -sf "$fw" "$dir/$1.fw"
	air=$1-$$
	ap_wpa "$1ap" "$air" 1 260
	printf '(machine (backend pc) (hostname "%s") %s(source "image:./%s.fw") (tuning (pc (machine %s) (wifi (air "%s")) (icount 3))))\n' \
		"$1" "${5:+(memory \"$5\") }" "$1" "$3" "$air" > "$dir/$1.conf"
	(cd / && timeout -k 2 290 "$hull" run -f "$dir/$1ap.conf" > "$dir/$1ap.out" 2>&1) &
	chip_ap=$!
	sleep 3
	(cd "$dir" && HULL_ESP_LORA_QEMU=$HULL_ESP_LORA_QEMU exec timeout -k 2 290 "$hull" run -f "$dir/$1.conf" \
		> "$dir/$1.out" 2>&1) &
	chip_board=$!
	tries=0
	until "$hull" segment "air-$air" capture all in "$dir/$1.pcap" frames=20000 > "$dir/$1-capture.out" 2>&1; do
		tries=$((tries + 1))
		[ "$tries" -lt 40 ] || break
		sleep 0.5
	done
	booted "$1"
	said=$(timeout 230 python3 -I "$here/board/mp_air.py" "$hull" "$1" wpa-air 192.168.79.2 60 220 "air secret" 2>&1)
	"$hull" segment "air-$air" capture stop > /dev/null 2>&1
	timeout 30 "$hull" stop "$1" > /dev/null 2>&1
	timeout 30 "$hull" stop "$1ap" > /dev/null 2>&1
	wait $chip_board
	wait $chip_ap
	cases=$((cases + 1))
	printf '%s\n' "$said" | grep -q '^t=[0-9]* wifi True 1010 -50$' && grep -q '^t=[0-9]* pinged$' "$dir/$1ap.out" &&
		grep -aq "CCMP: the MAC's key slot [0-9]* holds a key for .*, cipher 3" "$dir/$1.out" ||
		fail "an $2 did not join a WPA2 access point on the air by CCMP and answer its pings" "$said
$(cat "$dir/$1ap.out")
$(grep -a 'esp32_wifi' "$dir/$1.out" | tail -8)"
	cases=$((cases + 1))
	sniffed=$(python3 -I "$here/air_ccmp_pcap.py" "$dir/$1.pcap" "$dir/$1-wlan.pcap" 2>&1)
	printf '%s\n' "$sniffed" | grep -q '^protected [1-9][0-9]* clear-data 0 marker 0$' ||
		fail "the air's capture of an $2 on a WPA2 network has data in the clear, or the pings' pattern" "$sniffed
$(cat "$dir/$1-capture.out")"
}
wpa_chip es3 esp32s3 esp32-s3-devkitc-1 "$HULL_ESP_LORA_QEMU" 8M
wpa_chip ec6 esp32c6 esp32-c6-devkitc-1 "$(dirname "$HULL_ESP_LORA_QEMU")/qemu-system-riscv32"

# And in modem sleep, MicroPython's default, as a person's board would sit
# on a network: the access point keeps its neighbours, so each ping is a
# unicast it holds for the sleeping station, which the station takes only
# when it wakes at a TBTT -- by the TSF and power block beside its MAC --
# reads its AID in a beacon's TIM and asks. Without that block's TBTT a C3
# answered 7 of 38, an S3 6 of 35 and a C6 8 of 37, woken only by
# something else. Every second's ping after the first answered, while the
# access point has the station, is to be answered, but for two.
# ps_chip NAME CHIP MACHINE EMULATOR [MEMORY]
ps_chip() {
	if [ ! -x "$4" ] || ! fw=$(timeout 300 "$hull" esp fetch micropython "$2" 2> "$dir/fetch-$1.out") || [ ! -f "$fw" ]; then
		printf 'air-board: no %s tried in modem sleep: no %s, or no MicroPython for it\n' "$2" "$4"
		return
	fi
	ln -sf "$fw" "$dir/$1.fw"
	air=$1-$$
	ap_wpa "$1ap" "$air" 1 260 keep
	printf '(machine (backend pc) (hostname "%s") %s(source "image:./%s.fw") (tuning (pc (machine %s) (wifi (air "%s")) (icount 3))))\n' \
		"$1" "${5:+(memory \"$5\") }" "$1" "$3" "$air" > "$dir/$1.conf"
	(cd / && timeout -k 2 290 "$hull" run -f "$dir/$1ap.conf" > "$dir/$1ap.out" 2>&1) &
	chip_ap=$!
	sleep 3
	(cd "$dir" && HULL_ESP_LORA_QEMU=$HULL_ESP_LORA_QEMU exec timeout -k 2 290 "$hull" run -f "$dir/$1.conf" \
		> "$dir/$1.out" 2>&1) &
	chip_board=$!
	booted "$1"
	said=$(timeout 230 python3 -I "$here/board/mp_air.py" "$hull" "$1" wpa-air 192.168.79.2 60 220 "air secret" 2>&1)
	timeout 30 "$hull" stop "$1" > /dev/null 2>&1
	timeout 30 "$hull" stop "$1ap" > /dev/null 2>&1
	wait $chip_board
	wait $chip_ap
	# Asked: each second from the first ping answered to the last second the
	# access point had the station or a ping answered -- which a station it
	# had dropped a while, as a sleeping one was, does not shorten.
	asked=$(awk '{ split($1, t, "=") } $2 == "pinged" { if (!first) first = t[2]; last = t[2] }
		$2 ~ /^sta=/ && first && t[2] > last { last = t[2] } END { print first ? last - first + 1 : 0 }' "$dir/$1ap.out")
	answered=$(grep -c '^t=[0-9]* pinged$' "$dir/$1ap.out")
	printf 'air-board: %s in modem sleep answered %s of %s pings\n' "$2" "$answered" "$asked"
	cases=$((cases + 1))
	[ "$asked" -ge 20 ] && [ "$answered" -ge $((asked - 2)) ] &&
		grep -aq 'TSF: the station.s TBTT is on' "$dir/$1.out" ||
		fail "an $2 in modem sleep did not answer its access point's held pings" "answered $answered of $asked
$said
$(cat "$dir/$1ap.out")
$(grep -a 'esp32_wifi' "$dir/$1.out" | tail -8)"
}
ps_chip pc3 esp32c3 esp32c3 "$(dirname "$HULL_ESP_LORA_QEMU")/qemu-system-riscv32"
ps_chip ps3 esp32s3 esp32-s3-devkitc-1 "$HULL_ESP_LORA_QEMU" 8M
ps_chip pc6 esp32c6 esp32-c6-devkitc-1 "$(dirname "$HULL_ESP_LORA_QEMU")/qemu-system-riscv32"

# wide_ap NAME CHIP MACHINE QEMU [MEMORY]: the chip an access point as its
# driver makes one, 40 MHz wide: channel 1 its primary, the radio tuned to
# the middle, 2422 MHz. An ESP32 on the same air, scanning 20 MHz wide, has to
# hear it on channel 1, join it and be given an address by it.
wide_ap() {
	if [ ! -x "$4" ] || ! fw=$(timeout 300 "$hull" esp fetch micropython "$2" 2> "$dir/fetch-$1.out") || [ ! -f "$fw" ]; then
		printf 'air-board: no %s access point tried: no %s, or no MicroPython for it\n' "$2" "$4"
		return
	fi
	ln -sf "$fw" "$dir/$1.fw"
	air=$1-$$
	printf '(machine (backend pc) (hostname "%s") %s(source "image:./%s.fw") (tuning (pc (machine %s) (wifi (air "%s")) (icount 3))))\n' \
		"$1" "${5:+(memory \"$5\") }" "$1" "$3" "$air" > "$dir/$1.conf"
	board "$1sta" "$air"
	(cd "$dir" && HULL_ESP_LORA_QEMU=$HULL_ESP_LORA_QEMU exec timeout -k 2 400 "$hull" run -f "$dir/$1.conf" \
		> "$dir/$1.out" 2>&1) &
	chip_ap=$!
	(cd "$dir" && HULL_ESP_LORA_QEMU=$HULL_ESP_LORA_QEMU exec timeout -k 2 400 "$hull" run -f "$dir/$1sta.conf" \
		> "$dir/$1sta.out" 2>&1) &
	chip_board=$!
	tries=0
	until "$hull" segment "air-$air" capture all in "$dir/$1.pcap" frames=20000 > "$dir/$1-capture.out" 2>&1; do
		tries=$((tries + 1))
		[ "$tries" -lt 40 ] || break
		sleep 0.5
	done
	booted "$1"
	booted "$1sta"
	said=$(timeout 300 python3 -I "$here/board/mp_air_ap.py" "$hull" "$1" "$1sta" 2>&1)
	"$hull" segment "air-$air" capture stop > /dev/null 2>&1
	# A vm whose radio was given an address of its own before use: the access
	# point's MAC hears it acknowledge, and does not send each frame till
	# its tries are out, by when mac80211 has given up.
	printf '(machine (source "dir:/") (backend vm) (mutable overlay) (network none) (hostname "%svm") (wifi (air "%s") (radios 1)) (command "/bin/sh" "-c" "ip link set wlan0 address 02:5b:01:00:00:01; ip link set wlan0 up; for i in 1 2 3; do iw dev wlan0 connect -w wide-air; done | grep -c connected; iw dev wlan0 link"))\n' \
		"$1" "$air" > "$dir/$1vm.conf"
	(cd / && timeout -k 2 120 "$hull" run -f "$dir/$1vm.conf" > "$dir/$1vm.out" 2>&1)
	timeout 30 "$hull" stop "$1sta" > /dev/null 2>&1
	timeout 30 "$hull" stop "$1" > /dev/null 2>&1
	wait $chip_board
	wait $chip_ap
	cases=$((cases + 1))
	printf '%s\n' "$said" | grep -qx 'scan \[1\]' && printf '%s\n' "$said" | grep -q '^joined True 192\.168\.4\.' ||
		fail "an $2's access point, 40 MHz wide, was not heard on its primary channel and joined" "$said
$(grep -a 'esp32_wifi' "$dir/$1.out" | tail -5)"
	# What it sends to one station goes by another of the MAC's queues than
	# its beacons and its DHCP server's broadcasts. Six of eight, since the
	# station sleeps between and a loaded host lets 3 s pass at times; an
	# ESP32's answered the first and then none before the seventh.
	cases=$((cases + 1))
	[ "$(printf '%s\n' "$said" | grep -cx 'echoed True')" -ge 6 ] ||
		fail "an $2's access point's answers to one station did not come" "$said"
	# ESP-NOW each way, told of its ACK, and to a MAC nobody has, told of none.
	cases=$((cases + 1))
	[ "$(printf '%s\n' "$said" | grep -cx 'now True')" -eq 2 ] && printf '%s\n' "$said" | grep -qx "heard b'from the point'" &&
		printf '%s\n' "$said" | grep -qx "heard b'from the station'" && printf '%s\n' "$said" | grep -qx 'nobody 1 1 1' ||
		fail "ESP-NOW between an $2 and an ESP32 did not arrive, or said wrong whether it had" "$said"
	cases=$((cases + 1))
	grep -q '^Connected to ' "$dir/$1vm.out" ||
		fail "a vm's radio, given another address, did not join an $2's access point" "$(cat "$dir/$1vm.out")"
	# Its driver sends those in aggregates, once its station agrees to a block
	# ack: each frame of one on the air by itself, once.
	cases=$((cases + 1))
	sniffed=$(python3 -I "$here/air_frames_pcap.py" "$dir/$1.pcap" 2>&1)
	printf '%s\n' "$sniffed" | grep -q '^data [1-9][0-9]* again 0 odd 0$' ||
		fail "what an $2's access point and its station sent was not sent once, a frame at a time" "$sniffed
$(cat "$dir/$1-capture.out")"
}
wide_ap w32 esp32 esp32-devkitc "$HULL_ESP_LORA_QEMU"
wide_ap wc3 esp32c3 esp32c3 "$(dirname "$HULL_ESP_LORA_QEMU")/qemu-system-riscv32"
wide_ap ws3 esp32s3 esp32-s3-devkitc-1 "$HULL_ESP_LORA_QEMU" 8M
wide_ap wc6 esp32c6 esp32-c6-devkitc-1 "$(dirname "$HULL_ESP_LORA_QEMU")/qemu-system-riscv32"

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
