#!/bin/sh
# ble_board_test.sh -- the Bluetooth LE of two boards on an air (project.md
# section 8.3, Bluetooth): an ESP32-C3, its Bluetooth on its WiFi's air and
# port, and an ESP32-S3, its Bluetooth on an air with no WiFi beside it, both
# on MicroPython's NimBLE over Espressif's own link layer, in hull's build of
# Espressif's qemu, and a vm's kernel and BlueZ tools 5 m from the C3:
#
#   the vm's scan finds the C3 by its name at -61 dBm, what 5 m leave of
#   0 dBm, and the C3's scan the vm; the vm reads and writes the C3's
#   characteristics, pairs with it (test/ble_pair.py, the kernel's own SMP)
#   and reads one again over the encrypted link; the C3 connects to the vm,
#   and the vm put 80 m off, both sides lose the link;
#
#   the C3 finds the S3, 10 m off at -70 dBm, connects, pairs, reads its
#   characteristic and disconnects; and encrypts a link on which the S3
#   notifies twenty times a second all the while.
#
# Run by `make check-ble`, after ble_test.sh. It needs KVM, btmgmt, gatttool,
# hcitool, script and python3 on the host, whose / the vm runs on; the qemu
# `make esp-qemu-lora` builds, named by HULL_ESP_LORA_QEMU; and MicroPython
# for both chips, which `hull esp fetch micropython` puts in the user's cache.
# Without one of these it says so and passes. Every run is under `timeout`
# and every wait counted. Its core is its own, its runtime directory under
# $BUILD_DIR, removed at the end with what the machines printed.

set -u

hull=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
here=$(cd "$(dirname "$0")" && pwd)
dir=${BUILD_DIR:?}/test/ble-board
case $dir in
*/test/ble-board) rm -rf -- "$dir" ;;
esac
mkdir -p "$dir/run"
dir=$(cd "$dir" && pwd)
XDG_RUNTIME_DIR=$dir/run
export XDG_RUNTIME_DIR
export HULL_CORE_IDLE=5
chmod 700 "$XDG_RUNTIME_DIR"
cases=0
failures=0
air=ble-$$

fail() {
	failures=$((failures + 1))
	printf 'FAIL: %s\n' "$1"
	printf '%s\n' "$2" | sed 's/^/    /'
}

if [ ! -r /dev/kvm ] || [ ! -w /dev/kvm ] || [ ! -w /dev/vhost-vsock ]; then
	printf 'ble-board: needs /dev/kvm and /dev/vhost-vsock open to this user\n'
	exit 1
fi
for tool in /usr/bin/btmgmt /usr/bin/gatttool /usr/bin/hcitool /usr/bin/script /usr/bin/python3; do
	if [ ! -x "$tool" ]; then
		printf 'ble-board: skipped: the host has no %s, which the vm runs\n' "$tool"
		exit 0
	fi
done
if [ -z "${HULL_ESP_LORA_QEMU:-}" ] || [ ! -x "$HULL_ESP_LORA_QEMU" ] ||
	[ ! -x "$(dirname "$HULL_ESP_LORA_QEMU")/qemu-system-riscv32" ]; then
	printf 'ble-board: skipped: no qemu of make esp-qemu-lora, for both chips, named by HULL_ESP_LORA_QEMU\n'
	exit 0
fi
for chip in c3 s3; do
	if ! mp=$(timeout 300 "$hull" esp fetch micropython "esp32$chip" 2> "$dir/fetch.out") || [ ! -f "$mp" ]; then
		printf 'ble-board: skipped: no MicroPython for the ESP32-%s: %s\n' "$chip" "$(cat "$dir/fetch.out")"
		exit 0
	fi
	ln -s "$mp" "$dir/$chip.fw"
done

printf '(machine (backend pc) (hostname "c3") (source "image:./c3.fw") (bluetooth (air "%s")) (place (x 0) (y 0) (tx 0)) (tuning (pc (machine esp32c3) (wifi (air "%s")) (icount 3))))\n' \
	"$air" "$air" > "$dir/c3.conf"
printf '(machine (backend pc) (hostname "s3") (source "image:./s3.fw") (bluetooth (air "%s")) (place (x 10) (y 0) (tx 0)) (tuning (pc (machine esp32s3) (icount 3))))\n' \
	"$air" > "$dir/s3.conf"
printf '(machine (source "dir:/") (backend vm) (mutable overlay) (network none) (hostname "v") (bluetooth (air "%s")) (place (x 5) (y 0) (tx 0)) (command "/bin/sh" "-c" "echo up; until [ -e /tmp/end ]; do sleep 0.5; done"))\n' \
	"$air" > "$dir/v.conf"

# What a board prints of a line typed to it: say.py's LINE PATTERN pairs.
say() { # BOARD SECONDS LINE PATTERN ...
	board=$1
	wait=$2
	shift 2
	timeout 600 python3 -I "$here/board/say.py" "$hull" "$board" "$dir/$board.out" "$wait" "$@"
}
# In the vm, a script of the tools', btmgmt under the terminal it wants.
vm() { # SECONDS SCRIPT
	timeout "$1" "$hull" exec v -- /bin/sh -c \
		'bt() { timeout 40 script -qc "btmgmt $*" /dev/null < /dev/null; }; '"$2" 2>&1 | tr -d '\r'
}
wait_for() { # FILE PATTERN SECONDS
	tries=0
	until grep -aq "$2" "$1" 2> /dev/null; do
		tries=$((tries + 1))
		[ "$tries" -lt $(($3 * 2)) ] || return 1
		sleep 0.5
	done
}

for m in c3 s3 v; do
	(cd / && timeout -k 2 1500 "$hull" run -f "$dir/$m.conf" > "$dir/$m.out" 2>&1) &
	eval "pid_$m=\$!"
done
up=yes
wait_for "$dir/c3.out" '^>>> ' 180 || up="$up, but not the C3"
wait_for "$dir/s3.out" '^>>> ' 180 || up="$up, but not the S3"
wait_for "$dir/v.out" '^up' 300 || up="$up, but not the vm"

# Each board: its controller, its address printed, one service of two
# characteristics, the first readable and the second writable, advertised.
start() { # BOARD NAME
	say "$1" 60 "import bluetooth; b = bluetooth.BLE(); b.active(True); print('address', b.config('mac')[1].hex(':'))" \
		'^address .*' \
		"b.irq(lambda e, d: print('irq', e, [bytes(x) if isinstance(x, memoryview) else x for x in d]))" '^>>>' \
		"U = bluetooth.UUID; ((r, w),) = b.gatts_register_services(((U(0x180f), ((U(0x2a19), 0x12), (U(0x2a1a), 0x08))),)); b.gatts_write(r, b'hello from $2'); b.config(io=3, bond=False, mitm=False, le_secure=True); print('serving', r, w)" \
		'^serving .*' \
		"b.gap_advertise(100000, b'\\x02\\x01\\x06\\x05\\x09hu$1'); print('adver', 'tising')" '^adver tising'
}
started=$(start c3 'the C3'; start s3 'the S3')
c3=$(printf '%s\n' "$started" | sed -n '1s/^address //p' | tr a-f A-F)
s3=$(printf '%s\n' "$started" | sed -n '5s/^address //p')
cases=$((cases + 1))
[ "$up" = yes ] && [ -n "$c3" ] && [ -n "$s3" ] &&
	[ "$(printf '%s\n' "$started" | grep -c '^serving 16 19$')" -eq 2 ] ||
	fail "the boards' controllers did not start, serve and advertise" "up: $up
$started
$(tail -n 20 "$dir/c3.out" "$dir/s3.out" 2>&1)"

scan=$(vm 120 'bt power on; bt find -l; bt add-adv -c -d 090968756c6c2d626c65 1; bt info')
v=$(printf '%s\n' "$scan" | sed -n 's/^.*addr \([0-9A-F:]*\) version.*/\1/p' | head -n 1 | tr A-F a-f)
cases=$((cases + 1))
printf '%s\n' "$scan" | grep -q "dev_found: $c3 type LE Public rssi -61 " && printf '%s\n' "$scan" | grep -qx 'name huc3' ||
	fail "5 m from the C3, the vm's scan did not find it at -61 dBm by its name" "$scan"

# The board's scan, the vm's advert the kernel's, connectable, of its own address.
heard=$(say c3 60 "b.gap_scan(8000, 30000, 30000, True)" 'irq 5 .*hull-ble.*' "" 'irq 6 .*')
cases=$((cases + 1))
printf '%s\n' "$heard" | grep -q "irq 5 .*, 0, -61, .*hull-ble" ||
	fail "the C3's scan did not find the vm at -61 dBm by its name" "$heard"

gatt=$(vm 120 "timeout 50 gatttool -b $c3 --char-read -a 0x10; timeout 50 gatttool -b $c3 --char-write-req -a 0x13 -n 68692e")
wrote=$(say c3 30 "print('written', b.gatts_read(w))" '^written .*')
cases=$((cases + 1))
printf '%s\n' "$gatt" | grep -q 'descriptor: 68 65 6c 6c 6f 20 66 72 6f 6d 20 74 68 65 20 43 33' && [ "$wrote" = "written b'hi.'" ] ||
	fail "the vm did not read and write the C3's characteristics" "$gatt
$wrote"

pair=$(say c3 30 "b.gap_advertise(100000); print('adver', 'tising')" '^adver tising'
	timeout 120 "$hull" exec v -- python3 - pair "$c3" < "$here/ble_pair.py" 2>&1
	vm 90 "hcitool con; timeout 50 gatttool -b $c3 --char-read -a 0x10")
told=$(say c3 30 "" 'irq 28 .*')
cases=$((cases + 1))
printf '%s\n' "$pair" | grep -qx 'paired 0' && printf '%s\n' "$pair" | grep -q "$c3 .*ENCRYPT" &&
	printf '%s\n' "$pair" | grep -q 'descriptor: 68 65 6c 6c 6f' && printf '%s\n' "$told" | grep -Eq 'irq 28 \[[0-9]+, 1, 0, 0, 16\]' ||
	fail "the vm's kernel did not pair with the C3 and read it over the encrypted link" "$pair
$told"

# The C3 the central: its link to the vm, dropped as the vm goes 80 m off.
vm 60 "bt disconnect -t 1 $c3" > "$dir/disconnect.out"
link=$(say c3 60 "b.gap_advertise(None); b.gap_connect(0, bytes.fromhex('$v'.replace(':', '')), 30000)" 'irq [78] .*')
con=$(vm 30 'hcitool con')
"$hull" air "$air" place v 80 0 tx=0 > "$dir/place.out" 2>&1
lost=$(say c3 60 "print('walk', 'ed')" '^walk ed' "" 'walk ed
(.*
)*.*irq 8 .*' | tail -n 1)
gone=$(vm 60 'i=0; while hcitool con | grep -q LE && [ $i -lt 60 ]; do sleep 0.5; i=$((i + 1)); done; hcitool con')
cases=$((cases + 1))
printf '%s\n' "$link" | grep -q 'irq 7 ' && printf '%s\n' "$con" | grep -q "> LE $c3 .*PERIPHERAL" ||
	fail "the C3 did not connect to the vm" "$link
$con"
cases=$((cases + 1))
printf '%s\n' "$lost" | grep -q 'irq 8 ' && ! printf '%s\n' "$gone" | grep -q 'LE ' ||
	fail "the vm 80 m off, the link did not drop on both sides" "$lost
$gone
$(cat "$dir/place.out")"

# Board to board.
boards=$(say c3 60 "b.gap_scan(8000, 30000, 30000, True)" 'irq 5 .*hus3.*' "" 'irq 6 .*' \
	"b.gap_connect(0, bytes.fromhex('$s3'.replace(':', '')), 30000)" 'irq [78] .*')
n=$(printf '%s\n' "$boards" | sed -n 's/.*irq 7 \[\([0-9]*\),.*/\1/p')
boards="$boards
$(say c3 60 "b.gap_pair(${n:-0})" 'irq 28 .*' "b.gattc_read(${n:-0}, 16)" 'irq 15 .*' "b.gap_disconnect(${n:-0})" 'irq 8 .*')"
cases=$((cases + 1))
printf '%s\n' "$boards" | grep -q "irq 5 .*, 0, -70, .*hus3" ||
	fail "the C3's scan did not find the S3, 10 m off, at -70 dBm by its name" "$boards"
cases=$((cases + 1))
printf '%s\n' "$boards" | grep -Eq 'irq 28 \[[0-9]+, 1, 0, 0, 16\]' &&
	printf '%s\n' "$boards" | grep -q "irq 15 .*hello from the S3" && printf '%s\n' "$boards" | grep -q "irq 8 " ||
	fail "the C3 did not connect to the S3, pair, read it over the encrypted link and disconnect" "$boards
$(tail -n 20 "$dir/s3.out")"

# Bonds kept: each board's keys in a dictionary, as MicroPython asks of its
# program. The vm's kernel private, so that it comes under an address made
# of its key, another each time: unknown to the C3 at first, and named by
# its identity once bonded, the encryption from the key kept.
keep='exec("K = {}\ndef i(e, d):\n d = [bytes(x) if isinstance(x, memoryview) else x for x in d]\n if e == 29:\n  t, n, k = d\n  if k is None:\n   q = [v for (a, c), v in K.items() if a == t]\n   return q[n] if n < len(q) else None\n  return K.get((t, k))\n if e == 30:\n  t, k, v = d\n  if v is None: K.pop((t, k), None)\n  else: K[(t, k)] = v\n  return True\n print(\"irq\", e, d)\n")'
"$hull" air "$air" place v 5 0 tx=0 > "$dir/place.out" 2>&1
vm 60 "bt unpair -t 1 $c3; bt power off; bt privacy on; bt bondable on; bt power on" > "$dir/private.out"
bond=$(say c3 60 "$keep" '^>>>' "b.irq(i); b.config(bond=True); b.gap_advertise(100000); print('adver', 'tising')" '^adver tising'
	timeout 120 "$hull" exec v -- python3 - pair "$c3" < "$here/ble_pair.py" 2>&1
	sed -n 's/^.*irq 1 /first as /p' "$dir/c3.out" | tail -n 1
	vm 60 "bt disconnect -t 1 $c3; bt power off; bt power on"
	say c3 60 "print('bon', 'ded', len(K)); b.gap_advertise(100000); print('aga', 'in')" '^aga in'
	vm 90 "timeout 50 gatttool -b $c3 -l medium --char-read -a 0x10; hcitool con")
again=$(sed -n '/^aga in/,$p' "$dir/c3.out")
cases=$((cases + 1))
printf '%s\n' "$bond" | grep -qx 'paired 0' && printf '%s\n' "$bond" | grep -Eq '^first as \[[0-9]+, 1, ' &&
	printf '%s\n' "$bond" | grep -q "$c3 .*ENCRYPT" && printf '%s\n' "$again" | grep -Eq 'irq 1 \[[0-9]+, 0, ' &&
	printf '%s\n' "$again" | grep -Eq 'irq 28 \[[0-9]+, 1, 0, 1, 16\]' ||
	fail "the vm, private and bonded, did not come back to the C3 known and encrypted" "$bond
$again
$(cat "$dir/private.out")"

# And again, bonded: the C3 finds the S3 by its entry in the controller's
# resolving list, and the key kept encrypts the link without a pairing.
met() { # the C3 connected to the S3, the link encrypted, a read, and disconnected
	link=$(say c3 60 "b.gap_connect(0, bytes.fromhex('$s3'.replace(':', '')), 30000)" 'irq [78] .*')
	n=$(printf '%s\n' "$link" | sed -n 's/.*irq 7 \[\([0-9]*\),.*/\1/p')
	n=${n:-0}
	printf '%s\n' "$link"
	say c3 60 "b.gap_pair($n)" 'irq 28 .*' "b.gattc_read($n, 16)" 'irq 15 .*' "b.gap_disconnect($n)" 'irq 8 .*'
}
again=$(say s3 60 "$keep" '^>>>' "b.irq(i); b.config(bond=True); b.gap_advertise(100000); print('adver', 'tising')" '^adver tising'
	met
	say s3 60 "print('kept', len(K)); b.gap_advertise(100000); print('aga', 'in')" '^aga in'
	met)
cases=$((cases + 1))
[ "$(printf '%s\n' "$again" | grep -Ec 'irq 28 \[[0-9]+, 1, 0, 1, 16\]')" -eq 2 ] &&
	[ "$(printf '%s\n' "$again" | grep -c "irq 15 .*hello from the S3")" -eq 2 ] ||
	fail "the C3 did not come back to the S3 it had bonded with" "$again
$(tail -n 20 "$dir/s3.out")"

# The S3 notifying as the C3 begins encryption: its firmware ends the link,
# 0x3d, over data that comes in the midst of that.
busy=$(say s3 60 "b.gap_advertise(100000); print('once', 'more')" '^once more'
	link=$(say c3 60 "b.gap_connect(0, bytes.fromhex('$s3'.replace(':', '')), 30000)" 'irq [78] .*')
	n=$(printf '%s\n' "$link" | sed -n 's/.*irq 7 \[\([0-9]*\),.*/\1/p')
	n=${n:-0}
	printf '%s\n' "$link"
	m=$(grep -a 'irq 1 \[' "$dir/s3.out" | tail -n 1 | sed 's/.*irq 1 \[\([0-9]*\),.*/\1/')
	say s3 60 "import machine; T = machine.Timer(0); T.init(period=50, callback=lambda t: b.gatts_notify(${m:-0}, r, b'tick')); print('tick', 'ing')" '^tick ing'
	say c3 60 "" 'irq 18 .*' "b.gap_pair($n)" 'irq (28|8) .*' "print('aft', 'er')" '^aft er' "" 'aft er
(.*
)*.*irq 18 .*' "b.gattc_read($n, 16)" 'irq 15 .*'
	say s3 60 "T.deinit(); print('sti', 'll')" '^sti ll'
	say c3 60 "b.gap_disconnect($n)" 'irq 8 .*')
cases=$((cases + 1))
printf '%s\n' "$busy" | grep -Eq 'irq 28 \[[0-9]+, 1, 0, 1, 16\]' &&
	printf '%s\n' "$busy" | sed '1,/irq 28/d' | grep -q 'irq 18 ' ||
	fail "the C3 did not encrypt a link on which the S3 went on notifying" "$busy
$(tail -n 20 "$dir/s3.out")"

timeout 30 "$hull" exec v -- touch /tmp/end > /dev/null 2>&1
for m in c3 s3; do
	timeout 60 "$hull" stop "$m" > /dev/null 2>&1
done
wait $pid_v
wait $pid_c3
wait $pid_s3

case $dir in
*/test/ble-board) rm -rf -- "$dir" ;;
esac
printf 'ble-board: %u cases, %u failed\n' "$cases" "$failures"
[ "$failures" -eq 0 ]
