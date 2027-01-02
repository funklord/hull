#!/bin/sh
# board_test.sh -- microcontroller boards as pc machines (project.md
# section 5.0): qemu's Arduino Uno and STM32VLDISCOVERY, an 8051 by
# SDCC's s51 where ucsim_51 is installed, and Espressif's chips on
# Espressif's qemu, each booted from its firmware,
# the image: source, its UART the machine's serial port. The firmware is
# test/board's: "ready" at boot, then each line typed said back as "said
# LINE", through `hull exec -t ID -- console` on a pty. Not part of `make
# check`, which needs no compiler for a board: `make check-board` runs it.
#
# Its arguments are build/hull, the AVR firmware, the STM32 one and the
# 8051 one, any of the three "" where its compiler is not installed, then
# any number of ESP32 flash images, each named for its chip. Each
# machine runs under `timeout`, each console session too, and every wait
# is a bounded count; everything is under $BUILD_DIR/test/board, removed
# at the start.

set -u

hull=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
dir=${BUILD_DIR:?}/test/board
case $dir in
*/test/board) ;;
*) printf 'board: refusing to clear %s\n' "$dir"; exit 1 ;;
esac
rm -rf "$dir"
mkdir -p "$dir/run"
chmod 700 "$dir/run"
root=$(cd "$dir" && pwd)
XDG_RUNTIME_DIR=$root/run
XDG_DATA_HOME=$root/data
XDG_CACHE_HOME=$root/cache
HULL_CORE_IDLE=1
export XDG_RUNTIME_DIR XDG_DATA_HOME XDG_CACHE_HOME HULL_CORE_IDLE
cases=0
failures=0

fail() {
	failures=$((failures + 1))
	printf 'FAIL: %s\n' "$1"
	printf '%s\n' "$2" | sed 's/^/    /'
}

# A chip's PWM and its remote control, by mp_pulses.py: machine, chip, a free
# pin with another after it, and what to call it.
sends_pulses() {
	sent=$(XDG_RUNTIME_DIR=$root/run-lora timeout 150 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_pulses.py" "$hull" "$1" "$root/$1.out" "$2" "$3" 2>&1)
	cases=$((cases + 7))
	printf '%s\n' "$sent" | grep -qx "pwm $3=pwm right" || fail "$4's PWM is not at the rate and duty it was set to" "$sent"
	printf '%s\n' "$sent" | grep -qx 'fade right' || fail "$4's PWM does not fade as long and as far as it was told" "$sent"
	{ printf '%s\n' "$sent" | grep -Eqx 'remote carrier 38004\.8 33\.0 1 1:9000000 0:4500000 1:560000 0:560000' &&
		printf '%s\n' "$sent" | grep -Eqx "round carrier 38004\.8 33\.0 1 1:50000 0:150000 loop $(($3 + 1))=rmt sending" &&
		printf '%s\n' "$sent" | grep -qx "idle $(($3 + 1))=rmt 0"; } ||
		fail "$4's infrared frame is not what it was given, or does not go round until told" "$sent"
	printf '%s\n' "$sent" | grep -qx 'lights right' || fail "$4 does not send 150 lights their colours" "$sent"
	printf '%s\n' "$sent" | grep -qx 'pulls right' || fail "$4's pins do not rest where they are pulled" "$sent"
	printf '%s\n' "$sent" | grep -qx 'heard right' || fail "$4's RMT does not hear what its pin is sent" "$sent"
	printf '%s\n' "$sent" | grep -qx 'edges right' || fail "$4's pin does not interrupt at each edge it is sent" "$sent"
	cases=$((cases + 1))
	printf '%s\n' "$sent" | grep -qx 'clock right' || fail "$4's pin does not get a clock, or not until it is stopped" "$sent"
	if [ "$2" = esp32 ]; then
		cases=$((cases + 1))
		printf '%s\n' "$sent" | grep -qx 'dac right' || fail "$4's DAC is not read at the level it was given" "$sent"
	fi
	answers_i2c "$1" "$2" registers "$4"
}

# An ESP as a device on another's I2C bus, by mp_target.py: machine, chip, whose
# driver (registers, or ESP-IDF's in MicroPython's I2CTarget), what to call it.
answers_i2c() {
	sent=$(XDG_RUNTIME_DIR=$root/run-lora timeout 150 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_target.py" "$hull" "$1" "$root/$1.out" "$2" 2>&1)
	cases=$((cases + 3))
	{ printf '%s\n' "$sent" | grep -qx "by $3 target ready" && printf '%s\n' "$sent" | grep -Eqx 'read  ?636465'; } ||
		fail "$4 is not read by a master, by $3" "$sent"
	printf '%s\n' "$sent" | grep -qx "memory b'aU\\\\xaadefgh'" || fail "$4 does not take what a master writes, by $3" "$sent"
	printf '%s\n' "$sent" | grep -q '^elsewhere hull: no device answers' || fail "$4 answers at an address not its own" "$sent"
	[ "$2" = esp32 ] && return 0
	cases=$((cases + 1))
	printf '%s\n' "$sent" | grep -qx 'again 666768' || fail "$4 does not hold the clock until it has what a start again reads" "$sent"
}

# of_today MACHINE CHIP IMAGE SHA256 PAD: MicroPython 1.30, ESP-IDF 5.5.6, on a
# board with no network. hull failed it in four ways: a C6's reads of the flash
# came a byte late, 28 address bits and half the mode byte in the dummy cycles,
# so that it found its filesystem corrupt; an ESP32 and a C3 read their clock
# gates back as off, over which a UART would not tell its rate; and with no
# network they had no radio, so that turning WiFi on hung a C3 and threw an
# ESP32, where a C6 and an S3 found nobody.
of_today() {
	now=${BUILD_DIR:?}/test/board-data/$3-20261231-v1.30.0.bin
	name=now$2
	[ -f "$now" ] || curl -fsS -m 200 -o "$now.part" \
		"https://micropython.org/resources/firmware/$3-20261231-v1.30.0.bin" &&
		mv "$now.part" "$now" 2> /dev/null
	if ! printf '%s  %s\n' "$4" "$now" | sha256sum -c --quiet > /dev/null 2>&1; then
		printf 'board: no MicroPython 1.30 tried on an %s: not fetched\n' "$2"
		return 0
	fi
	python3 -I -c '
import sys
d = b"\xff" * int(sys.argv[3]) + open(sys.argv[1], "rb").read()
open(sys.argv[2], "wb").write(d + b"\xff" * (4 * 1024 * 1024 - len(d)))' "$now" "$root/$name.fw" "$5"
	printf '(machine (backend pc) (hostname "%s") (source "image:./%s.fw") (tuning (pc (machine %s) (icount 3))))\n' \
		"$name" "$name" "$1" > "$root/$name.conf"
	(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
		exec timeout -k 2 400 "$hull" run -f "$root/$name.conf" > "$root/$name.out" 2>&1) &
	runner=$!
	tries=0
	until grep -aq 'MicroPython v\|corrupted' "$root/$name.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
	cases=$((cases + 1))
	if grep -aq 'MicroPython v' "$root/$name.out"; then
		sleep 1
		cases=$((cases + 2))
		today=$(XDG_RUNTIME_DIR=$root/run-lora timeout 60 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/say.py" "$hull" "$name" "$root/$name.out" 40 \
			"from machine import UART; print('uart', UART(1, 9600, tx=4, rx=5))" '^uart UART\(1, baudrate=96' 2>&1)
		case $today in uart*) ;; *) false ;; esac || fail "a UART of an $2 does not tell its rate to MicroPython 1.30" "$(tail -n 8 "$root/$name.out")"
		today=$(XDG_RUNTIME_DIR=$root/run-lora timeout 120 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/say.py" "$hull" "$name" "$root/$name.out" 90 \
			"import network; w = network.WLAN(network.STA_IF); w.active(True); print('scan', w.scan())" '^scan \[\]' 2>&1)
		[ "$today" = 'scan []' ] || fail "an $2 with no network does not turn its WiFi on and find nobody" "$(tail -n 8 "$root/$name.out")"
		[ "$2" = esp32 ] || answers_i2c "$name" "$2" ESP-IDF "an $2 of MicroPython 1.30"
		if [ "$2" != esp32c3 ]; then
			today=$(XDG_RUNTIME_DIR=$root/run-lora timeout 200 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_count.py" "$hull" "$name" "$root/$name.out" 2>&1)
			cases=$((cases + 1))
			[ "$today" = 'encoder 0 12 8
signal 7 4 4
limit (5, [2, 16, 2, 16])
pwm right' ] || fail "an $2's pulse counter does not count as it should" "$today"
		fi
	else
		fail "MicroPython 1.30 does not start on an $2" "$(tail -n 5 "$root/$name.out")"
	fi
	XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop "$name" > /dev/null 2>&1
	wait "$runner"
}

# A chip's I2S by mp_sound.py, and what else it tells of itself: machine, chip,
# three free pins, and what to call it. Its conf names NAME.wav and heard.wav.
plays_and_hears() {
	sent=$(XDG_RUNTIME_DIR=$root/run-lora timeout 200 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_sound.py" "$hull" "$1" "$root/$1.out" "$2" "$root/$1.wav" "$3" "$4" "$5" 2>&1)
	case $2 in
	esp32c6) rate=48076.923 bits=3076923.077 slot=32 after="sent" ;;
	*)       rate=16000.000 bits=512000.000 slot=16 after="received" ;;
	esac
	cases=$((cases + 5))
	{ printf '%s\n' "$sent" | grep -qx 'timer right' && printf '%s\n' "$sent" | grep -q '^uart right'; } ||
		fail "$6's timer and its UART are at the rates they were set to" "$sent"
	if [ "$2" = esp32 ]; then
		cases=$((cases + 1))
		printf '%s\n' "$sent" | grep -qx 'radio clock right' || fail "$6's radio keeps the time its beacons go by" "$sent"
	fi
	{ printf '%s\n' "$sent" | grep -Eqx 'number 525400[0-9a-f]{6}' && { [ "$2" = esp32 ] || printf '%s\n' "$sent" | grep -qx 'temperature 25'; }; } ||
		fail "$6 without a network has a number of its own, and 25 degrees" "$sent"
	case $2 in
	esp32 | esp32s3)
		cases=$((cases + 2))
		printf '%s\n' "$sent" | grep -qx 'touch right' || fail "$6's touch pad feels a finger by \`touch 4 on\`" "$sent"
		printf '%s\n' "$sent" | grep -qx "slot ('no card', True)" || fail "$6 finds its empty card slot empty" "$sent" ;;
	esac
	printf '%s\n' "$sent" | grep -qx 'played right' || fail "$6's I2S is heard in (speaker FILE) as it was sent" "$sent"
	printf '%s\n' "$sent" | grep -qx 'heard right' || fail "$6's I2S hears (microphone FILE)" "$sent"
	{ printf '%s\n' "$sent" | grep -q "^i2s0 sends $rate Hz, 2 slots of $slot bits, 16 of them used, philips, clock on $3, select on $4, data on $5; .*, 0 dry; .*/$1.wav\$" &&
		printf '%s\n' "$sent" | grep -qx "pins $3=i2s clock $bits $4=i2s select $rate $5=i2s data" &&
		printf '%s\n' "$sent" | grep -qx "after i2s0 $after $rate Hz"; } ||
		fail "\`sound\` and \`pin N\` tell what $6's I2S does" "$sent"
}

# sar_offsets CHIP SAID: what test/board/mp_sar.py said of a C3's, C6's or
# S3's SARs with an offset for each attenuation, ADC1's 40, 60, 80 and 100
# steps and ADC2's 30, 50, 70 and 90: ESP-IDF's search at each finds its
# own, a conversion grounded reads it whatever a pad is at, and the C3's
# padless ADC2 channel 9 floats, where hull once read it as input 2.9.
sar_offsets() {
	cases=$((cases + 2))
	printf '%s\n' "$2" | grep -qx 'atten is 1234 40 1234 60 1234 80 1234 100' ||
		fail "an ESP32-$1's ADC1 is calibrated at each attenuation for its own offset" "$2"
	{ printf '%s\n' "$2" | grep -qx 'ground 1 is 40 60 80 100' && printf '%s\n' "$2" | grep -qx 'open 1 is 2088 2108 2128 2148'; } ||
		fail "an ESP32-$1's ADC1 reads its offset grounded, and floats open" "$2"
	[ "$1" = c6 ] && return 0
	cases=$((cases + 1))
	{ printf '%s\n' "$2" | grep -qx 'ground 2 is 30 50 70 90' && printf '%s\n' "$2" | grep -qx 'open 2 is 2078 2098 2118 2138'; } ||
		fail "an ESP32-$1's ADC2 reads its offset grounded, and its padless channel floats open" "$2"
}

# board NAME MACHINE FIRMWARE [SPEC]: the board run, SPEC's forms added, a line typed into its
# console, its answer and its boot read back, the machine stopped.
board() {
	name=$1
	machine=$2
	firmware=$3
	cp "$firmware" "$root/$name.fw"
	printf '(machine (source "image:%s.fw") (backend pc) (hostname "%s") %s(tuning (pc (machine %s))))\n' \
		"$name" "$name" "${4:-}" "$machine" > "$root/$name.conf"
	(cd "$root" && exec timeout -k 2 60 "$hull" run -f "$root/$name.conf" > "$root/$name.out" 2>&1) &
	runner=$!
	tries=0
	until grep -q '^ready' "$root/$name.out" 2> /dev/null || [ "$tries" -ge 60 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
	said=$(timeout 20 python3 -I - "$hull" "$name" <<'PY'
import os, pty, select, subprocess, sys, time
primary, secondary = pty.openpty()
child = subprocess.Popen([sys.argv[1], "exec", "-t", sys.argv[2], "--", "console"],
                         stdin=secondary, stdout=secondary, stderr=secondary)
os.close(secondary)
time.sleep(1)
for byte in b"hello board\r":
	os.write(primary, bytes([byte]))
	time.sleep(0.01)
got = b""
end = time.monotonic() + 5
while b"said hello board" not in got and time.monotonic() < end:
	ready, _, _ = select.select([primary], [], [], 0.2)
	if ready:
		try:
			got += os.read(primary, 4096)
		except OSError:
			break
child.kill()
child.wait()
sys.stdout.write(got.decode(errors="replace"))
PY
)
	timeout 30 "$hull" stop "$name" > /dev/null 2>&1
	wait "$runner"
	cases=$((cases + 1))
	grep -q '^ready' "$root/$name.out" ||
		fail "the $machine board did not boot its firmware" "$(cat "$root/$name.out")"
	cases=$((cases + 1))
	! grep -q 'warning: global' "$root/$name.out" ||
		fail "the $machine board's emulator is given a setting of a part it has not" "$(grep 'warning: global' "$root/$name.out")"
	cases=$((cases + 1))
	printf '%s\n' "$said" | grep -q 'said hello board' ||
		fail "the $machine board's console did not answer a line typed" "$said
$(cat "$root/$name.out")"
}

# cached NAME MACHINE FIRMWARE CHIP: MicroPython on a C3, C6 or S3, its flash
# cache stale until its lines are invalidated, and shut while the flash is busy.
cached() {
	printf '(machine (backend pc) (hostname "%s") (source "image:./%s") (tuning (pc (machine %s) (slow_clock 80))))\n' \
		"$1" "$3" "$2" > "$root/$1.conf"
	(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
		exec timeout -k 2 150 "$hull" run -f "$root/$1.conf" > "$root/$1.out" 2>&1) &
	runner=$!
	tries=0
	until grep -aq 'MicroPython v' "$root/$1.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
	sleep 1
	said=$(XDG_RUNTIME_DIR=$root/run-lora timeout 100 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_cache.py" "$hull" "$1" "$root/$1.out" "$4" 2>&1)
	XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop "$1" > /dev/null 2>&1
	wait "$runner"
	cases=$((cases + 3))
	[ "$4" = c6 ] || {
		cases=$((cases + 1))
		printf '%s\n' "$said" | grep -Eqx 'bus (1.0|0.99|1.01) (0.5|0.49|0.51) (0.25|0.24|0.26)' ||
			fail "the $4's timers do not count by the bus clock its firmware set" "$said"
	}
	printf '%s\n' "$said" | grep -Eqx 'slow (108[6-9]|109[01])00 108800' ||
		fail "the $4's slow clock at 80 percent, and its calibration" "$said"
	printf '%s\n' "$said" | grep -qx 'cache 0x11111111 0x11111111 0x22222222 0x33333333' ||
		fail "the $4's cache does not show what was written once invalidated, and not before" "$said"
	printf '%s\n' "$said" | grep -qx 'erase reset' ||
		fail "the $4 ran on out of a flash that was erasing" "$said"
}

# encrypted NAME MACHINE FIRMWARE CHIP: MicroPython on an ESP32, C3, C6 or S3 of an
# encrypted flash and the key in its eFuses, by Espressif's scheme worked in
# Python: it starts, reads what it writes, and the flash holds that encrypted.
# Then with two bits of SPI_BOOT_CRYPT_CNT set, which is off, a flash as it is.
encrypted() {
	tool=$(cd "$(dirname "$0")" && pwd)/board/mp_encrypted.py
	for bits in 1 2; do
		if ! python3 -I "$tool" make "$4" "$root/$3" "$root/$1.flash" "$root/$1.efuse" "$bits"; then
			printf 'board: no cryptography module for python3: an encrypted flash not tried\n'
			return
		fi
		printf '(machine (backend pc) (hostname "%s") (mutable direct) (source "image:./%s.flash") (tuning (pc (machine %s) (efuse "%s.efuse"))))\n' \
			"$1" "$1" "$2" "$1" > "$root/$1.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 200 "$hull" run -f "$root/$1.conf" > "$root/$1.out" 2>&1) &
		runner=$!
		tries=0
		until grep -aq 'MicroPython v' "$root/$1.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 1
		said=$(XDG_RUNTIME_DIR=$root/run-lora timeout 130 python3 -I "$tool" run "$hull" "$1" "$root/$1.out" "$4" "$root/$3" 2>&1)
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop "$1" > /dev/null 2>&1
		wait "$runner"
		said="$said $(python3 -I "$tool" look "$root/$1.flash" "$4" 2>&1)"
		cases=$((cases + 1))
		drop=True
		[ "$4" != esp32 ] || drop=-
		want="encrypted True reads True True $drop holds encrypted"
		[ "$bits" = 1 ] || want="encrypted False reads True True $drop holds plain"
		[ "$(printf '%s' "$said" | tr '\n' ' ')" = "$want" ] ||
			fail "the $4 with $bits of its flash encryption's bits set" "$said
$(tail -5 "$root/$1.out")"
	done
}

# signed IMAGE: an ESP32's secure boot v2, its ROM's own: MicroPython's
# IMAGE, from the bootloader's place, its bootloader signed by the key
# whose digest BLOCK2 holds, starts; signed by another, or not at all, the
# ROM refuses it; with ABS_DONE_1 not burned, the other's starts too.
signed() {
	mkdir -p "$root/sb"
	if ! timeout 300 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_signed.py" make "$1" "$root/sb"; then
		printf 'board: no espsecure: secure boot v2 not tried\n'
		return
	fi
	said=""
	for board in good wrong plain off; do
		printf '(machine (backend pc) (hostname "sb%s") (mutable direct) (source "image:./%s.flash") (tuning (pc (machine esp32-devkitc) (efuse "%s.efuse"))))\n' \
			"$board" "$board" "$board" > "$root/sb/$board.conf"
		(cd "$root/sb" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 90 "$hull" run -f "$root/sb/$board.conf" > "$root/sb/$board.out" 2>&1) &
		runner=$!
		tries=0
		until grep -aq 'MicroPython v\|verification failed' "$root/sb/$board.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop "sb$board" > /dev/null 2>&1
		wait "$runner"
		if grep -aq 'MicroPython v' "$root/sb/$board.out"; then
			said="$said $board started"
		elif grep -aq 'verification failed' "$root/sb/$board.out"; then
			said="$said $board refused"
		else
			said="$said $board neither"
		fi
	done
	cases=$((cases + 1))
	[ "$said" = " good started wrong refused plain refused off started" ] ||
		fail "an ESP32's secure boot v2: a bootloader signed by its key alone starts" "$said
$(tail -5 "$root/sb/wrong.out")"
	rm -rf -- "${root:?}/sb"
}

# renews NAME MACHINE FIRMWARE: MicroPython on a WPA2 network whose group's key
# is another every 3 seconds, which its driver takes, twice, and is on still:
# no broadcast lost, which on a C3 is its MAC's CCMP finding no key for it.
renews() {
	printf '(machine (backend pc) (hostname "%s") (network nat) (source "image:./%s") (tuning (pc (machine %s) (wifi (ssid "hullnet") (password "a password") (rekey 3)))))\n' \
		"$1" "$3" "$2" > "$root/$1.conf"
	(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
		exec timeout -k 2 150 "$hull" run -f "$root/$1.conf" > "$root/$1.out" 2>&1) &
	runner=$!
	tries=0
	until grep -aq 'MicroPython v' "$root/$1.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
	sleep 1
	said=$(XDG_RUNTIME_DIR=$root/run-lora timeout 400 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_wifi.py" "$hull" "$1" hullnet "a password" 2>&1)
	tries=0
	until [ "$(grep -ac "the group's key is renewed" "$root/$1.out")" -ge 2 ] || [ "$tries" -ge 60 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
	XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop "$1" > /dev/null 2>&1
	wait "$runner"
	cases=$((cases + 1))
	{ printf '%s\n' "$said" | grep -q '^wifi True 10\.0\.2\.15' &&
	  [ "$(grep -ac "the group's key is renewed" "$root/$1.out")" -ge 2 ] &&
	  ! grep -aq 'is put off\|a broadcast is lost\|CCMP: .* dropped' "$root/$1.out"; } ||
		fail "the $2 does not take the group's new key" "$said
$(grep -a WPA2 "$root/$1.out")"
}

# stops NAME MACHINE FIRMWARE LINE: how long `hull stop` takes of a board told
# to stop by byte 4 and waited 6 s for to say LINE, in ms.
stops() {
	cp "$3" "$root/$1.fw"
	printf '(machine (source "image:%s.fw") (backend pc) (hostname "%s") (tuning (pc (machine %s) (stop (byte 4) (says "%s")))))\n' \
		"$1" "$1" "$2" "$4" > "$root/$1.conf"
	(cd "$root" && exec timeout -k 2 60 "$hull" run -f "$root/$1.conf" > "$root/$1.out" 2>&1) &
	runner=$!
	tries=0
	until grep -q '^ready' "$root/$1.out" 2> /dev/null || [ "$tries" -ge 60 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
	began=$(date +%s%N)
	timeout 30 "$hull" stop --timeout 6 "$1" > /dev/null 2>&1
	took=$((($(date +%s%N) - began) / 1000000))
	wait "$runner"
}

# timers MACHINE CHIP CLOCK: an STM32's timers, its clocks, CLOCK what the core
# runs from, and its watchdog, which starts it again and says so. Under
# (icount 3), the board's own time: on the host's, at load 120, the core
# stood while the timers ran on, and one read 202 of another's 200.
timers() {
	cp "${FLASH_FW:?}/timer_$2.elf" "$root/timer-$2.fw"
	printf '(machine (source "image:./timer-%s.fw") (backend pc) (hostname "timer%s") (tuning (pc (machine %s) (icount 3))))\n' "$2" "$2" "$1" > "$root/timer-$2.conf"
	(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
		exec timeout -k 2 240 "$hull" run -f "$root/timer-$2.conf" > "$root/timer-$2.out" 2>&1) &
	runner=$!
	tries=0
	until grep -aq 'cause 00000010' "$root/timer-$2.out" 2> /dev/null || [ "$tries" -ge 400 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
	XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop "timer$2" > /dev/null 2>&1
	wait "$runner"
	cases=$((cases + 1))
	said=$(tr -d '\r' < "$root/timer-$2.out")
	for line in 'cause 00000000' "clock 0000000$3" 'still 00000000' 'ratio 000000c8' 'updates 00000064' 'compare 00000001' \
		'single 00000010' 'bite 0000012c' 'cause 00000010'; do
		# At the end of a line: the watchdog's reset may cut the one before.
		printf '%s\n' "$said" | grep -q "$line\$" || { fail "the $1's timers and watchdog: no \`$line'" "$said"; break; }
	done
}

# f1_i2c: an STM32F100's I2C1 and I2C2 as masters, its GPIO and AFIO
# (test/board/i2c_f1.c): an AT24C256 and a DS1338 on I2C1 written and read,
# with each of a read's endings, nobody at 0x23, the interrupts' pending bits,
# SWRST, the lines read as GPIO, I2C1 remapped, and a TMP105 on I2C2.
f1_i2c() {
	cp "${FLASH_FW:?}/i2c_f1.elf" "$root/i2c-f1.fw"
	printf '(machine (source "image:./i2c-f1.fw") (backend pc) (hostname "i2cf1") (tuning (pc (machine stm32vldiscovery) (i2c (device (type at24c256)) (device (type ds1338)) (device (type tmp105) (bus "i2c2"))))))\n' > "$root/i2c-f1.conf"
	(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
		exec timeout -k 2 90 "$hull" run -f "$root/i2c-f1.conf" > "$root/i2c-f1.out" 2>&1) &
	runner=$!
	tries=0
	until grep -aq '^done ' "$root/i2c-f1.out" 2> /dev/null || [ "$tries" -ge 100 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
	# The TMP105 at the room's 21 degrees, read as the first thing asked of
	# the monitor, which once went unnegotiated and read nothing.
	cases=$((cases + 1))
	read=$(XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" exec i2cf1 -- i2c tmp105 2>&1)
	[ "$read" = 'temperature 21.00 C' ] || fail "the F100's TMP105 read by \`i2c tmp105'" "$read"
	XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop i2cf1 > /dev/null 2>&1
	wait "$runner"
	cases=$((cases + 1))
	said=$(tr -d '\r' < "$root/i2c-f1.out")
	for line in 'idle 00000000' 'lines 0000c080' 'remap 00000002' 'moved 00000300' 'eeprom deadbeef' 'one 000000ad' \
		'two 0000adbe' 'clock 00004512' 'ram 00005aa5' 'nack 00000400' 'after 00000000' 'event 00000011' \
		'reset 00000000' 'i2c2 00001500' 'done 00000000'; do
		printf '%s\n' "$said" | grep -q "$line\$" || { fail "the F100's I2C: no \`$line'" "$said"; break; }
	done
}

# blue_pill: what a Blue Pill's STM32F103C8 has past the F100
# (test/board/bluepill.c): its size, its clocks at 72 MHz, TIM1, the ADC and
# its inputs set from here, PA0's edges by the EXTI, and its CAN controller,
# which answers `hull can' with the identifier one higher.
blue_pill() {
	cp "${FLASH_FW:?}/bluepill.elf" "$root/pill.fw"
	printf '(machine (source "image:./pill.fw") (backend pc) (hostname "pill") (tuning (pc (machine bluepill) (can "pill") (icount 3))))\n' > "$root/pill.conf"
	(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
		exec timeout -k 2 200 "$hull" run -f "$root/pill.conf" > "$root/pill.out" 2>&1) &
	runner=$!
	# pilled WORDS: the command's answer, kept in $said.
	pilled() {
		said="$said
$* -> $(XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" exec pill -- "$@" < /dev/null 2>&1)"
	}
	# told LINE COUNT: the firmware says LINE, so many times by now.
	told() {
		tries=0
		until [ "$(tr -d '\r' < "$root/pill.out" | grep -acx "$1")" -ge "${2:-1}" ]; do
			tries=$((tries + 1))
			if [ "$tries" -ge 120 ]; then
				lacks="$lacks no \`$1' ${2:-1} times;"
				return 1
			fi
			sleep 0.25
		done
	}
	said= lacks=
	for line in 'size 00000040' 'ram 5aa55aa5' 'sws 00000002' 'slow 000000c8' 'ticks 00000032' 'cal 00000004' \
		'heat 00000704' 'ref 000005d1' 'scan 00000000' 'ready 00000000' 'adc 00000000'; do
		told "$line" || break
	done
	pilled pin PA0
	pilled pin PA0 0
	told 'pin 00000000'
	pilled pin PA0
	pilled pin PA0 off
	told 'pin 00000001'
	pilled pin PC13 2
	pilled adc 1 1234
	told 'adc 000004d2'
	pilled adc 18 1
	pilled can
	heard=$({ printf '120#DEADBEEF\n'; sleep 3; } | XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" can pill 2>&1)
	XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop pill > /dev/null 2>&1
	wait "$runner"
	cases=$((cases + 3))
	[ -z "$lacks" ] || fail "a Blue Pill's clocks, TIM1, ADC and EXTI:$lacks" "$(cat "$root/pill.out")"
	for line in 'pin PA0 -> PA0=1' 'pin PA0 0 -> ' 'pin PA0 -> PA0=0' 'pin PA0 off -> ' 'adc 1 1234 -> ' \
		'pin PC13 2 -> .*X a port A to E' 'adc 18 1 -> .*0 to 17' 'can -> active 500000 bit/s'; do
		printf '%s\n' "$said" | grep -q "^$line" || { fail "a Blue Pill's \`pin', \`adc' and \`can': no \`$line'" "$said"; break; }
	done
	printf '%s\n' "$heard" | grep -q '121#DEADBEEF' || fail "a Blue Pill's answer on its CAN bus" "$heard"
}

# stm32_io MACHINE CHIP PIN: an STM32's timers capturing and counting what is
# played to its pins, TIM3's on PIN, its I2C1 as the device 0x42 of a master
# here, and its DAC, whose level that master sets (test/board/io_stm32.c).
stm32_io() {
	cp "${FLASH_FW:?}/io_$2.elf" "$root/io-$2.fw"
	printf '(machine (source "image:./io-%s.fw") (backend pc) (hostname "io%s") (tuning (pc (machine %s) (icount 5))))\n' "$2" "$2" "$1" > "$root/io-$2.conf"
	(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
		exec timeout -k 2 200 "$hull" run -f "$root/io-$2.conf" > "$root/io-$2.out" 2>&1) &
	runner=$!
	io_host=io$2 io_out=$root/io-$2.out said= lacks=
	io_asks() {
		said="$said
$* -> $(XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" exec "$io_host" -- "$@" < /dev/null 2>&1)"
	}
	io_tells() {
		tries=0
		until tr -d '\r' < "$io_out" | grep -aqx "$1"; do
			tries=$((tries + 1))
			if [ "$tries" -ge 120 ]; then
				lacks="$lacks no \`$1';"
				return 1
			fi
			sleep 0.25
		done
	}
	io_tells 'off 00000000' && io_tells 'held 00000000' && io_tells 'ready 00000000'
	io_asks dac
	io_asks pulses "$3" clock 1000 25
	io_tells 'period 000003e8'
	io_tells 'high 000000fa'
	io_asks pulses "$3" clock 20000 40
	io_tells 'period 00000032'
	io_tells 'high 00000014'
	io_asks pulses "$3" clock off
	io_asks i2c 0x42 w03 r4
	io_asks i2c 0x42 w0501aa
	io_asks i2c 0x42 w04 r4
	io_asks pulses PA0 send 0:50000 1:50000 0:50000 1:50000 0:50000 1:50000 0:50000
	sleep 0.5
	io_asks i2c 0x42 w0e0123
	io_tells 'asked 00000002'
	io_tells 'counted 00000003'
	io_asks dac PA4
	io_asks i2c 0x43 r1
	io_asks dac PA6
	XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop "$io_host" > /dev/null 2>&1
	wait "$runner"
	cases=$((cases + 2))
	[ -z "$lacks" ] || fail "the $1's captures, its I2C as a device and its DAC:$lacks" "$(cat "$io_out")"
	for line in 'dac -> PA4=2048 PA5=1024' "pulses $3 clock 1000 25 -> " 'i2c 0x42 w03 r4 -> a3a4a5a6' \
		'i2c 0x42 w0501aa -> ' 'i2c 0x42 w04 r4 -> a401aaa7' 'dac PA4 -> PA4=291' \
		'i2c 0x43 r1 -> hull: no device answers at that address' 'dac PA6 -> hull: `dac'; do
		case $said in
		*"
$line"*) ;;
		*)
			fail "what the $1's pins, I2C and DAC are told and say: no \`$line'" "$said"
			break
			;;
		esac
	done
}

# uno_io ELF: an Uno's I2C as a master and as a device, its converter, and
# its pins played to from here (test/board/io_avr.c): a memory written and
# read back, an input's level in mV, a pin change and INT1 that wake it, T0
# counting a clock, and ICP1's period and width of one.
uno_io() {
	cp "$1" "$root/uno-io.fw"
	printf '(machine (source "image:./uno-io.fw") (backend pc) (hostname "unoio") (tuning (pc (machine arduino-uno) (icount 6) (i2c (device (type at24c256)) (device (type sht31))))))\n' > "$root/uno-io.conf"
	(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
		exec timeout -k 2 200 "$hull" run -f "$root/uno-io.conf" > "$root/uno-io.out" 2>&1) &
	runner=$!
	# asks WORDS: the command's answer, kept in $said.
	asks() {
		said="$said
$* -> $(XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" exec unoio -- "$@" < /dev/null 2>&1)"
	}
	# tells PATTERN: a whole line of the firmware's, within half a minute.
	tells() {
		tries=0
		until tr -d '\r' < "$root/uno-io.out" | grep -Eaqx "$1"; do
			tries=$((tries + 1))
			if [ "$tries" -ge 120 ]; then
				lacks="$lacks no \`$1';"
				return 1
			fi
			sleep 0.25
		done
	}
	said= lacks=
	tells 'memory 18 cafe' && tells 'nobody 20' && tells 'bandgap 225' && tells ready
	asks pin 9
	asks pin 9 0
	tells 'pb1 1'
	asks pin PB1
	asks pin 9 off
	asks adc A0 2500mV
	asks pulses 4 send 0:50000 1:50000 0:50000 1:50000 0:50000 1:50000 0:50000
	sleep 0.5
	asks pin 3 0
	tells 'int1 1 counted 3 a0 512'
	asks pulses 8 clock 1000 25
	tells 'period 1000 high 250'
	asks pulses 8 clock 200
	tells 'period 5000 high 2500'
	asks pulses 8 clock off
	asks i2c 0x42 w03 r4
	asks i2c 0x42 w0501aa
	asks i2c 0x42 w04 r4
	tells 'asked 2'
	asks i2c 0x43 r1
	asks i2c sht31
	asks pin 20
	asks pin 13 1
	asks adc A6 1
	XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop unoio > /dev/null 2>&1
	wait "$runner"
	cases=$((cases + 2))
	[ -z "$lacks" ] || fail "an Uno's I2C, converter, interrupts and capture:$lacks" "$(cat "$root/uno-io.out")"
	for line in 'pin 9 -> PB1=1' 'pin 9 0 -> ' 'pin PB1 -> PB1=0' 'pin 9 off -> ' 'adc A0 2500mV -> ' \
		'pin 3 0 -> ' 'i2c 0x42 w03 r4 -> a3a4a5a6' 'i2c 0x42 w0501aa -> ' 'i2c 0x42 w04 r4 -> a401aaa7' \
		'i2c 0x43 r1 -> hull: no device answers at that address' 'i2c sht31 -> temperature 21.00 C' \
		'pin 20 -> hull: `pin PIN 0' 'pin 13 1 -> ' 'adc A6 1 -> hull: `adc A0 LEVEL'; do
		case $said in
		*"
$line"*) ;;
		*)
			fail "what an Uno's pins, converter and I2C are told and say: no \`$line'" "$said"
			break
			;;
		esac
	done
}

# strict_card: an SD card on a Blue Pill's SPI1, spoken to as a careful driver
# never does (test/board/card.c): a 4 GB one of zeros with a bad block, and one
# of 64 MB that is a file here, the power going half way through a block.
strict_card() {
	cp "${FLASH_FW:?}/card.elf" "$root/card.fw"
	truncate -s 64M "$root/cut.img"
	printf '(machine (source "image:./card.fw") (backend pc) (hostname "carded") (tuning (pc (machine bluepill) (icount 3) (spi (device (type sd_card) (bus spi1) (select PA4) (size "4G") (bad 7))))))\n' > "$root/carded.conf"
	printf '(machine (source "image:./card.fw") (backend pc) (mutable direct) (hostname "carded") (tuning (pc (machine bluepill) (icount 3) (spi (device (type sd_card) (name slot) (bus spi1) (select PA4) (image "./cut.img") (bad 7) (power_cut 4))))))\n' > "$root/cardcut.conf"
	for run in carded cardcut; do
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 200 "$hull" run -f "$root/$run.conf" > "$root/$run.out" 2>&1) &
		runner=$!
		tries=0
		until grep -aq '^done' "$root/$run.out" 2> /dev/null || [ "$tries" -ge 240 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		card=sd_card
		[ "$run" = carded ] || card=slot
		said=$(XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" exec carded -- spi "$card" < /dev/null 2>&1)
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop carded > /dev/null 2>&1
		wait "$runner"
		cases=$((cases + 1))
		heard=$(tr -d '\r' < "$root/$run.out" | grep -a '^[a-z0-9]* [0-9a-f]\{8\}$')
		if [ "$run" = carded ]; then
			[ "$heard" = 'boot 00000000
modf 00200000
over 00000043
early 000000ff
crc 0000ff01
idle 00000005
hcs 00000001
v2 000001aa
ocr c0ff8000
size 00800000
check 00000008
torn 00000002
write 00000b05
many 00000003
back 00000003
bad 0400100d
past 00000040
clear 00000000
done 00000000' ] && printf '%s\n' "$said" | grep -qx 'card sdhc 8388608' &&
				printf '%s\n' "$said" | grep -qx 'blocks [0-9]* read, 4 written, 3 refused' ||
				fail "an SD card of 4 GB on a Blue Pill's SPI1" "$heard
$said"
		else
			[ "$(printf '%s\n' "$heard" | grep '^torn\|^size\|^done\|^hcs' | tr '\n' ' ')" = \
				'hcs 00000000 size 00020000 torn 00000002 hcs 00000000 size 00020000 torn 00000101 done 00000000 ' ] &&
				printf '%s\n' "$said" | grep -qx 'card sdsc 131072' &&
				[ "$(od -An -tx1 -j51200 -N4 "$root/cut.img")" = ' 40 41 42 43' ] ||
				fail "the power going in the middle of an SD card's block, and its image here" "$heard
$said"
		fi
	done
	rm -f "$root/cut.img"
}

# lowpower MODE: an STM32L475's RTC and low-power modes (test/board/rtc_l4.c),
# MODE standby or shutdown: the calendar set, alarm A ending a Stop 2, then
# the wake-up timer ending MODE by a reset, the backup register and the time
# kept over it, and nothing run past the WFI that began it.
lowpower() {
	cp "${FLASH_FW:?}/rtc_$1.elf" "$root/rtc-$1.fw"
	printf '(machine (source "image:./rtc-%s.fw") (backend pc) (hostname "rtc%s") (tuning (pc (machine b-l475e-iot01a) (icount 3))))\n' "$1" "$1" > "$root/rtc-$1.conf"
	(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
		exec timeout -k 2 90 "$hull" run -f "$root/rtc-$1.conf" > "$root/rtc-$1.out" 2>&1) &
	runner=$!
	tries=0
	until grep -aq '^after ' "$root/rtc-$1.out" 2> /dev/null || [ "$tries" -ge 100 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
	XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop "rtc$1" > /dev/null 2>&1
	wait "$runner"
	cases=$((cases + 1))
	said=$(tr -d '\r' < "$root/rtc-$1.out")
	case $1 in
	standby)  sbf=00000001 ;;
	shutdown) sbf=00000000 ;;
	esac
	for line in 'boot 00000000' 'time 00123456' 'stop 00123458' 'alarm 00000001' 'tim2 00000001' 'systick 00000001' "boot $sbf" "$1 00001234" \
		'after 00123501'; do
		printf '%s\n' "$said" | grep -q "^$line\$" || { fail "an L475's $1: no \`$line'" "$said"; break; }
	done
	if printf '%s\n' "$said" | grep -q '^woke past'; then
		fail "an L475 ran on past the WFI that began its $1" "$said"
	fi
}

# l4_bus: an STM32L475's I2C, SPI and DMA with parts on the buses
# (test/board/bus_l4.c), the rates and pins its firmware set, the lights its
# SPI3 was sent, and a knob, a platter and a coil moved from outside, the
# platter turning by itself too.
l4_bus() {
	cp "${FLASH_FW:?}/bus_l4.elf" "$root/bus-l4.fw"
	printf '(machine (source "image:./bus-l4.fw") (backend pc) (hostname "busl4") (tuning (pc (machine b-l475e-iot01a) (i2c (device (type at24c256)) (device (type as5600) (name knob)) (device (type ldc1614)) (device (type tmp105) (bus "i2c2"))) (spi (device (type as5047p) (bus spi1) (select PA2) (name platter))))))\n' > "$root/bus-l4.conf"
	(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
		exec timeout -k 2 200 "$hull" run -f "$root/bus-l4.conf" > "$root/bus-l4.out" 2>&1) &
	runner=$!
	asked() { XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" exec busl4 -- "$@" < /dev/null 2>&1; }
	heard() {
		tries=0
		until tr -d '\r' < "$root/bus-l4.out" 2> /dev/null | grep -q "$1" || [ "$tries" -ge 100 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		cases=$((cases + 1))
		tr -d '\r' < "$root/bus-l4.out" | grep -q "$1" || fail "the L475's buses: no \`$1' $2" "$(tail -30 "$root/bus-l4.out")"
	}
	heard '^coil 011dc477$' 'of a coil at 3 MHz'
	cases=$((cases + 1))
	said=$(tr -d '\r' < "$root/bus-l4.out")
	for line in 'idle 00000001' 'eeprom deadbeef' 'nack 00000031' 'event 00000001' 'chip 54493055' 'i2c2 00001500' \
		'frame 00000180' 'bytes 00000180' 'parity 0000c000' 'errfl 00000004' 'overrun 00000040' 'packed 00000400' \
		'copy 00000007' 'copied 12345678' 'fault 00000009' 'lights 00000070' 'done 00000000'; do
		printf '%s\n' "$said" | grep -q "^$line\$" || { fail "the L475's buses: no \`$line'" "$said"; break; }
	done
	cases=$((cases + 1))
	said=$(asked buses)
	for line in '^spi1 at 1000000 Hz, mode 1, 8 bits, MSB first, SCK on PA5, MISO on PA6, MOSI on PA7;.* 1 lost$' \
		'^spi3 sends at 2000000 Hz, .*MOSI on PC12; 12 frames, 0 lost$' '^i2c2 at 9[0-9]* Hz, SCL on PB10, SDA on PB11$'; do
		printf '%s\n' "$said" | grep -q "$line" || { fail "the L475's buses as set: no $line" "$said"; break; }
	done
	# Green 80, red 01, blue ff: a 1 is high for two bits of the three.
	cases=$((cases + 1))
	said=$(asked pulses PC12 | tr ' ' '\n' | sed -n 's/^1:1000$/1/p; s/^1:500$/0/p' | tr -d '\n')
	[ "$said" = 100000000000000111111111 ] || fail "the light on the L475's SPI3 was sent other bits" "$said"
	asked i2c knob angle 90 > /dev/null
	heard '^knob 00000400$' 'of a knob at 90 degrees'
	asked spi platter angle 180 > /dev/null
	heard '^platter 00002000$' 'of a platter at 180 degrees'
	asked i2c ldc1614 coil0 2500000 > /dev/null
	heard '^coil 00ee23b8$' 'of a coil at 2.5 MHz'
	asked i2c ldc1614 coil0 0 > /dev/null
	heard '^coil 20000000$' 'of a coil that does not swing, a watchdog error'
	asked spi platter speed 60 > /dev/null
	heard '^platter 00003' 'of a platter that turns'
	heard '^platter 00000' 'of a platter that turns'
	cases=$((cases + 1))
	said=$(asked spi platter speed 1e9; asked spi knob; asked i2c)
	for line in 'VALUE., in rpm, -10000 to 10000' 'SPI bus: .spi. lists them' '^knob as5600 0x36$'; do
		printf '%s\n' "$said" | grep -q "$line" || { fail "the L475's parts asked wrongly: no $line" "$said"; break; }
	done
	XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop busl4 > /dev/null 2>&1
	wait "$runner"
}

# wakes: an STM32L475's Standby ended by its button, WKUP2 (hal9001's
# mcu_off()), and its pads through it (test/board/wkup_l4.c): the LED its
# PWR_PUCR holds stays at 1 where the output beside it is let go, `z`; a pin
# listened to by nothing, and the wrong edge, wake nothing; the falling edge
# does; its flag left set ends the next Standby at once; and the third ends
# at the rising edge, the button held down over the resets between.
wakes() {
	cp "${FLASH_FW:?}/wkup_l4.elf" "$root/wkup.fw"
	printf '(machine (source "image:./wkup.fw") (backend pc) (hostname "wkup") (tuning (pc (machine b-l475e-iot01a) (icount 3))))\n' > "$root/wkup.conf"
	(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
		exec timeout -k 2 200 "$hull" run -f "$root/wkup.conf" > "$root/wkup.out" 2>&1) &
	runner=$!
	pin() { XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" exec wkup -- pin "$@" < /dev/null 2>&1; }
	said_by() { # LINE: until the board has said it, 40 s at most
		tries=0
		until tr -d '\r' < "$root/wkup.out" 2> /dev/null | grep -qx "$1" || [ "$tries" -ge 80 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
	}
	# The line leaves the UART before the WFI: the pads tell of the sleep.
	asleep() {
		tries=0
		until [ "$(pin PB13)" = 'PB13=z' ] || [ "$tries" -ge 40 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
	}
	said_by 'sleep 00000000'
	asleep
	pads=$(pin PB13; pin PB14; pin PC13)
	pin PA2 1
	pin PA2 0
	pin PC13 1
	sleep 2
	idle=$(tr -d '\r' < "$root/wkup.out" | grep -c '^start ')
	pin PC13 0
	said_by 'sleep 00000002'
	asleep
	sleep 2
	held=$(tr -d '\r' < "$root/wkup.out" | grep -c '^start ')
	pin PC13 1
	said_by 'done 00000003'
	XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop wkup > /dev/null 2>&1
	wait "$runner"
	cases=$((cases + 1))
	[ "$pads" = "PB13=z
PB14=1
PC13=1" ] || fail "an L475's pads in Standby are not its held pulls' alone" "$pads"
	cases=$((cases + 1))
	[ "$idle $held" = '1 3' ] ||
		fail "an L475 in Standby was woken by another pin or the wrong edge, or not at once by a flag left set" \
			"starts before the edge and after: $idle $held; $(cat "$root/wkup.out")"
	# hal9001's: an edge from a pin already high when EXTICR names its port.
	cases=$((cases + 1))
	[ "$(tr -d '\r' < "$root/wkup.out" | grep -c '^edge 00000020$')" = 4 ] ||
		fail "an L475's EXTI missed the falling edge of a pin high before its port was chosen" "$(cat "$root/wkup.out")"
	cases=$((cases + 1))
	said=$(tr -d '\r' < "$root/wkup.out" | grep -E '^(start|sr1|cr3|led|button|done|ran on) ' | sed 's/ 0*\([0-9a-f]\)/ \1/' | tr '\n' ' ')
	[ "$said" = "start 0 sr1 0 cr3 8000 led 0 button 0 start 1 sr1 102 cr3 8402 led 1 button 0 start 2 sr1 102 cr3 8402 led 1 button 0 start 3 sr1 102 cr3 8402 led 1 button 1 done 3 " ] ||
		fail "an L475's WKUP2 did not end its Standbys as RM0351 says" "$said"
}

# calendar: an STM32L475's RTC calendar at power-on follows qemu's -rtc base
# as qemu's own RTCs do (test/board/rtc_l4.c, -DCALENDAR), by hull's qemu
# for Arm run directly, as hull's spec names no date for a machine.
calendar() {
	"$(dirname "$LORA_QEMU")/qemu-system-aarch64" -M b-l475e-iot01a -kernel "${FLASH_FW:?}/rtc_calendar.elf" \
		-display none -monitor none -serial "file:$root/rtc-calendar.out" -rtc base=2030-01-01T00:00:00 \
		> "$root/rtc-calendar.log" 2>&1 &
	runner=$!
	tries=0
	until grep -aq '^inits ' "$root/rtc-calendar.out" 2> /dev/null || [ "$tries" -ge 40 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
	kill "$runner" 2> /dev/null
	wait "$runner"
	cases=$((cases + 1))
	said=$(tr -d '\r' < "$root/rtc-calendar.out" 2> /dev/null)
	{ printf '%s\n' "$said" | grep -qx 'date 00304101' &&
	  printf '%s\n' "$said" | grep -Eqx 'time 0000000[0-2]' &&
	  printf '%s\n' "$said" | grep -qx 'inits 00000001'; } ||
		fail "an L475's calendar starts at -rtc base=2030-01-01" "$said$(cat "$root/rtc-calendar.log")"
}

# core1_device FIRMWARE: an ESP32-S3's core 1 as SYSTEM's CORE_1_CONTROL_0
# has it (test/board/core1_s3.c): in reset, without its clock or stalled it
# does not run, nor under RTC_CNTL's stall; each reset let go starts it once
# more; and the register reads back.
core1_device() {
	cp "$1" "$root/core1s3.fw"
	printf '(machine (source "image:./core1s3.fw") (backend pc) (hostname "core1s3") (tuning (pc (machine esp32-s3-devkitc-1) (icount 3))))\n' \
		> "$root/core1s3.conf"
	(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
		exec timeout -k 2 120 "$hull" run -f "$root/core1s3.conf" > "$root/core1s3.out" 2>&1) &
	runner=$!
	tries=0
	until grep -aq '^ready' "$root/core1s3.out" 2> /dev/null || [ "$tries" -ge 200 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
	XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop core1s3 > /dev/null 2>&1
	wait "$runner"
	cases=$((cases + 1))
	said=$(tr -d '\r' < "$root/core1s3.out" | grep -a ', starts \|^core ')
	[ "$said" = 'at reset: control 00000004 held, starts 00000000
clock on: control 00000006 held, starts 00000000
let go: control 00000002 runs, starts 00000001
core 0000abab
stalled: control 00000003 held, starts 00000001
unstalled: control 00000002 runs, starts 00000001
RTC stall: control 00000002 held, starts 00000001
reset under it: control 00000002 held, starts 00000001
RTC let go: control 00000002 runs, starts 00000002
in reset: control 00000006 held, starts 00000002
let go again: control 00000002 runs, starts 00000003' ] ||
		fail "an ESP32-S3's core 1 is held until core 0 starts it by CORE_1_CONTROL_0" "$said
$(tail -3 "$root/core1s3.out")"
}

# usb_device MACHINE FIRMWARE NAME LINE...: a USB device, a DWC2 core's, an
# STM32L475's OTG_FS or an ESP32-S3's USB OTG (test/board/usb_dwc2.c), or an
# STM32F103's (test/board/usb_f1.c), enumerated by
# the scripted host of (usb host), a line each by `hull exec ID -- usb`:
# its device descriptor, SET_ADDRESS from the status stage on, the
# configuration, a bulk packet said back in capitals with its data toggles,
# a STALL, a wrong address unanswered, VBUS lost and found, a reset, suspend
# with the PHY clock stopped by the firmware, resume and a request after it;
# and each LINE, more its firmware must say.
usb_device() {
	cp "$2" "$root/$3.fw"
	printf '(machine (source "image:./%s.fw") (backend pc) (hostname "%s") (tuning (pc (machine %s) (icount 3) (usb host))))\n' \
		"$3" "$3" "$1" > "$root/$3.conf"
	(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
		exec timeout -k 2 120 "$hull" run -f "$root/$3.conf" > "$root/$3.out" 2>&1) &
	runner=$!
	tries=0
	until grep -aq '^ready' "$root/$3.out" 2> /dev/null || [ "$tries" -ge 60 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
	# Each line a command and the answer it must have, by its pattern.
	said=
	while IFS='|' read -r line want; do
		[ -n "$line" ] || continue
		# shellcheck disable=SC2086 # the line's words are the command's
		got=$(XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" exec "$3" -- usb $line < /dev/null 2>&1)
		said="$said
usb $line -> $got"
		printf '%s\n' "$got" | grep -Eqx "$want" || { said="$said   (wanted $want)"; break; }
	done <<'LINES'
status|attached 1 enabled 0 address 0 vbus 1 suspended 0 frame 0
reset|ok
setup 8006000100004000|ack
in 0|data1 12010002ff00004009120100000100000001
out 0|ack
setup 0005050000000000|ack
in 0|data1 ?
status|attached 1 enabled 1 address 5 vbus 1 suspended 0 frame [0-9]+
setup 8006000200002000|ack
in 0|data1 0902200001010080320904000002ff0000000705010240000007058102400000
out 0|ack
setup 0009010000000000|ack
in 0|data1 ?
setup 8008000000000100|ack
in 0|data1 01
out 0|ack
in 1|nak
out 1 68656c6c6f|ack
in 1|data0 48454c4c4f
out 1 776f726c64|ack
in 1|data1 574f524c44
out 1 72657065617464 data1|ack
in 1|nak
setup 8006000300000400|ack
in 0|stall
address 9|ok
setup 8008000000000100|timeout
address 5|ok
vbus 0|ok
setup 8008000000000100|absent no .*vbus 0[)]
vbus 1|ok
reset|ok
setup 0005050000000000|ack
in 0|data1 ?
suspend|ok
status|attached 1 enabled 1 address 5 vbus 1 suspended 1 frame [0-9]+
resume|ok
setup 8008000000000100|ack
in 0|data1 00
out 0|ack
LINES
	sleep 1
	XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop "$3" > /dev/null 2>&1
	wait "$runner"
	cases=$((cases + 1))
	out=$(tr -d '\r' < "$root/$3.out")
	printf '%s\n' "$said" | grep -q 'usb out 0 -> ack$' ||
		fail "the $1's USB device was not enumerated by its scripted host" "$said
$out"
	cases=$((cases + 1))
	board=$1
	shift 3
	for line in ready reset 'address 05' 'configured 01' 'echo 05' suspend resume "$@"; do
		printf '%s\n' "$out" | grep -q "^$line\$" || { fail "the $board's USB device: no \`$line' from its firmware" "$out"; break; }
	done
}

# encoders: an STM32L475's TIM1 and TIM3 as quadrature encoders
# (test/board/encoder_l4.c), turned by `hull exec ID -- pin`, both ways past
# their wraps; its button PC13 pressed and read; ADC1's IN1 set by `adc`;
# and the 40 MHz its PLL puts out on PA8, read by `mco`, from HSI16 and,
# under (hse 8000000), from the crystal, there over MCOPRE's 2, 20 MHz; a
# VCO out of range refused.
encoders() {
	cp "${FLASH_FW:?}/encoder_l4.elf" "$root/encoder.fw"
	printf '(machine (source "image:./encoder.fw") (backend pc) (hostname "enc") (tuning (pc (machine b-l475e-iot01a))))\n' > "$root/enc.conf"
	printf '(machine (source "image:./encoder.fw") (backend pc) (hostname "ench") (tuning (pc (machine b-l475e-iot01a) (hse 8000000))))\n' > "$root/ench.conf"
	runners=
	for one in enc ench; do
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 120 "$hull" run -f "$root/$one.conf" > "$root/$one.out" 2>&1) &
		runners="$runners $!"
	done
	tries=0
	until { grep -aq '^adc ' "$root/enc.out" && grep -aq '^adc ' "$root/ench.out"; } 2> /dev/null || [ "$tries" -ge 80 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
	said=
	# Each line a command and, after the bar, the line the firmware must
	# then say, or the answer the command must have where it starts with
	# "= ".
	while IFS='|' read -r line want; do
		[ -n "$line" ] || continue
		# shellcheck disable=SC2086 # the line's words are the command's
		got=$(XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" exec enc -- $line < /dev/null 2>&1)
		said="$said
$line -> $got"
		case $want in
		'') continue ;;
		'= '*)
			[ "$got" = "${want#= }" ] || { said="$said   (wanted ${want#= })"; break; } ;;
		*)
			tries=0
			until tr -d '\r' < "$root/enc.out" | grep -aqx "$want" || [ "$tries" -ge 40 ]; do
				tries=$((tries + 1))
				sleep 0.25
			done
			tr -d '\r' < "$root/enc.out" | grep -aqx "$want" || { said="$said   (no \`$want' from the firmware)"; break; } ;;
		esac
	done <<'LINES'
mco|= mco 40000000 Hz pll
pin PE9 1|
pin PE11 1|
pin PE9 0|
pin PE11 0|tim1 00000004
pin PE11 1|
pin PE9 1|
pin PE11 0|
pin PE9 0|
pin PE11 1|
pin PE9 1|
pin PE11 0|
pin PE9 0|tim1 0011fffc
pin PC6 1|
pin PC7 1|
pin PC6 0|
pin PC7 0|tim3 00110062
pin PC7 1|
pin PC6 1|
pin PC7 0|
pin PC6 0|
pin PC7 1|
pin PC6 1|
pin PC7 0|
pin PC6 0|tim3 00100002
pin PC13 0|button 00000000
pin PC13|= PC13=0
pin PC13 off|button 00000001
pin PC13|= PC13=1
adc 1 1234|adc 000004d2
LINES
	mco=$(XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" exec ench -- mco < /dev/null 2>&1)
	for one in enc ench; do
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop "$one" > /dev/null 2>&1
	done
	wait $runners
	out=$(tr -d '\r' < "$root/enc.out")
	cases=$((cases + 1))
	for line in 'hse 00000000' 'badpll 00000000' 'pll 00000001'; do
		printf '%s\n' "$out" | grep -qx "$line" || { fail "an L475 with no HSE: no \`$line'" "$out"; break; }
	done
	cases=$((cases + 1))
	printf '%s\n' "$said" | grep -q '^adc 1 1234 -> $' && ! printf '%s\n' "$said" | grep -q '(wanted\|(no `' ||
		fail "an L475's encoders, button and ADC by \`pin' and \`adc'" "$said
$out"
	cases=$((cases + 1))
	out=$(tr -d '\r' < "$root/ench.out")
	{ printf '%s\n' "$out" | grep -qx 'hse 00000001' && printf '%s\n' "$out" | grep -qx 'pll 00000001' &&
	  [ "$mco" = 'mco 20000000 Hz pll' ]; } ||
		fail "an L475's PLL on its 8 MHz HSE at 40 MHz, over MCOPRE's 2 on PA8" "mco -> $mco
$out"
}

# voltage: an STM32L475's core voltage range and DWT cycle counter
# (test/board/pwr_l4.c) under (icount 3): VOSF read set right after each
# change of VOS and clear once waited for; range 2's limits broken one at a
# time -- wait states, SYSCLK, the PLL's VCO, low-power run, and SYSCLK
# raised while the regulator still settled -- each a breach `pwr` counts;
# CYCCNT still without TRCENA; and CYCCNT against SysTick, both on the
# processor's clock, within 1% over 1000000 of SysTick's counts at 4 and
# at 80 MHz; then AHB at half SYSCLK with the wait states of HCLK's 40 MHz,
# no breach, and the PLL locked over M 2, `pwr' saying HCLK 40 MHz; and TIM2
# at twice PCLK1 with PPRE1 /2 and /4, as many as SysTick's and half.
voltage() {
	cp "${FLASH_FW:?}/pwr_l4.elf" "$root/pwr.fw"
	printf '(machine (source "image:./pwr.fw") (backend pc) (hostname "pwr") (tuning (pc (machine b-l475e-iot01a) (icount 3))))\n' > "$root/pwr.conf"
	(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
		exec timeout -k 2 120 "$hull" run -f "$root/pwr.conf" > "$root/pwr.out" 2>&1) &
	runner=$!
	tries=0
	until grep -aq '^done' "$root/pwr.out" 2> /dev/null || [ "$tries" -ge 160 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
	pwr=$(XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" exec pwr -- pwr < /dev/null 2>&1)
	XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop pwr > /dev/null 2>&1
	wait "$runner"
	out=$(tr -d '\r' < "$root/pwr.out")
	cases=$((cases + 1))
	bad=
	for line in 'still 00000000' 'lsr 00000000' 'down 00000001' 'settled 00000000' 'msi16' 'msi48' 'pll160' \
	            'reglpf 00000001' 'up 00000001' 'pll80 00000003' 'hpre2 00000008' \
	            'pllm2 00000001' 'done'; do
		printf '%s\n' "$out" | grep -qx "$line" || { bad="no \`$line'"; break; }
	done
	# Each line's count over SysTick's, in thousandths, within 1%: CYCCNT
	# at the processor's clock, TIM2 at twice PCLK1 (PPRE1 /2 and /4).
	for clock in dwt4:1000 dwt80:1000 tim2:1000 tim2q:500; do
		want=${clock#*:}
		clock=${clock%:*}
		# shellcheck disable=SC2046 # the line's two counts
		set -- $(printf '%s\n' "$out" | sed -n "s/^$clock //p")
		if [ $# -ne 2 ]; then
			bad="${bad:-no \`$clock' line}"
			continue
		fi
		cycles=$((0x$1))
		ticks=$((0x$2))
		[ "$ticks" -gt 0 ] && [ $((cycles * 1000 / ticks)) -ge $((want - want / 100)) ] &&
		[ $((cycles * 1000 / ticks)) -le $((want + want / 100)) ] ||
			bad="${bad:-$clock: $cycles counts over SysTick's $ticks, not $want per 1000 within 1%}"
	done
	[ -z "$bad" ] || fail "an L475's voltage range and DWT: $bad" "$out"
	cases=$((cases + 1))
	printf '%s\n' "$pwr" | grep -qx 'pwr range 1 vosf 0 lpr 0 sysclk 80000000 hclk 40000000 latency 2' &&
	printf '%s\n' "$pwr" | grep -q "^breach latency 1 FLASH_ACR LATENCY 0 below the 2 wait states HCLK 16000000 Hz needs in range 2\$" &&
	printf '%s\n' "$pwr" | grep -q "^breach sysclk 2 SYSCLK 48000000 Hz above range 2's 26000000 Hz (VOS 1, VOSF: the regulator still settling)\$" &&
	printf '%s\n' "$pwr" | grep -q "^breach pll 1 PLL's VCO 160000000 Hz above range 2's 128000000 Hz (VOS 2)\$" &&
	printf '%s\n' "$pwr" | grep -q "^breach lprun 1 SYSCLK 4000000 Hz above low-power run's 2000000 Hz" &&
	! printf '%s\n' "$pwr" | grep -q '^breach vos' ||
		fail "an L475's range 2 breaches, counted by \`pwr'" "$pwr"
}

# stm32 MACHINE CHIP: its own flash worked by test/board/flash_stm32.c for CHIP,
# f1 or l4, which marks a page at each of three starts; the power cut in the
# program of a mark; and the same firmware put there by its serial loader.
stm32() {
	fw=$FLASH_FW/flash_$2
	cp "$fw.elf" "$root/$2.fw"
	wrong=$([ "$2" = l4 ] && echo 00000008 || echo 00000004)
	printf '(machine (source "image:%s.fw") (backend pc) (hostname "%s") (tuning (pc (machine %s))))\n' "$2" "$2" "$1" > "$root/$2.conf"
	printf '(machine (source "image:%s.fw") (backend pc) (hostname "%scut") (tuning (pc (machine %s) (seed 3) (power_cut 6))))\n' "$2" "$2" "$1" > "$root/$2cut.conf"
	printf '(machine (source "image:%s.fw") (backend pc) (hostname "%sld") (tuning (pc (machine %s) (boot0 true))))\n' "$2" "$2" "$1" > "$root/$2ld.conf"
	runners=
	for one in "$2" "$2cut" "$2ld"; do
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 60 "$hull" run -f "$root/$one.conf" > "$root/$one.out" 2>&1) &
		runners="$runners $!"
	done
	tries=0
	until { grep -aq '^done' "$root/$2.out" && grep -aq '^torn' "$root/$2cut.out" &&
	        XDG_RUNTIME_DIR=$root/run-lora "$hull" ps | grep -q "^$2ld .*running"; } 2> /dev/null || [ "$tries" -ge 60 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
	loaded=$(XDG_RUNTIME_DIR=$root/run-lora timeout 60 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/stm32_loader.py" \
		"$hull" "$2ld" "$fw.bin" "$2" 2>&1)
	for one in "$2" "$2cut" "$2ld"; do
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop "$one" > /dev/null 2>&1
	done
	wait $runners
	cases=$((cases + 3))
	said=$(tr -d '\r' < "$root/$2.out")
	{ printf '%s\n' "$said" | grep -qx 'locked 0000ffff' && printf '%s\n' "$said" | grep -qx 'erased 0000ffff' &&
	  printf '%s\n' "$said" | grep -qx 'written 00005678' && printf '%s\n' "$said" | grep -qx "again 00005678 $wrong" &&
	  printf '%s\n' "$said" | grep -qx 'zero 00000000' && [ "$(printf '%s\n' "$said" | grep -c '^boot ')" -eq 4 ] &&
	  printf '%s\n' "$said" | grep -qx 'done'; } || fail "the $1's own flash is not erased, programmed and kept over resets" "$said"
	# The emulator's own line comes by another pipe, and may be in the
	# middle of the board's.
	{ grep -aq 'the power goes in the middle' "$root/$2cut.out" &&
	  tr -d '\r' < "$root/$2cut.out" | sed -z 's/qemu-system-[a-z0-9]*: warning: the power[^\n]*\n//' |
	  grep -aEq '^torn 0000[0-9a-f]{4}$'; } ||
		fail "the $1's flash is not torn by a power cut" "$(cat "$root/$2cut.out")"
	# The L4's ECC: the torn double word's read is an NMI, which says where.
	if [ "$2" = l4 ]; then
		cases=$((cases + 1))
		tr -d '\r' < "$root/$2cut.out" | grep -aEq '^ecc 800[0-9a-f]{5}$' ||
			fail "the $1's torn double word was read with no ECC error" "$(cat "$root/$2cut.out")"
	fi
	case $2 in
	f1)   id=0420 ;;
	f103) id=0410 ;;
	l4)   id=0415 ;;
	esac
	{ printf '%s\n' "$loaded" | grep -q "^id $id" && printf '%s\n' "$loaded" | grep -qx 'erase ack' &&
	  printf '%s\n' "$loaded" | grep -qx "write ('ack', 'ack', 'ack')" && printf '%s\n' "$loaded" | grep -qx 'read True' &&
	  printf '%s\n' "$loaded" | grep -qx 'over ack ack nack' && printf '%s\n' "$loaded" | grep -qx 'spoilt ack ack nack' &&
	  printf '%s\n' "$loaded" | grep -qx 'outside ack nack' && printf '%s\n' "$loaded" | grep -qx "again 00005678 $wrong"; } ||
		fail "the $1's serial loader does not take a firmware and start it" "$loaded"
}

# on_nat NAME MACHINE FIRMWARE: a board with Ethernet on slirp's NAT,
# the gateway answering the ARP its firmware asks.
on_nat() {
	board "$1" "$2" "$3" '(network nat) '
	cases=$((cases + 1))
	grep -q '^peer answered' "$root/$1.out" ||
		fail "the $2 board on (network nat) heard no gateway" "$(cat "$root/$1.out")"
}

# on_wire MACHINE-A MACHINE-B FIRMWARE-A FIRMWARE-B: two boards on one
# segment, each asking the other's address and answering for its own.
on_wire() {
	cp "$3" "$root/wa.fw"
	cp "$4" "$root/wb.fw"
	printf '(machines\n  (wa (backend pc) (source "image:./wa.fw") (segments "%s") (tuning (pc (machine %s))))\n  (wb (backend pc) (source "image:./wb.fw") (segments "%s") (tuning (pc (machine %s)))))\n' \
		"wire-$1" "$1" "wire-$1" "$2" > "$root/wire.conf"
	# Emptied first: the run's own redirection comes when its subshell is
	# scheduled, and until then the wait read the last pair's two lines,
	# stopping this pair's machines as they started (2026-12-25).
	: > "$root/wire.out"
	(cd "$root" && exec timeout -k 2 60 "$hull" run -f "$root/wire.conf" > "$root/wire.out" 2>&1) &
	runner=$!
	tries=0
	until [ "$(grep -c 'peer answered' "$root/wire.out" 2> /dev/null)" = 2 ] ||
	      [ "$tries" -ge 60 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
	timeout 30 "$hull" stop wa > /dev/null 2>&1
	timeout 30 "$hull" stop wb > /dev/null 2>&1
	wait "$runner"
	cases=$((cases + 1))
	[ "$(grep -c 'peer answered' "$root/wire.out")" = 2 ] ||
		fail "a $1 and a $2 on a segment did not each hear the other" "$(cat "$root/wire.out")"
}

if [ -n "${2:-}" ] && command -v qemu-system-avr > /dev/null; then
	board uno arduino-uno "$2"
	# Stopped by its firmware's own leave, and one that says another word
	# waited for no longer than the stop's time.
	stops unostop arduino-uno "$2" "echo: stopped"
	cases=$((cases + 2))
	{ [ "$took" -lt 5000 ] && tr -d '\r' < "$root/unostop.out" | grep -qx 'echo: stopped'; } ||
		fail "a board told to stop was not ended as it said so, but after $took ms" "$(cat "$root/unostop.out")"
	stops unodeaf arduino-uno "$2" "echo: stoppe"
	{ [ "$took" -ge 6000 ] && [ "$took" -lt 20000 ]; } ||
		fail "a board that does not say it stopped was ended after $took ms, not 6000" "$(cat "$root/unodeaf.out")"
else
	printf 'board: the Arduino Uno not tried: no avr-gcc or qemu-system-avr\n'
fi
if [ -n "${3:-}" ] && command -v qemu-system-arm > /dev/null; then
	board stm stm32vldiscovery "$3"
else
	printf 'board: the STM32VLDISCOVERY not tried: no clang and lld or qemu-system-arm\n'
fi
# whole PCAP: what frames a capture of a segment holds that are not as long
# as their packet says, none shorter than Ethernet's least, then the longest.
# 22 bytes more went out with each frame of an ESP's WiFi, 30 under WPA2,
# until 2027-01-01.
whole() {
	python3 -I - "$1" <<'PY'
import struct, sys
data = open(sys.argv[1], "rb").read()
at, most = 24, 0
while at + 16 <= len(data):
	size = struct.unpack("<I", data[at + 8:at + 12])[0]
	frame = data[at + 16:at + 16 + size]
	at += 16 + size
	kind = frame[12:14]
	if kind not in (b"\x08\x00", b"\x08\x06"):
		continue
	says = max(60, 14 + (struct.unpack(">H", frame[16:18])[0] if kind == b"\x08\x00" else 28))
	most = max(most, size)
	if size != says:
		print("a frame of %d bytes, its packet's %d" % (size, says))
print("longest", most)
PY
}

# raw NAME FIRMWARE: an MPS2 AN385 echoing every byte on both UARTs
# (test/board/raw_mps2.c), its consoles held by a program on pipes, no
# terminal, as fuzznet's bridge holds one: every value 0x00 to 0xff both
# ways on the first, unpaced random bytes too; UART1's boot line waiting
# for `console 2` and every value echoed there; `console 3` refused.
raw() {
	cp "$2" "$root/$1.fw"
	printf '(machine (source "image:%s.fw") (backend pc) (hostname "%s") (tuning (pc (machine mps2-an385))))\n' \
		"$1" "$1" > "$root/$1.conf"
	(cd "$root" && exec timeout -k 2 420 "$hull" run -f "$root/$1.conf" > "$root/$1.out" 2>&1) &
	runner=$!
	tries=0
	until grep -q '^ready' "$root/$1.out" 2> /dev/null || [ "$tries" -ge 60 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
	said=$(timeout 400 python3 -I - "$hull" "$1" <<'PY'
import os, subprocess, sys, time
hull, name = sys.argv[1], sys.argv[2]

def console(*port):
	p = subprocess.Popen([hull, "exec", name, "--", "console", *port], stdin=subprocess.PIPE,
	                     stdout=subprocess.PIPE, stderr=subprocess.PIPE)
	os.set_blocking(p.stdout.fileno(), False)
	return p

def drain(p, want, secs):
	got = b""
	end = time.monotonic() + secs
	while len(got) < want and time.monotonic() < end:
		try:
			chunk = os.read(p.stdout.fileno(), 65536)
		except BlockingIOError:
			time.sleep(0.02)
			continue
		if not chunk:
			break
		got += chunk
	return got

def told(name, got, want):
	"""`name` clean, or altered and what came instead."""
	if got == want:
		print(name, "clean")
		return
	at = next((i for i, (a, b) in enumerate(zip(got, want)) if a != b), min(len(got), len(want)))
	print(name, "altered: %d of %d bytes, as sent up to %d" % (len(got), len(want), at))

every = bytes(range(256)) * 4
first = console()
time.sleep(0.5)
for at in range(0, len(every), 16):
	first.stdin.write(every[at:at + 16])
	first.stdin.flush()
	time.sleep(0.01)
told("first", drain(first, len(every), 20), every)
burst = os.urandom(8192)
first.stdin.write(burst)
first.stdin.flush()
# This UART holds one byte, so qemu turns its loop for each: some 8000 a
# second come as a rule, 30 on a loaded host at its worst, all of them
# right (2027-01-01). So for as long as more comes, not for so long.
got = b""
while len(got) < len(burst):
	more = drain(first, min(256, len(burst) - len(got)), 20)
	if not more:
		break
	got += more
told("burst", got, burst)
first.kill()
first.wait()
second = console("2")
print("held" if drain(second, 18, 5) == b"uart1 says hello\r\n" else "not held")
second.stdin.write(bytes(range(256)))
second.stdin.flush()
told("second", drain(second, 256, 20), bytes(range(256)))
second.kill()
second.wait()
third = subprocess.run([hull, "exec", name, "--", "console", "3"], capture_output=True,
                       stdin=subprocess.DEVNULL, timeout=10)
print("third refused" if third.returncode != 0 and b"1 or 2" in third.stderr else "third taken")
PY
)
	timeout 30 "$hull" stop "$1" > /dev/null 2>&1
	wait "$runner"
	for word in "first clean" "burst clean" held "second clean" "third refused"; do
		cases=$((cases + 1))
		printf '%s\n' "$said" | grep -qx "$word" ||
			fail "the MPS2's consoles: not \"$word\"" "$said
$(cat "$root/$1.out")"
	done
}

# The LM3S6965's own MAC, qemu's stellaris_enet, and the MPS2 AN385's
# LAN9118: firmware of the same protocol as the ESP32-C3's,
# test/board/lm3s_net.c and mps2_net.c, in LM3S_NET.
if [ -n "${LM3S_NET:-}" ] && command -v qemu-system-arm > /dev/null; then
	on_nat natlm lm3s6965evb "$LM3S_NET/lm3s-net-nat.elf"
	on_wire lm3s6965evb lm3s6965evb "$LM3S_NET/lm3s-net-wire-a.elf" "$LM3S_NET/lm3s-net-wire-b.elf"
	on_nat natmps mps2-an385 "$LM3S_NET/mps2-net-nat.elf"
	on_wire mps2-an385 mps2-an385 "$LM3S_NET/mps2-net-wire-a.elf" "$LM3S_NET/mps2-net-wire-b.elf"
	raw raw "$LM3S_NET/raw_mps2.elf"
else
	printf 'board: the LM3S6965 and MPS2 not tried on a network: no clang and lld or qemu-system-arm\n'
fi
if [ -n "${4:-}" ] && command -v ucsim_51 > /dev/null; then
	board at89 at89c51ed2 "$4"
else
	printf 'board: the AT89C51ED2 not tried: no sdcc or ucsim_51\n'
fi

# Espressif's chips, on Espressif's qemu, each image NAME.flash for the chip
# NAME: refused naming the fetch while it is not in this run's cache, then
# the user's fetched copy linked in -- fetched by `hull esp fetch` under
# the user's own cache where it is not there yet -- and each booted; the
# ESP32's image on a Heltec WiFi LoRa 32 too, a board by its name; an
# application's .bin alone refused. Then its Ethernet: an ESP32-C3 on
# (network nat), two on one segment, and one on both refused. The
# LM3S6965's Ethernet the same way, by its own MAC.
shift 4 2> /dev/null || set --
if [ $# -gt 0 ]; then
	first=$1
	name=${first##*/}
	name=${name%.flash}
	cp "$first" "$root/fetch.fw"
	printf '(machine (source "image:fetch.fw") (backend pc) (tuning (pc (machine %s))))\n' "$name" \
		> "$root/fetch.conf"
	cases=$((cases + 1))
	out=$(cd "$root" && timeout 30 "$hull" run -f "$root/fetch.conf" 2>&1)
	printf '%s\n' "$out" | grep -q "hull esp fetch" ||
		fail "an ESP32 with nothing fetched was not refused naming the fetch" "$out"
	if esp=$(XDG_CACHE_HOME=${HULL_TEST_CACHE:-$HOME/.cache} timeout 600 "$hull" esp fetch); then
		mkdir -p "$root/cache/hull"
		ln -s "$esp" "$root/cache/hull/${esp##*/}"
		nat=
		wire_a=
		wire_b=
		for image in "$@"; do
			name=${image##*/}
			name=${name%.flash}
			case $name in
			*-net-nat) nat=$image ;;
			*-net-wire-a) wire_a=$image ;;
			*-net-wire-b) wire_b=$image ;;
			# On hull's own build alone; with no boot ROM, as the
			# suite's data directory has none.
			esp8266) [ -z "${LORA_QEMU:-}" ] || {
				HULL_ESP_LORA_QEMU=$LORA_QEMU
				export HULL_ESP_LORA_QEMU
				board d1 d1-mini "$image"
				unset HULL_ESP_LORA_QEMU
			} ;;
			*) board "$name" "$name" "$image" ;;
			esac
		done
		for image in "$@"; do
			case $image in
			*/esp32.flash) board heltec heltec-wifi-lora-32 "$image" ;;
			esac
		done
		[ -n "$nat" ] && on_nat natc3 esp32c3 "$nat"
		[ -n "$wire_a" ] && [ -n "$wire_b" ] &&
			on_wire esp32c3 xiao-esp32c3 "$wire_a" "$wire_b"
		printf '(machine (source "image:fetch.fw") (backend pc) (network nat) (segments "espwire") (tuning (pc (machine esp32c3))))\n' \
			> "$root/two.conf"
		cases=$((cases + 1))
		out=$(cd "$root" && timeout 30 "$hull" run -f "$root/two.conf" 2>&1)
		printf '%s\n' "$out" | grep -q "one Ethernet" ||
			fail "an ESP32 on both a NAT and a segment was not refused" "$out"
		head -c 5000 /dev/zero > "$root/app.fw"
		printf '(machine (source "image:app.fw") (backend pc) (tuning (pc (machine esp32c3))))\n' \
			> "$root/app.conf"
		cases=$((cases + 1))
		out=$(cd "$root" && timeout 30 "$hull" run -f "$root/app.conf" 2>&1)
		printf '%s\n' "$out" | grep -q "not a whole flash image" ||
			fail "an ESP32-C3 given no flash image was not refused" "$out"
	else
		cases=$((cases + 1))
		fail "hull esp fetch failed" "$esp"
	fi
else
	printf 'board: no ESP32 tried: no clang, lld, llvm-mc and llvm-objcopy\n'
fi

# MIPS's Malta, malta big endian and maltael little: the board's own UART the
# console, its first `console 2`, and its reset register starting the
# firmware again in the same run. Debian's qemu-system-mips, installed or
# `make qemu-mips`'s in the user's cache.
mips=${HULL_TEST_CACHE:-$HOME/.cache}/hull/qemu-system-mips
if [ -n "${MALTA_FW:-}" ] && { [ -x /usr/bin/qemu-system-mips ] || [ -x "$mips/usr/bin/qemu-system-mips" ]; }; then
	mkdir -p "$root/cache/hull"
	[ ! -d "$mips" ] || ln -sfn "$mips" "$root/cache/hull/qemu-system-mips"
	for order in malta maltael; do
		cp "$MALTA_FW/echo_$order.elf" "$root/$order.fw"
		printf '(machine (backend pc) (hostname "%s") (source "image:./%s.fw") (stop_grace "1s") (tuning (pc (machine %s))))\n' \
			"$order" "$order" "$order" > "$root/$order.conf"
		(cd "$root" && exec timeout -k 2 90 "$hull" run -f "$root/$order.conf" > "$root/$order.out" 2>&1) &
		runner=$!
		tries=0
		until grep -q '^ready' "$root/$order.out" 2> /dev/null || [ "$tries" -ge 60 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		{ printf 'hello board\r'; sleep 1; printf 'uart1\r'; sleep 1; printf 'reset\r'; sleep 2; printf 'after it\r'; sleep 1; } |
			timeout 20 "$hull" exec "$order" -- console > /dev/null 2>&1
		began=$(date +%s)
		second=$( (sleep 2) | timeout -k 15 4 "$hull" exec "$order" -- console 2 2>&1)
		took=$(($(date +%s) - began))
		timeout 30 "$hull" stop "$order" > /dev/null 2>&1
		wait "$runner"
		out=$(tr -d '\r' < "$root/$order.out")
		cases=$((cases + 3))
		printf '%s\n' "$out" | grep -qx 'said hello board' || fail "a $order says back what it is told" "$out"
		printf '%s\n' "$second" | tr -d '\r' | grep -qx 'first' || fail "a $order's first UART is console 2" "$second"
		# A TERM ends that console, which went to the first one instead.
		cases=$((cases + 1))
		[ "$took" -lt 15 ] || fail "a second console is ended by its signal" "$took s"
		[ "$(printf '%s\n' "$out" | grep -cx ready)" = 2 ] && printf '%s\n' "$out" | grep -qx 'said after it' ||
			fail "a $order's reset starts it again in the same run" "$out"
	done
	# The settings of a Linux on it: refused on another board, and the
	# clock's range; the boot itself needs hal9001's kernel, MALTA_LINUX its
	# directory: Linux up, kexec into the image there, its reset, Linux
	# again in the same run, each on its own port.
	printf '(machine (backend pc) (source "image:./malta.fw") (tuning (pc (machine arduino-uno) (append "x"))))\n' > "$root/noappend.conf"
	printf '(machine (backend pc) (source "image:./malta.fw") (tuning (pc (machine malta) (icount 11))))\n' > "$root/noclock.conf"
	cases=$((cases + 2))
	(cd "$root" && timeout 20 "$hull" run -f noappend.conf 2>&1) | grep -q "are a Linux's on a malta" ||
		fail "a kernel's command line on a board with none is refused" ""
	(cd "$root" && timeout 20 "$hull" run -f noclock.conf 2>&1) | grep -q 'is 0 to 10' ||
		fail "a clock out of range is refused" ""
	if [ -f "${MALTA_LINUX:-/nonexistent}/vmlinux" ] && [ -f "$MALTA_LINUX/initrd" ]; then
		cp "$MALTA_LINUX/vmlinux" "$root/vmlinux.fw"
		cp "$MALTA_LINUX/initrd" "$root/initrd"
		printf '(machine (backend pc) (hostname "kexec") (source "image:./vmlinux.fw") (memory "256M") (stop_grace "1s") (tuning (pc (machine maltael) (initrd "./initrd") (append "console=ttyS0 rdinit=/init") (icount 3))))\n' \
			> "$root/kexec.conf"
		(cd "$root" && exec timeout -k 2 300 "$hull" run -f "$root/kexec.conf" > "$root/kexec.out" 2>&1) &
		runner=$!
		linux_up() { # TIMES
			tries=0
			until [ "$(grep -ac 'is up' "$root/kexec.out" 2> /dev/null)" -ge "$1" ] || [ "$tries" -ge 240 ]; do
				tries=$((tries + 1))
				sleep 0.5
			done
			[ "$tries" -lt 240 ]
		}
		cases=$((cases + 3))
		linux_up 1 || fail "Linux boots on a Malta" "$(tail -5 "$root/kexec.out")"
		tries=0
		until grep -aq 'Bye' "$root/kexec.out" || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		second=$({ sleep 8; printf 'echo 1 2 3\r'; sleep 3; printf 'reset\r'; sleep 1; } |
			timeout -k 5 20 "$hull" exec kexec -- console 2 2>&1 | tr -d '\r')
		printf '%s\n' "$second" | grep -qx '1 2 3' || fail "the image Linux gave a Malta to answers on its own port" "$second"
		printed=$(grep -ac 'Linux version' "$root/kexec.out")
		linux_up 2 && [ "$printed" -ge 1 ] || fail "its reset brings Linux back in the same run" "$(tail -5 "$root/kexec.out")"
		timeout 30 "$hull" stop kexec > /dev/null 2>&1
		wait "$runner"
	else
		printf 'board: no Linux on a Malta tried: MALTA_LINUX names no kernel\n'
	fi
else
	printf 'board: no Malta tried: no qemu-system-mips (make qemu-mips) or no clang for MIPS\n'
fi

# Two Heltec WiFi LoRa 32s by radio, on Espressif's qemu built with hull's
# SX1276 (make esp-qemu-lora, LORA_QEMU) and firmware by Espressif's GCC
# (LORA_FW): the first sends "ping", the second answers "pong", each
# saying what it heard, the second hearing by DIO0's interrupt. A TTGO LoRa32 is the second, wired alike. Then a
# radio on a board without one refused at plan, and one with no such qemu
# refused at its start.
if [ -n "${LORA_FW:-}" ] && [ -n "${LORA_QEMU:-}" ] && [ -n "${esp:-}" ] && [ -L "$root/cache/hull/${esp##*/}" ]; then
	cp "$LORA_FW/lora-first.flash" "$root/la.fw"
	cp "$LORA_FW/lora-second.flash" "$root/lb.fw"
	cp "$LORA_FW/lora-s3.flash" "$root/ls.fw"
	cp "$LORA_FW/lora-v3.flash" "$root/lv.fw"
	# Placed, since three answer the ping at once and the air collides
	# packets that overlap (section 8.2): the TTGO 10 m off, -50 dBm at the
	# Heltec, the T3-S3 and the V3 300 m off, -94, so the TTGO's pong is the
	# 6 dB stronger and captured, and every board still hears the ping.
	printf '(machines\n  (la (backend pc) (source "image:./la.fw") (place (x 0) (y 0)) (tuning (pc (machine heltec-wifi-lora-32) (lora "field"))))\n  (lb (backend pc) (source "image:./lb.fw") (place (x 10) (y 0)) (tuning (pc (machine ttgo-lora32) (lora "field"))))\n  (ls (backend pc) (source "image:./ls.fw") (place (x 0) (y 300)) (tuning (pc (machine lilygo-t3-s3) (lora "field"))))\n  (lv (backend pc) (source "image:./lv.fw") (place (x 300) (y 0)) (tuning (pc (machine heltec-wifi-lora-32-v3) (lora "field")))))\n' \
		> "$root/lora.conf"
	# A core of its own: the machines are the core's, and it keeps the
	# environment it was started with, which names the qemu.
	mkdir -p "$root/run-lora"
	chmod 700 "$root/run-lora"
	# starts_air NAME SECONDS: the machines of NAME.conf, a line each, what
	# they say in NAME.out. The first pings once, three seconds after its
	# start, so it is started when the others say they listen: on a loaded
	# host one may still be in its boot ROM by then.
	starts_air() {
		sed 2d "$root/$1.conf" > "$root/$1-rest.conf"
		{ echo '(machines'; sed -n 2p "$root/$1.conf"; echo ')'; } > "$root/$1-first.conf"
		: > "$root/$1.out"
		runner=
		for part in rest first; do
			(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
				exec timeout -k 2 $(($2 + 60)) "$hull" run -f "$root/$1-$part.conf" >> "$root/$1.out" 2>&1) &
			runner="$runner $!"
			[ "$part" = rest ] || break
			tries=0
			until [ "$(grep -ac '| listening' "$root/$1.out")" -ge "$(grep -c '(backend pc)' "$root/$1-rest.conf")" ] ||
			      [ "$tries" -ge 120 ]; do
				tries=$((tries + 1))
				sleep 0.5
			done
		done
	}
	# Again where it was missed: the air may lose a packet.
	for try in 1 2 3; do
		starts_air "lora" 60
		tries=0
		until grep -q 'la | got pong' "$root/lora.out" 2> /dev/null || [ "$tries" -ge 60 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		for board in la lb ls lv; do
			XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop "$board" > /dev/null 2>&1
		done
		wait $runner
		grep -q 'la | got pong' "$root/lora.out" && break
	done
	cases=$((cases + 1))
	grep -q 'la | radio 12' "$root/lora.out" && grep -q 'lb | radio 12' "$root/lora.out" ||
		fail "a Heltec's firmware did not read its SX1276" "$(cat "$root/lora.out")"
	cases=$((cases + 1))
	grep -q 'lb | got ping' "$root/lora.out" ||
		fail "the TTGO LoRa32 did not hear the Heltec's ping" "$(cat "$root/lora.out")"
	cases=$((cases + 1))
	grep -q 'lb | heard by interrupt' "$root/lora.out" ||
		fail "the TTGO's DIO0 did not interrupt its CPU" "$(cat "$root/lora.out")"
	cases=$((cases + 1))
	grep -q 'la | got pong' "$root/lora.out" ||
		fail "the Heltec did not hear the TTGO's pong" "$(cat "$root/lora.out")"
	# And an ESP32-S3's SX1276 on its SPI2, a LilyGO T3-S3, on the same air.
	cases=$((cases + 1))
	grep -q 'ls | radio 12' "$root/lora.out" && grep -q 'ls | got ping' "$root/lora.out" ||
		fail "a T3-S3 did not read its SX1276 over SPI2 and hear the ping" "$(cat "$root/lora.out")"
	# And a Heltec V3's SX1262, by its commands, hearing the SX1276s: the
	# two chips' settings on one air.
	cases=$((cases + 1))
	grep -q 'lv | radio SX1261' "$root/lora.out" && grep -q 'lv | got ping' "$root/lora.out" ||
		fail "a Heltec V3 did not read its SX1262 and hear the SX1276's ping" "$(cat "$root/lora.out")"
	# Placed on their air (hull air NAME place, section 8.2), the radios
	# hear by distance: 100 m apart at 20 dBm, -80 dBm (PacketRssi 0x4d) by
	# log-distance loss, the SNR held at 10 dB (0x28); a Heltec V3's SX1262
	# 1 km off, -110 (RssiPkt 0xdc), 7 dB over the band's noise (0x1c); 20 km
	# apart, below an SF7 receiver's -123, the ping lost, as the air counts
	# it. Placed as soon as all run, before the first's ping three seconds on.
	ranged() { # DISTANCE V3_DISTANCE WAITS
		printf '(machines\n  (lc (backend pc) (source "image:./la.fw") (tuning (pc (machine heltec-wifi-lora-32) (lora "range"))))\n  (ld (backend pc) (source "image:./lb.fw") (tuning (pc (machine ttgo-lora32) (lora "range"))))\n  (le (backend pc) (source "image:./lv.fw") (tuning (pc (machine heltec-wifi-lora-32-v3) (lora "range")))))\n' \
			> "$root/range.conf"
		starts_air "range" 60
		tries=0
		until { XDG_RUNTIME_DIR=$root/run-lora "$hull" air range place lc 0 0 &&
		        XDG_RUNTIME_DIR=$root/run-lora "$hull" air range place ld "$1" 0 &&
		        XDG_RUNTIME_DIR=$root/run-lora "$hull" air range place le 0 "$2"; } > "$root/place.out" 2>&1 ||
		      [ "$tries" -ge 150 ]; do
			tries=$((tries + 1))
			sleep 0.1
		done
		placed_early=no
		grep -q 'l[de] | got ping' "$root/range.out" && placed_early=late
		tries=0
		until pongs=$(grep -c 'lc | got pong' "$root/range.out" 2> /dev/null); [ "${pongs:-0}" -ge 2 ] || [ "$tries" -ge "$3" ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		XDG_RUNTIME_DIR=$root/run-lora timeout 10 "$hull" segment lora-range > "$root/range.counts" 2>&1
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop lc > /dev/null 2>&1
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop ld > /dev/null 2>&1
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop le > /dev/null 2>&1
		wait $runner
	}
	ranged 100 1000 60
	cases=$((cases + 1))
	[ "$placed_early" = no ] && grep -q 'ld | rssi 4d snr 28' "$root/range.out" && grep -q 'lc | rssi 4d snr 28' "$root/range.out" ||
		fail "100 m apart, the radios did not hear each other at -80 dBm and 10 dB" \
			"placed: $placed_early $(cat "$root/place.out" "$root/range.out")"
	cases=$((cases + 1))
	grep -q 'le | rssi dc snr 1c' "$root/range.out" ||
		fail "1 km off, a Heltec V3's SX1262 did not hear the ping at -110 dBm and 7 dB" \
			"placed: $placed_early $(cat "$root/place.out" "$root/range.out")"
	ranged 20000 20000 20
	cases=$((cases + 1))
	[ "$placed_early" = no ] && grep -q 'lc | listening' "$root/range.out" && ! grep -q 'l[de] | got ping' "$root/range.out" &&
		grep -Eq '^ld +in .* lost=[1-9]' "$root/range.counts" ||
		fail "20 km apart, the ping was heard, or not counted lost" \
			"placed: $placed_early $(cat "$root/place.out" "$root/range.out" "$root/range.counts")"
	# And the SX1276 in FSK packet mode, the same firmware built with FSK:
	# 9.6 kbit/s, a four-byte sync word, a length byte and a CRC. 300 m
	# apart, -94 dBm both ways (RegRssiValue 0xbc, -it/2); 3 km apart,
	# -124 against the -113 an FSK receiver hears at that bitrate, lost.
	fsk_pair() { # DISTANCE WAITS
		cp "$LORA_FW/fsk-first.flash" "$root/fa.fw"
		cp "$LORA_FW/fsk-second.flash" "$root/fb.fw"
		printf '(machines\n  (fa (backend pc) (source "image:./fa.fw") (tuning (pc (machine heltec-wifi-lora-32) (lora "fsk"))))\n  (fb (backend pc) (source "image:./fb.fw") (tuning (pc (machine ttgo-lora32) (lora "fsk")))))\n' \
			> "$root/fsk.conf"
		starts_air "fsk" 60
		tries=0
		until { XDG_RUNTIME_DIR=$root/run-lora "$hull" air fsk place fa 0 0 &&
		        XDG_RUNTIME_DIR=$root/run-lora "$hull" air fsk place fb "$1" 0; } > "$root/place.out" 2>&1 ||
		      [ "$tries" -ge 150 ]; do
			tries=$((tries + 1))
			sleep 0.1
		done
		placed_early=no
		grep -q 'fb | got ping' "$root/fsk.out" && placed_early=late
		tries=0
		until grep -q 'fa | got pong' "$root/fsk.out" 2> /dev/null || [ "$tries" -ge "$2" ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		XDG_RUNTIME_DIR=$root/run-lora timeout 10 "$hull" segment lora-fsk > "$root/fsk.counts" 2>&1
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop fa > /dev/null 2>&1
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop fb > /dev/null 2>&1
		wait $runner
	}
	fsk_pair 300 60
	cases=$((cases + 1))
	[ "$placed_early" = no ] && grep -q 'fb | rssi bc' "$root/fsk.out" && grep -q 'fa | got pong' "$root/fsk.out" &&
		grep -q 'fa | rssi bc' "$root/fsk.out" ||
		fail "300 m apart, two SX1276s in FSK did not hear each other at -94 dBm" \
			"placed: $placed_early $(cat "$root/place.out" "$root/fsk.out")"
	fsk_pair 3000 16
	cases=$((cases + 1))
	[ "$placed_early" = no ] && grep -q 'fa | listening' "$root/fsk.out" && ! grep -q 'fb | got ping' "$root/fsk.out" &&
		grep -Eq '^fb +in .* lost=[1-9]' "$root/fsk.counts" ||
		fail "3 km apart, an FSK ping at 9.6 kbit/s was heard, or not counted lost" \
			"placed: $placed_early $(cat "$root/place.out" "$root/fsk.out" "$root/fsk.counts")"
	# Collisions (section 8.2): two boards that answer one ping at once,
	# each only the first packet it hears, a 32-byte pong 1.8 s on the air at SF12,
	# both 100 m from the pinger, -80 dBm each there: the pongs overlap,
	# neither is heard, and the pinger's way in counts both collided. With
	# one 1 km off, -110, the nearer's is 30 dB stronger and captures the
	# pinger, heard at -80 (PacketRssi 0x4d), the other counted collided.
	chorus() { # FAR_DISTANCE WAITS
		cp "$LORA_FW/lora-slow-once.flash" "$root/lo.fw"
		cp "$LORA_FW/lora-slow-first.flash" "$root/lf.fw"
		printf '(machines\n  (ca (backend pc) (source "image:./lf.fw") (tuning (pc (machine heltec-wifi-lora-32) (lora "chorus"))))\n  (cb (backend pc) (source "image:./lo.fw") (tuning (pc (machine heltec-wifi-lora-32) (lora "chorus"))))\n  (cc (backend pc) (source "image:./lo.fw") (tuning (pc (machine ttgo-lora32) (lora "chorus")))))\n' \
			> "$root/chorus.conf"
		starts_air "chorus" 150
		tries=0
		until { XDG_RUNTIME_DIR=$root/run-lora "$hull" air chorus place ca 0 0 &&
		        XDG_RUNTIME_DIR=$root/run-lora "$hull" air chorus place cb 100 0 &&
		        XDG_RUNTIME_DIR=$root/run-lora "$hull" air chorus place cc 0 "$1"; } > "$root/place.out" 2>&1 ||
		      [ "$tries" -ge 150 ]; do
			tries=$((tries + 1))
			sleep 0.1
		done
		placed_early=no
		grep -q 'c[bc] | got ping' "$root/chorus.out" && placed_early=late
		tries=0
		until { grep -q 'cb | got ping' "$root/chorus.out" && grep -q 'cc | got ping' "$root/chorus.out"; } 2> /dev/null ||
		      [ "$tries" -ge "$2" ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 6
		XDG_RUNTIME_DIR=$root/run-lora timeout 10 "$hull" segment lora-chorus > "$root/chorus.counts" 2>&1
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop ca > /dev/null 2>&1
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop cb > /dev/null 2>&1
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop cc > /dev/null 2>&1
		wait $runner
	}
	chorus 100 160
	cases=$((cases + 1))
	[ "$placed_early" = no ] && grep -q 'cb | got ping' "$root/chorus.out" && grep -q 'cc | got ping' "$root/chorus.out" &&
		! grep -q 'ca | got pong' "$root/chorus.out" && grep -Eq '^ca +in .* collided=2' "$root/chorus.counts" ||
		fail "two pongs at once and of equal strength were heard, or not counted collided" \
			"placed: $placed_early $(cat "$root/place.out" "$root/chorus.out" "$root/chorus.counts")"
	chorus 1000 160
	cases=$((cases + 1))
	[ "$placed_early" = no ] && grep -q 'ca | got pong, from one' "$root/chorus.out" &&
		grep -q 'ca | rssi 4d' "$root/chorus.out" && [ "$(grep -c 'ca | got pong' "$root/chorus.out")" -eq 1 ] &&
		grep -Eq '^ca +in .* collided=1' "$root/chorus.counts" ||
		fail "of two pongs at once 30 dB apart, the stronger did not capture the pinger" \
			"placed: $placed_early $(cat "$root/place.out" "$root/chorus.out" "$root/chorus.counts")"
	# Three boards on an air: AIR, then NAME FIRMWARE BOARD three times, the
	# first at 0 0, the second 300 m east, the third 300 m north; until the
	# first says "got pong", or WAITS half seconds.
	air_trio() { # AIR N1 FW1 B1 N2 FW2 B2 N3 FW3 B3 WAITS
		cp "$LORA_FW/$3.flash" "$root/$2.fw"
		cp "$LORA_FW/$6.flash" "$root/$5.fw"
		cp "$LORA_FW/$9.flash" "$root/${8}.fw"
		printf '(machines\n  (%s (backend pc) (source "image:./%s.fw") (tuning (pc (machine %s) (lora "%s"))))\n  (%s (backend pc) (source "image:./%s.fw") (tuning (pc (machine %s) (lora "%s"))))\n  (%s (backend pc) (source "image:./%s.fw") (tuning (pc (machine %s) (lora "%s")))))\n' \
			"$2" "$2" "$4" "$1" "$5" "$5" "$7" "$1" "$8" "$8" "${10}" "$1" > "$root/$1.conf"
		starts_air "$1" 60
		tries=0
		until { XDG_RUNTIME_DIR=$root/run-lora "$hull" air "$1" place "$2" 0 0 &&
		        XDG_RUNTIME_DIR=$root/run-lora "$hull" air "$1" place "$5" 300 0 &&
		        XDG_RUNTIME_DIR=$root/run-lora "$hull" air "$1" place "$8" 0 300; } > "$root/place.out" 2>&1 ||
		      [ "$tries" -ge 150 ]; do
			tries=$((tries + 1))
			sleep 0.1
		done
		placed_early=no
		grep -q "| got ping" "$root/$1.out" && placed_early=late
		tries=0
		until grep -q "$2 | got pong" "$root/$1.out" 2> /dev/null || [ "$tries" -ge "${11}" ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 2   # the third's chance to hear what it should not
		XDG_RUNTIME_DIR=$root/run-lora timeout 10 "$hull" segment "lora-$1" > "$root/$1.counts" 2>&1
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop "$2" > /dev/null 2>&1
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop "$5" > /dev/null 2>&1
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop "$8" > /dev/null 2>&1
		wait $runner
	}
	# A Heltec V3's SX1262 in GFSK at the SX1276's FSK settings -- 9.6
	# kbit/s, 9.6 kHz, sync word 2d d4 12 34, a length byte, CCITT's CRC --
	# hears an SX1276's ping 300 m off at -94 dBm (RssiSync 0xbc) and its
	# pong is heard alike; a V3 with a sync word one bit off hears neither.
	air_trio gfsk ga fsk-first heltec-wifi-lora-32 gv fsk-v3-right heltec-wifi-lora-32-v3 \
		gw fsk-v3-wrong heltec-wifi-lora-32-v3 60
	cases=$((cases + 1))
	[ "$placed_early" = no ] && grep -q 'gv | got ping' "$root/gfsk.out" && grep -q 'gv | rssi bc' "$root/gfsk.out" &&
		grep -q 'ga | got pong' "$root/gfsk.out" && grep -q 'ga | rssi bc' "$root/gfsk.out" ||
		fail "an SX1262 in GFSK and an SX1276 in FSK did not hear each other at -94 dBm" \
			"placed: $placed_early $(cat "$root/place.out" "$root/gfsk.out")"
	cases=$((cases + 1))
	grep -q 'gw | listening' "$root/gfsk.out" && ! grep -q 'gw | got\|gw | crc' "$root/gfsk.out" ||
		fail "an SX1262 with another sync word heard the FSK packets" "$(cat "$root/gfsk.out")"
	# Two SX1276s in OOK at the same settings hear each other at -94; a
	# third in FSK, all else alike, hears neither.
	air_trio ook oa ook-first heltec-wifi-lora-32 ob ook-second ttgo-lora32 of fsk-second ttgo-lora32 60
	cases=$((cases + 1))
	[ "$placed_early" = no ] && grep -q 'ob | got ping' "$root/ook.out" && grep -q 'ob | rssi bc' "$root/ook.out" &&
		grep -q 'oa | got pong' "$root/ook.out" && grep -q 'oa | rssi bc' "$root/ook.out" ||
		fail "two SX1276s in OOK did not hear each other at -94 dBm" \
			"placed: $placed_early $(cat "$root/place.out" "$root/ook.out")"
	cases=$((cases + 1))
	grep -q 'of | listening' "$root/ook.out" && ! grep -q 'of | got' "$root/ook.out" ||
		fail "an SX1276 in FSK heard an OOK packet" "$(cat "$root/ook.out")"
	# Collisions in FSK: two boards 300 m off answering one ping at once,
	# each pong 35 ms at 9.6 kbit/s and -94 dBm at the pinger, collide
	# there -- neither heard, both counted -- as LoRa's do. Tried up to three
	# times: on a busy host two boards may answer further apart than a pong
	# is long, and nothing has then met.
	fsk_met() {
		[ "$placed_early" = no ] && grep -q 'pb | got ping' "$root/fchorus.out" &&
			grep -q 'pc | got ping' "$root/fchorus.out" && ! grep -q 'pa | got pong' "$root/fchorus.out" &&
			grep -Eq '^pa +in .* collided=2' "$root/fchorus.counts"
	}
	cases=$((cases + 1))
	for tries in 1 2 3; do
		air_trio fchorus pa fsk-first heltec-wifi-lora-32 pb fsk-once ttgo-lora32 pc fsk-once ttgo-lora32 30
		fsk_met && break
	done
	fsk_met ||
		fail "two FSK pongs at once and of equal strength were heard, or not counted collided" \
			"placed: $placed_early $(cat "$root/place.out" "$root/fchorus.out" "$root/fchorus.counts")"
	# A TI CC1101 on an ESP32's VSPI, CS 5, GDO0 2, GDO2 4, as the SmartRC
	# library wires it, `(cc1101 NAME)`: boards on AIR, each "NAME FIRMWARE
	# BOARD KEY X Y", KEY lora or cc1101, placed as the plan says, until the
	# first says "got pong" or WAITS half seconds.
	cc_air() { # AIR WAITS ENTRY...
		air=$1
		waits=$2
		shift 2
		first=
		names=
		printf '(machines\n' > "$root/$air.conf"
		for entry in "$@"; do
			set -- $entry
			[ -n "$first" ] || first=$1
			names="$names $1"
			cp "$LORA_FW/$2.flash" "$root/$1.fw"
			printf '  (%s (backend pc) (source "image:./%s.fw") (place (x %s) (y %s)) (tuning (pc (machine %s) (%s "%s"))))\n' \
				"$1" "$1" "$5" "$6" "$3" "$4" "$air" >> "$root/$air.conf"
		done
		printf ')\n' >> "$root/$air.conf"
		starts_air "$air" 60
		tries=0
		until grep -q "$first | got pong" "$root/$air.out" 2> /dev/null || [ "$tries" -ge "$waits" ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 1   # a far one's chance to hear what it should not
		XDG_RUNTIME_DIR=$root/run-lora timeout 10 "$hull" segment "lora-$air" > "$root/$air.counts" 2>&1
		for name in $names; do
			XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop "$name" > /dev/null 2>&1
		done
		wait $runner
	}
	# A CC1101 and an SX1276 in FSK set alike -- 868 MHz, 9.6 kbit/s, 9.5
	# and 9.6 kHz, the sync word d3 91, a length byte, the IBM CRC -- 300 m
	# apart hear each other at -94 dBm: the CC1101's RSSI (-94 + 74) * 2,
	# 0xd8, the SX1276's RegRssiValue 0xbc; the CC1101 in RX after sending
	# (TXOFF_MODE) and IDLE after hearing (RXOFF_MODE), its CRC good by
	# GDO2. A CC1101 3 km off, below FSK's -113 dBm at 9.6 kbit/s, hears
	# nothing, the ping counted lost.
	cc_air ccfsk 60 "ka cc1101-first esp32-devkitc cc1101 0 0" "kb fsk-cc-second heltec-wifi-lora-32 lora 300 0" \
		"kc cc1101-second esp32-devkitc cc1101 0 3000"
	cases=$((cases + 1))
	grep -q 'ka | radio 00 14' "$root/ccfsk.out" ||
		fail "an ESP32's firmware did not read its CC1101's PARTNUM and VERSION" "$(cat "$root/ccfsk.out")"
	cases=$((cases + 1))
	grep -q 'kb | got ping' "$root/ccfsk.out" && grep -q 'kb | rssi bc' "$root/ccfsk.out" ||
		fail "an SX1276 in FSK did not hear a CC1101's ping at -94 dBm" "$(cat "$root/ccfsk.out")"
	cases=$((cases + 1))
	grep -q 'ka | got pong' "$root/ccfsk.out" && grep -q 'ka | crc good' "$root/ccfsk.out" &&
		grep -q 'ka | rssi d8' "$root/ccfsk.out" ||
		fail "a CC1101 did not hear an SX1276's FSK pong at -94 dBm, its CRC good" "$(cat "$root/ccfsk.out")"
	cases=$((cases + 1))
	grep -q 'ka | after tx 0d' "$root/ccfsk.out" && grep -q 'ka | after rx 01' "$root/ccfsk.out" ||
		fail "a CC1101 was not in RX after sending and IDLE after hearing, as MCSM1 says" "$(cat "$root/ccfsk.out")"
	cases=$((cases + 1))
	grep -q 'kc | listening' "$root/ccfsk.out" && ! grep -q 'kc | got' "$root/ccfsk.out" &&
		grep -Eq '^kc +in .* lost=[1-9]' "$root/ccfsk.counts" ||
		fail "a CC1101 3 km off heard the ping, or it was not counted lost" \
			"$(cat "$root/ccfsk.out" "$root/ccfsk.counts")"
	# Two CC1101s 300 m apart, both ways at -94 dBm.
	cc_air ccpair 60 "ma cc1101-first esp32-devkitc cc1101 0 0" "mb cc1101-second m5stack-core cc1101 300 0"
	cases=$((cases + 1))
	grep -q 'mb | got ping' "$root/ccpair.out" && grep -q 'mb | rssi d8' "$root/ccpair.out" &&
		grep -q 'ma | got pong' "$root/ccpair.out" && grep -q 'ma | rssi d8' "$root/ccpair.out" ||
		fail "two CC1101s did not hear each other at -94 dBm" "$(cat "$root/ccpair.out")"
	# And refused as it starts on a board whose VSPI is its SX1276's.
	printf '(machine (backend pc) (source "image:./ka.fw") (tuning (pc (machine heltec-wifi-lora-32) (cc1101 "x"))))\n' \
		> "$root/ccwrong.conf"
	cases=$((cases + 1))
	out=$(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" run -f "$root/ccwrong.conf" 2>&1)
	printf '%s\n' "$out" | grep -q "a CC1101 is on an ESP32's VSPI" ||
		fail "a CC1101 on a Heltec was not refused" "$out"
	# So is Bluetooth on a chip whose controller is not emulated.
	printf '(machine (backend pc) (source "image:./ka.fw") (bluetooth (air "x")) (tuning (pc (machine esp32c6))))\n' \
		> "$root/blewrong.conf"
	cases=$((cases + 1))
	out=$(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" run -f "$root/blewrong.conf" 2>&1)
	printf '%s\n' "$out" | grep -q "Bluetooth LE of an ESP32, C3 or S3" ||
		fail "Bluetooth on a C6 was not refused" "$out"
	printf '(machine (backend pc) (source "image:./la.fw") (tuning (pc (machine heltec-wifi-lora-32) (lora "field"))))\n' \
		> "$root/noqemu.conf"
	cases=$((cases + 1))
	out=$(cd "$root" && timeout 30 "$hull" run -f "$root/noqemu.conf" 2>&1)
	printf '%s\n' "$out" | grep -q 'make esp-qemu-lora' ||
		fail "a radio with no qemu built for it was not refused naming the build" "$out"
	# An S3's USB OTG, the same DWC2 core, by its PHY, matrix and wrap.
	usb_device esp32-s3-devkitc-1 "$LORA_FW/usb-s3.flash" usbs3 'session 00' 'session 01' 'irq 01'
	# Its second core, held from the start until the first lets it go by
	# SYSTEM's CORE_1_CONTROL_0, and starting at its vector each time.
	core1_device "$LORA_FW/core1-s3.flash"
else
	printf 'board: no LoRa tried: no xtensa-esp32-elf-gcc, no make esp-qemu-lora, or no ESP32 fetched\n'
fi
# A guest's access point that says goodbye to hull's station three seconds
# after its last beacon, as a driver making it anew does: the emulator, which
# has given it up by then, goes on, and joins it at its next beacon. It made
# a key of a network with no name, and ended there (hal9001, 2027-01-01).
if [ -n "${LORA_FW:-}" ] && [ -n "${LORA_QEMU:-}" ] && [ -n "${esp:-}" ] && [ -L "$root/cache/hull/${esp##*/}" ] &&
   [ -f "$LORA_FW/ap-late.flash" ]; then
	cp "$LORA_FW/ap-late.flash" "$root/late.fw"
	printf '(machine (source "image:./late.fw") (backend pc) (hostname "late") (network nat) (tuning (pc (machine esp32-devkitc) (wifi (station_password "board secret")))))\n' \
		> "$root/late.conf"
	mkdir -p "$root/run-lora"
	chmod 700 "$root/run-lora"
	(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
		exec timeout -k 2 90 "$hull" run -f "$root/late.conf" > "$root/late.out" 2>&1) &
	runner=$!
	tries=0
	until grep -q '^done' "$root/late.out" 2> /dev/null || ! kill -0 "$runner" 2> /dev/null || [ "$tries" -ge 120 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
	XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop late > /dev/null 2>&1
	wait $runner
	cases=$((cases + 1))
	tr -d '\r' < "$root/late.out" | grep -q '^goodbye' && tr -d '\r' < "$root/late.out" | grep -q '^done' &&
		[ "$(grep -c 'guest SoftAP late up' "$root/late.out")" -eq 2 ] ||
		fail "an access point's goodbye after its last beacon ended the emulator, or it was not joined again" \
			"$(tail -n 20 "$root/late.out")"
fi
# nRF24L01+s on ESP32s' VSPI (CSN 5, CE 4, IRQ 16), on one air by their
# places (section 8.2): a sender 5 m from a listener, -61 dBm at 0 dBm
# and 1 Mbit/s, its five packets of growing length (dynamic payloads)
# acknowledged -- TX_DS, each ACK with the listener's ack payload, of
# which the air may lose one and the packet be sent again -- and
# RPD set above -64; a second sender 300 m off, -114 against the -85 a
# receiver hears at 1 Mbit/s, retransmitting 15 times and saying MAX_RT,
# its packets counted lost at the listener. Each sends one packet by
# W_TX_PAYLOAD_NOACK last, TX_DS with no ACK; the near one's heard.
if [ -n "${LORA_FW:-}" ] && [ -n "${LORA_QEMU:-}" ] && [ -n "${esp:-}" ] && [ -L "$root/cache/hull/${esp##*/}" ] &&
   [ -f "$LORA_FW/nrf24-sender.flash" ]; then
	cp "$LORA_FW/nrf24-sender.flash" "$root/ns.fw"
	cp "$LORA_FW/nrf24-listener.flash" "$root/nl.fw"
	printf '(machines\n  (na (backend pc) (source "image:./ns.fw") (place (x 0) (y 0)) (tuning (pc (machine esp32-devkitc) (nrf24 "shed"))))\n  (nb (backend pc) (source "image:./nl.fw") (place (x 5) (y 0)) (tuning (pc (machine esp32) (nrf24 "shed"))))\n  (nc (backend pc) (source "image:./ns.fw") (place (x 300) (y 0)) (tuning (pc (machine esp32-devkitc) (nrf24 "shed")))))\n' \
		> "$root/nrf24.conf"
	mkdir -p "$root/run-lora"
	chmod 700 "$root/run-lora"
	(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
		exec timeout -k 2 90 "$hull" run -f "$root/nrf24.conf" > "$root/nrf24.out" 2>&1) &
	runner=$!
	tries=0
	until { grep -q 'na | done' "$root/nrf24.out" && grep -q 'nc | done' "$root/nrf24.out"; } 2> /dev/null ||
	      [ "$tries" -ge 150 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
	sleep 1
	XDG_RUNTIME_DIR=$root/run-lora timeout 10 "$hull" segment lora-shed > "$root/nrf24.counts" 2>&1
	XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop na > /dev/null 2>&1
	XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop nb > /dev/null 2>&1
	XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop nc > /dev/null 2>&1
	wait "$runner"
	cases=$((cases + 1))
	grep -q 'na | radio 0c 03' "$root/nrf24.out" && grep -q 'nb | radio 0c 03' "$root/nrf24.out" ||
		fail "an ESP32's firmware did not write and read its nRF24L01+" "$(cat "$root/nrf24.out")"
	cases=$((cases + 1))
	[ "$(grep -c 'na | sent [1-5] arc' "$root/nrf24.out")" -eq 5 ] && grep -q 'na | ack ack0' "$root/nrf24.out" &&
		[ "$(grep -c 'na | ack ack[0-4]' "$root/nrf24.out")" -ge 4 ] ||
		fail "5 m off, the sender's packets were not all acknowledged with ack payloads" "$(cat "$root/nrf24.out")"
	cases=$((cases + 1))
	grep -q 'nb | got ping 1 pipe 1 width 6 rpd 1' "$root/nrf24.out" &&
		grep -q 'nb | got ping 12345 pipe 1 width 10 rpd 1' "$root/nrf24.out" &&
		[ "$(grep -c 'nb | got ping' "$root/nrf24.out")" -eq 5 ] ||
		fail "the listener did not keep each packet once at its dynamic width, RPD set" "$(cat "$root/nrf24.out")"
	cases=$((cases + 1))
	[ "$(grep -c 'nc | max_rt [1-5] plos' "$root/nrf24.out")" -eq 5 ] && grep -q 'nc | max_rt 5 plos 5' "$root/nrf24.out" &&
		! grep -q 'nc | sent' "$root/nrf24.out" && grep -Eq '^nb +in .* lost=[1-9]' "$root/nrf24.counts" ||
		fail "300 m off, a sender did not say MAX_RT for each packet, or its packets were not counted lost" \
			"$(cat "$root/nrf24.out" "$root/nrf24.counts")"
	cases=$((cases + 1))
	grep -q 'na | noack sent' "$root/nrf24.out" && grep -q 'nc | noack sent' "$root/nrf24.out" &&
		[ "$(grep -c 'nb | got unanswered' "$root/nrf24.out")" -eq 1 ] ||
		fail "a no-ack packet was not sent without an ACK, or not heard once 5 m off" "$(cat "$root/nrf24.out")"
	# And on a board not wired for one, refused naming those that are.
	printf '(machine (backend pc) (source "image:./ns.fw") (tuning (pc (machine heltec-wifi-lora-32) (nrf24 "shed"))))\n' \
		> "$root/nrfheltec.conf"
	cases=$((cases + 1))
	out=$(cd "$root" && timeout 30 "$hull" run -f "$root/nrfheltec.conf" 2>&1)
	printf '%s\n' "$out" | grep -q 'nRF24L01+ is on esp32 and esp32-devkitc alone' ||
		fail "an nRF24L01+ on a Heltec was not refused" "$out"
	# Nor beside another radio on VSPI: a CC1101's CS is GPIO 5 as its
	# CSN is, a LoRa board's VSPI its SX1276's.
	printf '(machine (backend pc) (source "image:./ns.fw") (tuning (pc (machine esp32-devkitc) (nrf24 "shed") (cc1101 "shed"))))\n' \
		> "$root/nrfcc.conf"
	cases=$((cases + 1))
	out=$(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" run -f "$root/nrfcc.conf" 2>&1)
	printf '%s\n' "$out" | grep -q 'an nRF24L01+ and a CC1101 are both on' ||
		fail "an nRF24L01+ and a CC1101 on one ESP32 were not refused" "$out"
	printf '(machine (backend pc) (source "image:./ns.fw") (tuning (pc (machine heltec-wifi-lora-32) (nrf24 "shed") (lora "shed"))))\n' \
		> "$root/nrflora.conf"
	cases=$((cases + 1))
	out=$(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" run -f "$root/nrflora.conf" 2>&1)
	printf '%s\n' "$out" | grep -q 'a board has (lora NAME) or (nrf24 NAME), not both' ||
		fail "an nRF24L01+ beside a LoRa radio was not refused" "$out"
else
	printf 'board: no nRF24L01+ tried: no xtensa-esp32-elf-gcc, no make esp-qemu-lora, or no ESP32 fetched\n'
fi
# The WiFi needs no firmware built here, so not Espressif's GCC: the qemu
# make esp-qemu-lora builds, which carries lcgamboa's WiFi, and the
# published MicroPython image.
if [ -n "${LORA_QEMU:-}" ] && [ -n "${esp:-}" ] && [ -L "$root/cache/hull/${esp##*/}" ]; then
	mkdir -p "$root/run-lora"
	chmod 700 "$root/run-lora"
	# WPA2, (wifi (ssid S) (password P)): NAME BOARD FIRMWARE, a network of
	# the file's own naming joined by its password, and not by another,
	# which the firmware's own supplicant says is wrong; the password is on
	# no command line.
	joins_wpa() {
		run=$root/${4:-run-lora}
		printf '(machine (backend pc) (hostname "%s") (source "image:./%s") (network nat) %s(tuning (pc (machine %s) (wifi (ssid "home net") (password "correct, \\"horse")) (icount 3))))\n' \
			"$1" "$3" "${7:+(memory \"$7\") }" "$2" > "$root/$1.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$run XDG_DATA_HOME=${6:-$root/data} HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 200 "$hull" run -f "$root/$1.conf" > "$root/$1.out" 2>&1) &
		runner=$!
		tries=0
		until grep -aq 'MicroPython v' "$root/$1.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 2
		# The emulator is there to be seen, and what it was told is not.
		seen=$(ps -eo args= | grep -c 'wifi-file,value=[^ ]*[w]ifi.txt') lines=$(ps -eo args= | grep -c '[c]orrect, "horse')
		wrong=$(XDG_RUNTIME_DIR=$run timeout 400 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_wifi.py" "$hull" "$1" 'home net' 'battery staple' 2>&1)
		said=$(XDG_RUNTIME_DIR=$run timeout 400 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_wifi.py" "$hull" "$1" 'home net' 'correct, "horse' 2>&1)
		# By an address that is not eFuse's, as a station that has one for
		# each network joins, with a lease of its own.
		other=$(XDG_RUNTIME_DIR=$run timeout 400 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_wifi.py" "$hull" "$1" 'home net' 'correct, "horse' 020000123456 2>&1)
		# A C6's access filters, shut as the chip starts with them and
		# ESP-IDF opens them: its radio then reaches no memory, and hears
		# nothing, its refusal in the filter's own registers.
		case $2 in
		esp32-c6*)
			{
				printf "import machine;m=machine.mem32;m[0x600990c4]=2;print('shut',w.scan(),hex(m[0x600990e0]));m[0x600990c4]=0;print('open',len(w.scan()))\r"
				tries=0
				until grep -aq '^open ' "$root/$1.out" || [ "$tries" -ge 100 ]; do
					tries=$((tries + 1))
					sleep 0.5
				done
			} | XDG_RUNTIME_DIR=$run timeout 60 "$hull" exec "$1" -- console > /dev/null 2>&1
			cases=$((cases + 1))
			[ "$(tr -d '\r' < "$root/$1.out" | sed -n 's/^\(shut\|open\) /\1 /p' | tr '\n' ' ')" = "shut [] 0x130001 open 4 " ] ||
				fail "a C6's radio is refused its memory while HP_APM's filter is on" "$(tail -5 "$root/$1.out")"
			;;
		esac
		XDG_RUNTIME_DIR=$run timeout 30 "$hull" stop "$1" > /dev/null 2>&1
		wait "$runner"
		cases=$((cases + 4))
		printf '%s\n' "$other" | grep -q '^address 020000123456' && printf '%s\n' "$other" | grep -q '^wifi True 10\.0\.2\.16' ||
			fail "WPA2 is joined by an address the station was given, on $2" "$other"
		printf '%s\n' "$wrong" | grep -q "^wifi False 0\.0\.0\.0 ${5:-202}" || fail "a wrong WPA2 password is refused, on $2" "$wrong"
		printf '%s\n' "$said" | grep -q '^wifi True 10\.0\.2\.15' || fail "WPA2 is joined by its password, on $2" "$said"
		[ "$seen" -ge 1 ] && [ "$lines" = 0 ] || fail "the WPA2 password is in a file, on no command line" "$seen emulators, $lines lines with it"
		# Sealed by the keys the driver put in its MAC's table, on every
		# chip but the ESP8266, whose table was never looked for.
		case $2 in
		d1-mini) ;;
		*)
			cases=$((cases + 1))
			grep -aq "CCMP: the MAC's key slot [0-9]* holds a key for .*, cipher 3" "$root/$1.out" &&
				! grep -aq 'CCMP: .* dropped' "$root/$1.out" ||
				fail "WPA2's frames are sealed by the MAC's key table, on $2" "$(grep -a 'CCMP' "$root/$1.out" | tail -5)"
			;;
		esac
	}
	# WPA3, (wifi (ssid S) (password P) (security wpa3|transition)): NAME
	# BOARD FIRMWARE SECURITY, the access point's SAE on P-256 and its AKM 8
	# handshake with protected management frames: the firmware's own
	# supplicant joins by the password, and is told WRONG_PASSWORD by
	# another, SAE's confirm not verifying.
	joins_sae() {
		printf '(machine (backend pc) (hostname "%s") (source "image:./%s") (network nat) (tuning (pc (machine %s) (wifi (ssid "home net") (password "correct horse") (security %s)) (icount 3))))\n' \
			"$1" "$3" "$2" "$4" > "$root/$1.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora XDG_DATA_HOME=$root/data HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 240 "$hull" run -f "$root/$1.conf" > "$root/$1.out" 2>&1) &
		runner=$!
		tries=0
		until grep -aq 'MicroPython v' "$root/$1.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 2
		# The right one first: after a failed SAE, ESP-IDF keeps off the
		# access point for a while, as WPA2 has it do of nothing.
		said=$(XDG_RUNTIME_DIR=$root/run-lora timeout 400 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_wifi.py" "$hull" "$1" 'home net' 'correct horse' 2>&1)
		wrong=$(XDG_RUNTIME_DIR=$root/run-lora timeout 400 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_wifi.py" "$hull" "$1" 'home net' 'battery staple' 2>&1)
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop "$1" > /dev/null 2>&1
		wait "$runner"
		cases=$((cases + 2))
		printf '%s\n' "$wrong" | grep -q '^wifi False 0\.0\.0\.0 202' &&
			grep -aq 'WPA3: the station.s confirm does not verify' "$root/$1.out" ||
			fail "a wrong password is refused by SAE, $4, on $2" "$wrong
$(grep -a 'esp32_wifi' "$root/$1.out" | tail -5)"
		printf '%s\n' "$said" | grep -q '^wifi True 10\.0\.2\.15' && grep -aq 'WPA3: SAE done' "$root/$1.out" &&
			grep -aq 'WPA3: the station has its keys' "$root/$1.out" ||
			fail "$4 is joined by SAE and its password, on $2" "$said
$(grep -a 'esp32_wifi' "$root/$1.out" | tail -5)"
	}
	# reads_i2c NAME MACHINE IMAGE SCL SDA [RUN [DATA]]: the parts on its bus,
	# set from here and read by MicroPython, and what it draws read back.
	reads_i2c() {
		run=$root/${6:-run-lora}
		printf '(machine (backend pc) (hostname "%s") (source "image:./%s") (tuning (pc (machine %s) (icount 3) (i2c (device (type sht31)) (device (type bme280)) (device (type at24c256)) (device (type ssd1306))))))\n' \
			"$1" "$3" "$2" > "$root/$1.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$run XDG_DATA_HOME=${7:-$root/data} HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 280 "$hull" run -f "$root/$1.conf" > "$root/$1.out" 2>&1) &
		runner=$!
		tries=0
		until grep -aq 'MicroPython v' "$root/$1.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 2
		said=$(XDG_RUNTIME_DIR=$run timeout 190 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_i2c.py" "$hull" "$1" "$root/$1.out" "$4" "$5" 2>&1)
		XDG_RUNTIME_DIR=$run timeout 30 "$hull" stop "$1" > /dev/null 2>&1
		wait "$runner"
		cases=$((cases + 1))
		[ "$said" = "scan ['0x3c', '0x44', '0x50', '0x76']
eeprom b'kept'
sht31 -12.5 87.5
bme280 31.3 987.5
display 32 ' ██               ▀██     ▀██' {'▄'}" ] || fail "the sensors, EEPROM and display on the I2C bus of $2" "$said"
	}
	# mounts NAME MACHINE IMAGE BUS SELECT ARGUMENTS: MicroPython's
	# machine.SDCard, ESP-IDF's sdspi or sdmmc beneath it, of ARGUMENTS, on an
	# SD card, SELECT empty on sdmmc.
	mounts() {
		name=$1
		machine=$2
		printf '(machine (backend pc) (hostname "%s") %s (source "image:./%s") (tuning (pc (machine %s) (icount 3) (spi (device (type sd_card) (name card) (bus %s) %s (size "4G"))))))\n' \
			"$name" "$(case $machine in esp32s3*) echo '(memory "8M")' ;; esac)" "$3" "$machine" "$4" "${5:+(select $5)}" > "$root/$name.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 280 "$hull" run -f "$root/$name.conf" > "$root/$name.out" 2>&1) &
		runner=$!
		tries=0
		until grep -aq 'MicroPython v' "$root/$name.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 2
		said=$(XDG_RUNTIME_DIR=$root/run-lora timeout 200 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_card.py" "$hull" "$name" "$root/$name.out" card "$6" 2>&1)
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop "$name" > /dev/null 2>&1
		wait "$runner"
		cases=$((cases + 1))
		if [ "$4" = sdmmc ]; then
			[ "$said" = "before ['card sdhc 8388608']
info (4294967296, 512)
fat []
file 30000 True 32768
after ['card sdhc 8388608']" ] || fail "an SD card on the SDMMC pins of $machine, and a FAT made on it" "$said"
			return
		fi
		[ "$(printf '%s\n' "$said" | sed 's/[0-9]* read, [0-9]* written/N read, N written/')" = \
			"before ['card sdhc 8388608', 'state waiting', 'blocks N read, N written, 0 refused']
info (4294967296, 512)
fat []
file 30000 True 32768
after ['card sdhc 8388608', 'state ready', 'blocks N read, N written, 0 refused']
out ['state absent'] False
in ['hull.txt']" ] || fail "an SD card on the SPI of $machine, a FAT made on it, taken out and put back" "$said"
	}
	# draws NAME MACHINE IMAGE DISPLAY KIND TURN SPI SCK MOSI CS DC RESET
	# LIGHT SPARE: MicroPython draws on the board's colour display, DISPLAY its
	# (spi ...) or nothing for the board's own, and `hull screenshot` is
	# looked at where each block is to be.
	draws() {
		name=$1
		machine=$2
		printf '(machine (backend pc) (hostname "%s") %s (source "image:./%s") (tuning (pc (machine %s) (icount 3) %s)))\n' \
			"$name" "$([ "$machine" = esp32s3 ] && echo '(memory "8M")')" "$3" "$machine" "$4" > "$root/$name.conf"
		shift 4
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 280 "$hull" run -f "$root/$name.conf" > "$root/$name.out" 2>&1) &
		runner=$!
		tries=0
		until grep -aq 'MicroPython v' "$root/$name.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 2
		said=$(XDG_RUNTIME_DIR=$root/run-lora timeout 200 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_display.py" "$hull" "$name" "$root/$name.out" "$root/$name.png" "$@" 2>&1)
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop "$name" > /dev/null 2>&1
		wait "$runner"
		while read -r what wanted; do
			cases=$((cases + 1))
			printf '%s\n' "$said" | grep -qxF "$what $wanted" ||
				fail "a colour display, $1, on $machine: $what is not \`$wanted'" "$said"
		done <<'SEEN'
held glass 240 240 display asleep backlight 0 %
off glass 240 240 display off backlight 0 % 240x240 000000
red glass 240 240 display on backlight 25 % 240x240 ff0000 ff0000 000000 000000
turned 240x240 00ff00 00ff00 000000 000000
bits 240x240 0000ff 0000ff 000000 ffff00 8888ff
inverted 240x240 00ffff ffffff
scrolled 240x240 0000ff 0000ff 000000 ff0000
asleep glass 240 240 display asleep backlight 25 % 240x240 000000
dark glass 240 240 display on backlight 0 % 240x240 000000
kept glass 240 240 display on backlight 100 % 240x240 ff0000
elsewhere glass 240 240 display on backlight 100 % unheard: the bus is on other pins than its clock and data
back glass 240 240 display off backlight 100 %
SEEN
	}
	# inks NAME MACHINE IMAGE DISPLAY SPI SCK MOSI CS DC RESET BUSY: MicroPython
	# on the board's e-paper, as `draws` on a colour display.
	inks() {
		name=$1
		machine=$2
		printf '(machine (backend pc) (hostname "%s") %s (source "image:./%s") (tuning (pc (machine %s) (icount 3) %s)))\n' \
			"$name" "$([ "$machine" = esp32s3 ] && echo '(memory "8M")')" "$3" "$machine" "$4" > "$root/$name.conf"
		shift 4
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 280 "$hull" run -f "$root/$name.conf" > "$root/$name.out" 2>&1) &
		runner=$!
		tries=0
		until grep -aq 'MicroPython v' "$root/$name.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 2
		said=$(XDG_RUNTIME_DIR=$root/run-lora timeout 200 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_epaper.py" "$hull" "$name" "$root/$name.out" "$root/$name.png" "$@" 2>&1)
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop "$name" > /dev/null 2>&1
		wait "$runner"
		while read -r what wanted; do
			cases=$((cases + 1))
			printf '%s\n' "$said" | grep -qxF "$what $wanted" ||
				fail "an e-paper on $machine: $what is not \`$wanted'" "$said"
		done <<'SEEN'
new glass 122 250 display idle refreshes 0 full, 0 partial 122x250 808080 808080
full True 0 glass 122 250 display idle refreshes 1 full, 0 partial 122x250 ffffff 000000 000000 ffffff ffffff
partial True glass 122 250 display idle refreshes 1 full, 1 partial 122x250 000000 000000 000000 ffffff
ghost 1 122x250 ffffff 000000
cleared 1 122x250 ffffff ffffff
lost 1 122x250 ffffff 000000 ffffff
asleep 1 glass 122 250 display asleep refreshes 4 full, 2 partial 122x250 000000 ffffff
woken 0 122x250 000000 000000 ffffff
broken 0 glass 122 250 display idle refreshes 5 full, 3 partial 122x250 808080 808080
SEEN
	}
	# reads_onewire NAME MACHINE IMAGE PIN [RUN [DATA]]: three thermometers
	# on one line, found and read by MicroPython's own driver.
	reads_onewire() {
		run=$root/${5:-run-lora}
		printf '(machine (backend pc) (hostname "%s") (source "image:./%s") (tuning (pc (machine %s) (icount 3) (onewire (device (type ds18b20) (pin %s)) (device (type ds18s20) (pin %s) (name boiler)) (device (type ds1822) (pin %s) (address "22-0123456789ab"))))))\n' \
			"$1" "$3" "$2" "$4" "$4" "$4" > "$root/$1.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$run XDG_DATA_HOME=${6:-$root/data} HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 280 "$hull" run -f "$root/$1.conf" > "$root/$1.out" 2>&1) &
		runner=$!
		tries=0
		until grep -aq 'MicroPython v' "$root/$1.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 2
		said=$(XDG_RUNTIME_DIR=$run timeout 190 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_onewire.py" "$hull" "$1" "$root/$1.out" "$4" 2>&1)
		XDG_RUNTIME_DIR=$run timeout 30 "$hull" stop "$1" > /dev/null 2>&1
		wait "$runner"
		for what in listed found before measured coarse unplugged plugged; do
			cases=$((cases + 1))
			printf '%s\n' "$said" | grep -qx "$what right" ||
				fail "thermometers on a 1-Wire line of $2: $what" "$said"
		done
	}
	# reads_buses NAME MACHINE IMAGE SDA SCL [SECOND]: an SHT31 on a bus on two
	# pins, which MicroPython's SoftI2C works, read as hull has set it; with
	# SECOND, "SDA,SCL" of the second controller, a BME280 found there.
	reads_buses() {
		if [ -n "${6:-}" ]; then
			printf '(machine (backend pc) (hostname "%s") (source "image:./%s") (tuning (pc (machine %s) (icount 3) (i2c (device (type sht31) (bus "gpio%s-%s")) (device (type bme280) (bus "i2c1"))))))\n' \
				"$1" "$3" "$2" "$4" "$5" > "$root/$1.conf"
		else
			printf '(machine (backend pc) (hostname "%s") (source "image:./%s") (tuning (pc (machine %s) (icount 3) (i2c (device (type sht31) (bus "gpio%s-%s"))))))\n' \
				"$1" "$3" "$2" "$4" "$5" > "$root/$1.conf"
		fi
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora XDG_DATA_HOME=$root/data HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 200 "$hull" run -f "$root/$1.conf" > "$root/$1.out" 2>&1) &
		runner=$!
		tries=0
		until grep -aq 'MicroPython v' "$root/$1.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 2
		said=$(XDG_RUNTIME_DIR=$root/run-lora timeout 150 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_buses.py" \
			"$hull" "$1" "$root/$1.out" "$4" "$5" ${6:+"$6"} 2>&1)
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop "$1" > /dev/null 2>&1
		wait "$runner"
		cases=$((cases + 1))
		want="pins ['0x44']
sht31 33.5"
		[ -z "${6:-}" ] || want="$want
second ['0x76']"
		[ "$said" = "$want" ] || fail "parts on a bus on two pins${6:+ and on the second controller}, on $2" "$said"
	}
	# cuts_power NAME MACHINE IMAGE [RUN [DATA [reset]]]: its power going in the
	# middle of a flash operation as it writes files.
	cuts_power() {
		run=$root/${4:-run-lora}
		printf '(machine (backend pc) (hostname "%s") (source "image:./%s") (tuning (pc (machine %s) (icount 3))))\n' \
			"$1" "$3" "$2" > "$root/$1.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$run XDG_DATA_HOME=${5:-$root/data} HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 280 "$hull" run -f "$root/$1.conf" > "$root/$1.out" 2>&1) &
		runner=$!
		tries=0
		until grep -aq 'MicroPython v' "$root/$1.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 2
		said=$(XDG_RUNTIME_DIR=$run timeout 250 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_cut.py" "$hull" "$1" "$root/$1.out" "${6:-}" 2>&1)
		XDG_RUNTIME_DIR=$run timeout 30 "$hull" stop "$1" > /dev/null 2>&1
		wait "$runner"
		cases=$((cases + 1))
		[ "$said" = "cut MicroPython v
files True True${6:+
reset rst:0x3 (LP_SW_HPSYS) MicroPython v}" ] || fail "the power goes in the middle of a flash operation of $2" "$said"
	}
	# Each under (icount 3): by wall time a loaded host had the chips' own
	# watchdogs reset them, three times in the suite's first day of these.
	# An ESP32's WiFi, (nic wifi): MicroPython's published image for the
	# ESP32, fetched once and checked, its station joining the open access
	# point hull's patched qemu models, by the console, and given an
	# address by the board's NAT.
	mp=${BUILD_DIR:?}/test/board-data/ESP32_GENERIC-20250415-v1.25.0.bin
	mkdir -p "${BUILD_DIR:?}/test/board-data"
	[ -f "$mp" ] || curl -fsS -m 200 -o "$mp.part" \
		https://micropython.org/resources/firmware/ESP32_GENERIC-20250415-v1.25.0.bin &&
		mv "$mp.part" "$mp" 2> /dev/null
	if [ -f "$mp" ] &&
	   printf '1eb1a88473e32aa6a4d45dc1b5b6ad40bc1f06128e7aa8548e438cfa4633da1b  %s\n' "$mp" |
	   sha256sum -c --quiet > /dev/null 2>&1; then
		# Its image is from 0x1000, the bootloader's place; the flash is whole.
		python3 -I -c '
import sys
d = open(sys.argv[1], "rb").read()
img = b"\xff" * 0x1000 + d
open(sys.argv[2], "wb").write(img + b"\xff" * (4 * 1024 * 1024 - len(img)))' "$mp" "$root/mp.fw"
		printf '(machine (backend pc) (hostname "mp") (source "image:./mp.fw") (network nat) (tuning (pc (machine heltec-wifi-lora-32) (nic wifi) (icount 3))))\n' \
			> "$root/mp.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 120 "$hull" run -f "$root/mp.conf" > "$root/mp.out" 2>&1) &
		runner=$!
		tries=0
		until grep -aq 'MicroPython v' "$root/mp.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 2
		said=$(XDG_RUNTIME_DIR=$root/run-lora timeout 400 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_wifi.py" "$hull" mp 2>&1)
		# ADC1 through SENS, GPIO36 driven and GPIO39 not, and the die's
		# thermometer, raw: 25 degrees C as its Fahrenheit.
		pins=$(XDG_RUNTIME_DIR=$root/run-lora timeout 20 "$hull" exec mp -- adc 0 2048 2>&1)
		adc=$(XDG_RUNTIME_DIR=$root/run-lora timeout 60 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/say.py" "$hull" mp "$root/mp.out" 20 \
			"import esp32; from machine import ADC, Pin; print('read', ADC(Pin(36)).read(), ADC(Pin(39)).read(), esp32.raw_temperature())" \
			'^read [0-9]+ [0-9]+ [0-9]+$' 2>&1)
		# ADC2 through SENS, the WiFi stopped first, which holds it: GPIO13
		# (2.4) driven in steps, 3000 whatever its attenuation, and GPIO4
		# (2.0) at 1650 mV, 1884 at 11 dB by ESP-IDF's line fitting at the
		# nominal 1100 mV reference and the top of 0 dB's range, 4095.
		pins="$pins $(XDG_RUNTIME_DIR=$root/run-lora timeout 20 "$hull" exec mp -- adc 2.4 3000 2>&1)"
		pins="$pins $(XDG_RUNTIME_DIR=$root/run-lora timeout 20 "$hull" exec mp -- adc 2.0 1650mV 2>&1)"
		adc2=$(XDG_RUNTIME_DIR=$root/run-lora timeout 60 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/say.py" "$hull" mp "$root/mp.out" 20 \
			"import network; network.WLAN(network.STA_IF).active(False); from machine import ADC, Pin; print('adc2', ADC(Pin(13)).read(), ADC(Pin(4), atten=ADC.ATTN_11DB).read(), ADC(Pin(4), atten=ADC.ATTN_0DB).read())" \
			'^adc2 [0-9]+ [0-9]+ [0-9]+$' 2>&1)
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop mp > /dev/null 2>&1
		wait "$runner"
		cases=$((cases + 3))
		printf '%s\n' "$said" | grep -q '^wifi True 10\.0\.2\.15' ||
			fail "an ESP32 running MicroPython did not join the WiFi and get an address" "$said"
		printf '%s\n' "$adc" | grep -qx 'read 2048 0 77' ||
			fail "an ESP32's ADC1 and thermometer read what hull drives them with" "$pins $adc"
		printf '%s\n' "$adc2" | grep -qx 'adc2 3000 1884 4095' ||
			fail "an ESP32's ADC2 read what hull drives it with, in steps and in mV by its attenuation" \
				"$pins $adc2
$(tr -d '\r' < "$root/mp.out" | tail -n 8)"
		# Its console asked for the moment the machine is there, before its
		# flash is made: waited for, where it was refused.
		printf '(machine (backend pc) (hostname "early") (source "image:./mp.fw") (tuning (pc (machine esp32-devkitc) (icount 3))))\n' \
			> "$root/early.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU exec timeout -k 2 90 "$hull" run -f early.conf > "$root/early.out" 2>&1) &
		early=$!
		until XDG_RUNTIME_DIR=$root/run-lora "$hull" ps 2> /dev/null | grep -q '^early ' || ! kill -0 "$early" 2> /dev/null; do
			sleep 0.02
		done
		(sleep 30) | XDG_RUNTIME_DIR=$root/run-lora timeout 32 "$hull" exec early -- console > "$root/early.said" 2>&1
		cases=$((cases + 1))
		grep -aq 'MicroPython v' "$root/early.said" ||
			fail "a board's console asked for as it starts is not given" "$(cat "$root/early.said")"
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop early > /dev/null 2>&1
		wait "$early"
		joins_wpa mpw heltec-wifi-lora-32 mp.fw
		joins_sae mp3 esp32-devkitc mp.fw wpa3
		joins_sae mpt esp32-devkitc mp.fw transition
		encrypted mpx esp32-devkitc mp.fw esp32
		signed "$mp"
		reads_buses mpb2 esp32-devkitc mp.fw 21 22 25,26
		# Its flash damaged from power-on, (flash (worn 610) (flips 600x4)):
		# the zeroed sector 600 comes up with four bits set, the worn 610's
		# erase leaves bits clear and its write bits set, 620 is sound; and
		# `flash runaway 20` programs on from the page last written.
		python3 -I -c '
import sys
d = bytearray(open(sys.argv[1], "rb").read())
d[600 * 4096:601 * 4096] = bytes(4096)
open(sys.argv[2], "wb").write(d)' "$root/mp.fw" "$root/mpf.fw"
		printf '(machine (backend pc) (hostname "mpf") (source "image:./mpf.fw") (tuning (pc (machine esp32-devkitc) (icount 3) (flash (worn 610) (flips 600x4)))))\n' \
			> "$root/mpf.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora XDG_DATA_HOME=$root/data HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 200 "$hull" run -f "$root/mpf.conf" > "$root/mpf.out" 2>&1) &
		runner=$!
		tries=0
		until grep -aq 'MicroPython v' "$root/mpf.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 2
		said=$(XDG_RUNTIME_DIR=$root/run-lora timeout 150 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_flash.py" \
			"$hull" mpf "$root/mpf.out" 600 610 620 2>&1)
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop mpf > /dev/null 2>&1
		wait "$runner"
		cases=$((cases + 1))
		erased=$(printf '%s\n' "$said" | sed -n 's/^worn erased //p')
		written=$(printf '%s\n' "$said" | sed -n 's/^worn written //p')
		{ printf '%s\n' "$said" | grep -qx 'flipped 4' && printf '%s\n' "$said" | grep -qx 'good written 4096' &&
		  [ "${erased:-x}" -ge 1000 ] 2> /dev/null && [ "$erased" -lt 4096 ] &&
		  [ "${written:-x}" -ge 1000 ] 2> /dev/null && [ "$written" -lt 4096 ] &&
		  printf '%s\n' "$said" | grep -qx 'runaway 0 16 1024' &&
		  grep -aq 'ran away, 20 pages from' "$root/mpf.out" &&
		  grep -aq 'block 600 came up with 4 of 4 bits flipped' "$root/mpf.out"; } ||
			fail "an ESP32's flash with a worn sector and lost bits, as MicroPython reads it" "$said"
		# A W25N01GV SPI NAND on its SPI2, (nand ...), as ESP-IDF's
		# spi_nand_flash works it: block 3 marked bad by its factory, block 6's
		# first page programmed and come up a bit short, which its ECC
		# corrects, block 7 all programmed and 400 bits short, more than one
		# in a sector of most pages, which it cannot.
		python3 -I -c '
import sys
page = 2112; block = 64 * page
d = bytearray(b"\xff" * (1024 * block))
d[6 * block:6 * block + 2048] = bytes(2048)
d[7 * block:8 * block] = bytes(block)
open(sys.argv[1], "wb").write(d)' "$root/nand.img"
		printf '(machine (backend pc) (hostname "mpn") (source "image:./mp.fw") (tuning (pc (machine esp32-devkitc) (icount 3) (seed 1) (nand (image "./nand.img") (bad 3) (flips 6x1 7x400)))))\n' \
			> "$root/mpn.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora XDG_DATA_HOME=$root/data HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 200 "$hull" run -f "$root/mpn.conf" > "$root/mpn.out" 2>&1) &
		runner=$!
		tries=0
		until grep -aq 'MicroPython v' "$root/mpn.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 2
		said=$(XDG_RUNTIME_DIR=$root/run-lora timeout 150 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_nand.py" \
			"$hull" mpn "$root/mpn.out" 3 6 7 2>&1)
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop mpn > /dev/null 2>&1
		wait "$runner"
		rm -f "$root/nand.img"
		cases=$((cases + 1))
		failed=$(printf '%s\n' "$said" | sed -n 's/^failed \([0-9]*\) \([0-9]*\)$/\1 \2/p')
		{ printf '%s\n' "$said" | grep -qx 'id efaa21 124 24' &&
		  printf '%s\n' "$said" | grep -qx 'locked 4' &&
		  printf '%s\n' "$said" | grep -qx 'bad 0000' &&
		  printf '%s\n' "$said" | grep -qx 'written 0 0 0 True' &&
		  printf '%s\n' "$said" | grep -qx 'corrected 16 True' &&
		  [ "${failed%% *}" -ge 30 ] 2> /dev/null && [ "${failed#* }" -ge 1 ] &&
		  [ $((${failed%% *} + ${failed#* })) -le 64 ] &&
		  printf '%s\n' "$said" | grep -qx 'bad erase 4' &&
		  printf '%s\n' "$said" | grep -qx 'unchecked 0 False' &&
		  grep -aq 'w25n01gv: 1 blocks marked bad by the factory' "$root/mpn.out"; } ||
			fail "an ESP32's W25N01GV NAND, its bad block, its ECC and its lost bits, as MicroPython reads them" "$said"
		# A dip of its supply, `supply dip`: with ESP-IDF's brown-out
		# detector on, as its bootloader sets it, the board resets and its
		# ROM says why; with it off, as a battery unit has it, nothing catches
		# the dip and the flash runs away, as (flash (runaway ...)) says.
		printf '(machine (backend pc) (hostname "mpd") (source "image:./mp.fw") (tuning (pc (machine esp32-devkitc) (icount 3) (seed 1) (flash (runaway (pages 4))))))\n' \
			> "$root/mpd.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora XDG_DATA_HOME=$root/data HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 200 "$hull" run -f "$root/mpd.conf" > "$root/mpd.out" 2>&1) &
		runner=$!
		tries=0
		until grep -aq 'MicroPython v' "$root/mpd.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		XDG_RUNTIME_DIR=$root/run-lora timeout 20 "$hull" exec mpd -- supply dip > /dev/null 2>&1
		tries=0
		until [ "$(grep -ac 'MicroPython v' "$root/mpd.out")" -ge 2 ] || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 1
		printf 'import machine; machine.mem32[0x3ff480d4] = 0\r' |
			XDG_RUNTIME_DIR=$root/run-lora timeout 10 "$hull" exec mpd -- console > /dev/null 2>&1
		sleep 2
		XDG_RUNTIME_DIR=$root/run-lora timeout 20 "$hull" exec mpd -- supply dip > /dev/null 2>&1
		sleep 2
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop mpd > /dev/null 2>&1
		wait "$runner"
		cases=$((cases + 1))
		{ grep -aq "caught by the board's brown-out reset" "$root/mpd.out" &&
		  grep -aq 'rst:0xf (RTCWDT_BROWN_OUT_RESET)' "$root/mpd.out" &&
		  grep -aq 'nothing catching it: the flash runs away' "$root/mpd.out" &&
		  grep -aq 'ran away, 4 pages from' "$root/mpd.out"; } ||
			fail "an ESP32's supply dip, caught by its brown-out reset and then, with that off, running its flash away" \
			     "$(grep -a 'supply\|ran away\|rst:' "$root/mpd.out")"
		# `hull cuts`: an update by MicroPython at each boot -- a file written
		# beside the old and renamed over it, then a file `done` -- the power
		# cut in operations 99, 101 and 103, and what each booted. The rename
		# is the update's 100th operation: a cut in it or before boots the
		# old, one after it the new, and there is no 105th.
		if timeout -k 5 600 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_update.py" "$LORA_QEMU" \
			"$root/mp.fw" "$root/upd.fw" > "$root/upd.made" 2>&1; then
			printf '(machine (backend pc) (source "image:./upd.fw") (tuning (pc (machine esp32-devkitc) (icount 3) (seed 1))))\n' \
				> "$root/upd.conf"
			said=$(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora XDG_DATA_HOME=$root/data HULL_ESP_LORA_QEMU=$LORA_QEMU \
				timeout -k 5 900 "$hull" cuts -f "$root/upd.conf" --boots old 'booted old' --boots new 'booted new' \
				--from 99 --every 2 --before 60 2>&1)
			cases=$((cases + 1))
			{ printf '%s\n' "$said" | grep -q '^cut 99: old$' &&
			  printf '%s\n' "$said" | grep -q '^cut 101: new$' &&
			  printf '%s\n' "$said" | grep -q '^cut 105: no such operation within 60 s' &&
			  printf '%s\n' "$said" | grep -q '^hull cuts: 99 to 103: old 1, new 2, nothing 0$' &&
			  ! ls "$root"/.upd.conf.cut-* > /dev/null 2>&1; } ||
				fail "hull cuts: an update cut before its rename boots the old, after it the new" "$said"
		else
			cases=$((cases + 1))
			fail "the updating MicroPython image could not be made" "$(cat "$root/upd.made")"
		fi
		# `hull fleet`: units of a board whose firmware turned its brown-out
		# reset off, each a life of 30 s, then its supply cycled. Every dip
		# running the whole flash away, a dip a second, is a dead unit, the
		# bootloader finding no application; a supply that never dips is a
		# live one. Each
		# verdict holds whatever the host's load, which sets how many dips a
		# life has and not whether one comes.
		if timeout -k 5 600 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_update.py" "$LORA_QEMU" \
			"$root/mp.fw" "$root/unit.fw" fleet > "$root/unit.made" 2>&1; then
			for verdict in dead alive; do
				case $verdict in
				dead)  supply='(supply (dip_every "1s") (runaway_percent 100)) (flash (runaway (pages 16384) (from any) (writing garbage)))' ;;
				alive) supply='' ;;
				esac
				printf '(machine (backend pc) (source "image:./unit.fw") (tuning (pc (machine esp32-devkitc) (icount 3) %s)))\n' \
					"$supply" > "$root/unit.conf"
				said=$(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora XDG_DATA_HOME=$root/data HULL_ESP_LORA_QEMU=$LORA_QEMU \
					timeout -k 5 300 "$hull" fleet -f "$root/unit.conf" --units 1 --for 30 --after 30 --alive '^up' 2>&1)
				status=$?
				cases=$((cases + 1))
				case $verdict in
				dead)  { [ "$status" -eq 1 ] && printf '%s\n' "$said" | grep -q '^unit 1: dead, not up 30 s after' &&
				         printf '%s\n' "$said" | grep -q '^hull fleet: 1 of 1 units dead'; } ||
				           fail "hull fleet: a unit whose flash ran away is dead after a power cycle" "$status $said" ;;
				alive) { [ "$status" -eq 0 ] && printf '%s\n' "$said" | grep -q '^unit 1: alive, up ' &&
				         printf '%s\n' "$said" | grep -q '^hull fleet: 0 of 1 units dead'; } ||
				           fail "hull fleet: a unit whose flash held is alive after a power cycle" "$status $said" ;;
				esac
			done
		else
			cases=$((cases + 1))
			fail "the fleet's MicroPython image could not be made" "$(cat "$root/unit.made")"
		fi
		# (ram_percent 100): a dip nothing catches -- the fleet's firmware
		# having turned the brown-out reset off -- flips bits of the ESP32's
		# DRAM as well, stores made below the voltage the chip works at.
		if [ -s "$root/unit.fw" ]; then
			printf '(machine (backend pc) (hostname "ramg") (source "image:./unit.fw") (tuning (pc (machine esp32-devkitc) (icount 3) (seed 3) (supply (dip_every "1000s") (ram_percent 100)))))\n' \
				> "$root/ramg.conf"
			(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora XDG_DATA_HOME=$root/data HULL_ESP_LORA_QEMU=$LORA_QEMU \
				exec timeout -k 2 200 "$hull" run -f "$root/ramg.conf" > "$root/ramg.out" 2>&1) &
			runner=$!
			tries=0
			until grep -aq '^up' "$root/ramg.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
				tries=$((tries + 1))
				sleep 0.5
			done
			XDG_RUNTIME_DIR=$root/run-lora timeout 20 "$hull" exec ramg -- supply dip > /dev/null 2>&1
			tries=0
			until grep -aq 'flipped [1-8] bits\? of RAM' "$root/ramg.out" 2> /dev/null || [ "$tries" -ge 40 ]; do
				tries=$((tries + 1))
				sleep 0.5
			done
			XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop ramg > /dev/null 2>&1
			wait "$runner"
			cases=$((cases + 1))
			grep -aq 'flipped [1-8] bits\? of RAM, the first at 0x3ff[a-f][0-9a-f]*' "$root/ramg.out" ||
				fail "an ESP32's dip, nothing catching it, flipping bits of its DRAM" \
				     "$(grep -a 'supply\|rst:\|^up' "$root/ramg.out")"
			# `supply cycle`, the power off and on, as a battery changed: a
			# power-on, as the chip's POR makes one -- the ROM says POWERON,
			# MicroPython's machine.reset_cause() is 1, and its RTC memory,
			# written before, is gone with the power.
			printf '(machine (backend pc) (hostname "pwr") (source "image:./unit.fw") (tuning (pc (machine esp32-devkitc) (icount 3) (seed 2))))\n' \
				> "$root/pwr.conf"
			(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora XDG_DATA_HOME=$root/data HULL_ESP_LORA_QEMU=$LORA_QEMU \
				exec timeout -k 2 200 "$hull" run -f "$root/pwr.conf" > "$root/pwr.out" 2>&1) &
			runner=$!
			tries=0
			until grep -aq '^up' "$root/pwr.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
				tries=$((tries + 1))
				sleep 0.5
			done
			printf 'import machine; machine.RTC().memory(b"kept"); print("stored", machine.RTC().memory())\r' |
				XDG_RUNTIME_DIR=$root/run-lora timeout 10 "$hull" exec pwr -- console > /dev/null 2>&1
			tries=0
			until grep -aq "^stored b'kept'" "$root/pwr.out" 2> /dev/null || [ "$tries" -ge 40 ]; do
				tries=$((tries + 1))
				sleep 0.5
			done
			XDG_RUNTIME_DIR=$root/run-lora timeout 20 "$hull" exec pwr -- supply cycle > /dev/null 2>&1
			tries=0
			until [ "$(grep -ac '^up' "$root/pwr.out")" -ge 2 ] || [ "$tries" -ge 120 ]; do
				tries=$((tries + 1))
				sleep 0.5
			done
			printf 'import machine; print("after", machine.reset_cause(), machine.RTC().memory())\r' |
				XDG_RUNTIME_DIR=$root/run-lora timeout 10 "$hull" exec pwr -- console > /dev/null 2>&1
			tries=0
			until grep -aq '^after ' "$root/pwr.out" 2> /dev/null || [ "$tries" -ge 40 ]; do
				tries=$((tries + 1))
				sleep 0.5
			done
			XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop pwr > /dev/null 2>&1
			wait "$runner"
			cases=$((cases + 1))
			{ grep -aq "^stored b'kept'" "$root/pwr.out" &&
			  [ "$(grep -ac '^rst:0x1 (POWERON_RESET)' "$root/pwr.out")" -ge 2 ] &&
			  grep -aq "^after 1 b''" "$root/pwr.out"; } ||
				fail "an ESP32's supply cycled: a power-on, its RTC memory gone" \
				     "$(grep -a 'rst:\|^stored\|^after\|power off' "$root/pwr.out")"
		fi
		# The board itself the access point, WPA2, joined from hull's side by
		# station_password, and a port forwarded to a server on it.
		printf '(machine (backend pc) (hostname "mpa2") (source "image:./mp.fw") (network nat) (ports (port (host 8099) (guest 80))) (tuning (pc (machine esp32-devkitc) (wifi (station_password "board secret")) (icount 3))))\n' \
			> "$root/mpa2.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 240 "$hull" run -f "$root/mpa2.conf" > "$root/mpa2.out" 2>&1) &
		runner=$!
		said=$(XDG_RUNTIME_DIR=$root/run-lora timeout 200 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_ap.py" "$hull" mpa2 "$root/mpa2.out" 8099 'board secret' 2>&1)
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop mpa2 > /dev/null 2>&1
		wait "$runner"
		cases=$((cases + 1))
		printf '%s\n' "$said" | grep -qx "got 30000, heard b'hello board'" ||
			fail "an ESP32's own WPA2 access point is joined and served through" "$said"
		# The same access point hidden, its beacons naming no network: found
		# by a probe request for station_ssid and joined by it.
		printf '(machine (backend pc) (hostname "mpah") (source "image:./mp.fw") (network nat) (ports (port (host 8093) (guest 80))) (tuning (pc (machine esp32-devkitc) (wifi (station_password "board secret") (station_ssid "board")) (icount 3))))\n' \
			> "$root/mpah.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 240 "$hull" run -f "$root/mpah.conf" > "$root/mpah.out" 2>&1) &
		runner=$!
		said=$(XDG_RUNTIME_DIR=$root/run-lora timeout 200 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_ap.py" "$hull" mpah "$root/mpah.out" 8093 'board secret' hidden 2>&1)
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop mpah > /dev/null 2>&1
		wait "$runner"
		cases=$((cases + 1))
		{ printf '%s\n' "$said" | grep -qx "got 30000, heard b'hello board'" &&
		  grep -aq 'guest SoftAP board answered its probe' "$root/mpah.out"; } ||
			fail "an ESP32's own hidden access point is probed for by station_ssid, joined and served through" \
			     "$said$(grep -a 'esp32_wifi: guest SoftAP' "$root/mpah.out")"
		# Its own Ethernet MAC and a LAN8720, (nic emac), by Espressif's
		# driver: the link, an address, and the MAC of the chip's fuses,
		# which is their first and three.
		printf '(machine (backend pc) (hostname "mpe") (source "image:./mp.fw") (network nat) (tuning (pc (machine esp32-devkitc) (nic emac) (icount 3))))\n' \
			> "$root/mpe.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 180 "$hull" run -f "$root/mpe.conf" > "$root/mpe.out" 2>&1) &
		runner=$!
		tries=0
		until grep -aq 'MicroPython v' "$root/mpe.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 2
		{
			sleep 1
			printf 'import network, machine, time; from machine import Pin\r'
			sleep 2
			printf 'l = network.LAN(mdc=Pin(23), mdio=Pin(18), power=None, phy_type=network.PHY_LAN8720, phy_addr=1); l.active(True)\r'
			sleep 4
			tries=0
			until tr -d '\r' < "$root/mpe.out" | grep -aq '^lan True 10' || [ "$tries" -ge 30 ]; do
				tries=$((tries + 1))
				printf "print('lan', l.isconnected(), l.ifconfig()[0], l.config('mac')[5] - machine.unique_id()[5])\r"
				sleep 2
			done
		} | XDG_RUNTIME_DIR=$root/run-lora timeout 100 "$hull" exec mpe -- console > /dev/null 2>&1
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop mpe > /dev/null 2>&1
		wait "$runner"
		cases=$((cases + 1))
		tr -d '\r' < "$root/mpe.out" | grep -Eaqx 'lan True 10\.0\.2\.15 (3|-253)' ||
			fail "an ESP32's own Ethernet came up and got an address" "$(tail -8 "$root/mpe.out")"
		reads_onewire mpo esp32-devkitc mp.fw 21
		mounts mpc esp32-devkitc mp.fw spi3 5 'slot=2, sck=18, miso=19, mosi=23, cs=5'
		mounts mpm esp32-cam mp.fw sdmmc '' 'slot=1, width=4'
		draws mpl esp32 mp.fw '(spi (device (type ili9341) (bus spi3) (clock 18) (data 23) (select 5) (dc 16) (reset 22) (light 4) (name lcd) (width 240) (height 240)))' \
			ili9341 0 2 18 23 5 16 22 4 21
		inks mpe esp32 mp.fw '(spi (device (type ssd1680) (bus spi3) (clock 18) (data 23) (select 5) (dc 16) (reset 22) (busy 4) (name paper)))' \
			2 18 23 5 16 22 4
		# Asleep: light and deep by the timer, the RTC's memory kept, and
		# deep until a pin is driven, on a board that asked for no radio.
		python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_sound.py" heard "$root/heard.wav"
		printf '(machine (backend pc) (hostname "mps") (source "image:./mp.fw") (tuning (pc (machine esp32-devkitc) (speaker "./mps.wav") (microphone "./heard.wav") (icount 3))))\n' \
			> "$root/mps.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 480 "$hull" run -f "$root/mps.conf" > "$root/mps.out" 2>&1) &
		runner=$!
		tries=0
		until grep -aq 'MicroPython v' "$root/mps.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 2
		sends_pulses mps esp32 18 "an ESP32"
		plays_and_hears mps esp32 18 19 23 "an ESP32"
		said=$(XDG_RUNTIME_DIR=$root/run-lora timeout 200 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_ticks.py" "$hull" mps "$root/mps.out" 2>&1)
		cases=$((cases + 1))
		printf '%s\n' "$said" | grep -qx 'ticks right' ||
			fail "an ESP32 asleep under (icount N) has each of its timer's ticks from a host that is late" "$said"
		said=$(XDG_RUNTIME_DIR=$root/run-lora timeout 200 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_sleep.py" "$hull" mps 2>&1)
		pins=$(XDG_RUNTIME_DIR=$root/run-lora timeout 20 "$hull" exec mps -- pin 40 1 2>&1)
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop mps > /dev/null 2>&1
		wait "$runner"
		cases=$((cases + 5))
		printf '%s\n' "$said" | grep -qx 'light is True True' || fail "an ESP32 sleeps lightly as long as asked" "$said"
		printf '%s\n' "$said" | grep -qx "deep DEEPSLEEP_RESET True is True True b'kept'" ||
			fail "an ESP32 sleeps deeply, wakes by its timer, and its RTC memory is kept" "$said"
		printf '%s\n' "$said" | grep -qx "pin held ''" || fail "a pin not at its level wakes nothing" "$said"
		printf '%s\n' "$said" | grep -qx 'pin DEEPSLEEP_RESET is True 0' || fail "hull's pin wakes an ESP32" "$said"
		printf '%s\n' "$pins" | grep -q 'N from 0 to 39' || fail "a pin there is not is refused" "$pins"
		# Two on one segment by WiFi: each joins the access point in its
		# own qemu, which is bridged onto the segment, so a datagram from
		# one reaches the other over the air and the wire between.
		cp "$root/mp.fw" "$root/mpb.fw"
		printf '(machines\n  (mpa (backend pc) (source "image:./mp.fw") (segments "air") (tuning (pc (machine heltec-wifi-lora-32) (nic wifi) (icount 3))))\n  (mpb (backend pc) (source "image:./mpb.fw") (segments "air") (tuning (pc (machine heltec-wifi-lora-32) (nic wifi) (icount 3)))))\n' \
			> "$root/air.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 200 "$hull" run -f "$root/air.conf" > "$root/air.out" 2>&1) &
		runner=$!
		tries=0
		until [ "$(grep -ac 'MicroPython v' "$root/air.out" 2> /dev/null)" -ge 2 ] || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 2
		# A jumbo frame first, as a vm of a larger MTU sends: not an access
		# point's to carry, and the emulators of both ended by it once.
		XDG_RUNTIME_DIR=$root/run-lora timeout 10 "$hull" segment air inject all \
			frame="ffffffffffff0200000000990800$(printf '45%.0s' $(seq 3000))" > /dev/null 2>&1
		XDG_RUNTIME_DIR=$root/run-lora timeout 10 "$hull" segment air capture all in "$root/air.pcap" frames=20000 > /dev/null 2>&1
		said=$(XDG_RUNTIME_DIR=$root/run-lora timeout 170 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_wire.py" "$hull" mpa mpb 2>&1)
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop mpa > /dev/null 2>&1
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop mpb > /dev/null 2>&1
		wait "$runner"
		cases=$((cases + 1))
		printf '%s\n' "$said" | grep -q "^heard b'over the air'" ||
			fail "two ESP32s on one segment by WiFi did not hear each other" "$said"
		cases=$((cases + 1))
		lengths=$(whole "$root/air.pcap" 2>&1)
		[ "$lengths" = 'longest 1514' ] ||
			fail "two ESP32s' frames on a segment were not as long as their packets, a full one 1514" "$lengths"
	else
		printf 'board: no WiFi tried: MicroPython for the ESP32 not fetched\n'
	fi
	# An ESP32-C6 with firmware not ours: MicroPython's published image
	# starts, which wants the ADC, and reads what its input is told.
	c6=${BUILD_DIR:?}/test/board-data/ESP32_GENERIC_C6-20250415-v1.25.0.bin
	[ -f "$c6" ] || curl -fsS -m 200 -o "$c6.part" \
		https://micropython.org/resources/firmware/ESP32_GENERIC_C6-20250415-v1.25.0.bin &&
		mv "$c6.part" "$c6" 2> /dev/null
	if [ -f "$c6" ] && printf '6b5c2898dd07f7a6a7372715808613f5b3244a2e871ece37ed9b5a9ed3ae4878  %s\n' "$c6" | sha256sum -c --quiet > /dev/null 2>&1; then
		python3 -I -c '
import sys
d = open(sys.argv[1], "rb").read()
open(sys.argv[2], "wb").write(d + b"\xff" * (4 * 1024 * 1024 - len(d)))' "$c6" "$root/c6mp.fw"
		python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_sound.py" heard "$root/heard.wav"
		printf '(machine (backend pc) (hostname "c6mp") (source "image:./c6mp.fw") (tuning (pc (machine esp32c6) (speaker "./c6mp.wav") (microphone "./heard.wav") (icount 3))))\n' \
			> "$root/c6mp.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 700 "$hull" run -f "$root/c6mp.conf" > "$root/c6mp.out" 2>&1) &
		runner=$!
		tries=0
		until grep -aq 'MicroPython v' "$root/c6mp.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 2
		pins=$(XDG_RUNTIME_DIR=$root/run-lora timeout 20 "$hull" exec c6mp -- adc 2 2048 2>&1)
		{
			sleep 1
			printf "from machine import ADC, Pin; print('read', ADC(Pin(2)).read_u16(), ADC(Pin(3)).read_u16())\r"
			tries=0
			until tr -d '\r' < "$root/c6mp.out" | grep -aq '^read ' || [ "$tries" -ge 80 ]; do
				tries=$((tries + 1))
				sleep 0.5
			done
		} | XDG_RUNTIME_DIR=$root/run-lora timeout 60 "$hull" exec c6mp -- console > /dev/null 2>&1
		random=$(XDG_RUNTIME_DIR=$root/run-lora timeout 60 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/say.py" "$hull" c6mp "$root/c6mp.out" 20 \
			"import os; print('random', os.urandom(16) != os.urandom(16))" '^random (True|False)$' 2>&1)
		said=$(XDG_RUNTIME_DIR=$root/run-lora timeout 100 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_pin.py" "$hull" c6mp "$root/c6mp.out" 2>&1)
		bus=$(XDG_RUNTIME_DIR=$root/run-lora timeout 200 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_bus.py" "$hull" c6mp dma wifi 2>&1)
		cases=$((cases + 4))
		printf '%s\n' "$bus" | grep -qx 'dma is 00000000 00000001 00430001 00000000' ||
			fail "a C6's DMA is refused, and let through, as its APM says" "$bus"
		printf '%s\n' "$bus" | grep -q '^wifi is True \[\]' || fail "a C6's WiFi does not start and find nothing" "$bus"
		printf '%s\n' "$bus" | grep -qx 'clock is 80000000 160000000' || fail "a C6's clock is not what it was set to" "$bus"
		printf '%s\n' "$bus" | grep -qxF 'i2c found []' || fail "a C6's I2C controller does not scan an empty bus" "$bus"
		steady=$(XDG_RUNTIME_DIR=$root/run-lora timeout 250 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_adc.py" "$hull" c6mp 2>&1)
		timer=$(XDG_RUNTIME_DIR=$root/run-lora timeout 250 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_timer.py" "$hull" c6mp 2>&1)
		# Asleep and woken, by the timer and by a pin's EXT1.
		sends_pulses c6mp esp32c6 18 "an ESP32-C6"
		plays_and_hears c6mp esp32c6 18 19 20 "an ESP32-C6"
		slept=$(XDG_RUNTIME_DIR=$root/run-lora timeout 200 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_sleep.py" "$hull" c6mp ext1 2>&1)
		sar=$(XDG_RUNTIME_DIR=$root/run-lora timeout 250 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_sar.py" "$hull" c6mp c6 2>&1)
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop c6mp > /dev/null 2>&1
		wait "$runner"
		of_today esp32-devkitc esp32 ESP32_GENERIC \
			2dbfed98d7895a896ff414814df8383fc8fc1754fa455f45d4d8f333cb161000 4096
		of_today esp32-c3-devkitm-1 esp32c3 ESP32_GENERIC_C3 \
			2970f02578c50e232845329b60ceb1b8266eed88f7a7a798d9ec1c30de9674f8 0
		of_today esp32-c6-devkitc-1 esp32c6 ESP32_GENERIC_C6 \
			f6aff3321bc1cbb8d34f12a588e8b14370063896476b6ca14f2a93ca6eb58d8c 0
		of_today esp32-s3-devkitc-1 esp32s3 ESP32_GENERIC_S3 \
			b3a9bae9e8332f247f21723e3a485beac378523121b508f35d778f7a48ee4ad6 0
		sar_offsets c6 "$sar"
		cases=$((cases + 3))
		printf '%s\n' "$said" | grep -qx 'pin 1 0 1, interrupts 2' || fail "a C6's pin is pressed, read and interrupts" "$said"
		cases=$((cases + 3))
		printf '%s\n' "$slept" | grep -qx 'light is True True' || fail "an ESP32-C6 sleeps lightly as long as asked" "$slept"
		printf '%s\n' "$slept" | grep -qx "deep SLEEP_WAKEUP True is True True b'kept'" ||
			fail "an ESP32-C6 sleeps deeply, wakes by its timer, and its RTC memory is kept" "$slept"
		{ printf '%s\n' "$slept" | grep -qx "pin held ''" && printf '%s\n' "$slept" | grep -qx 'pin SLEEP_WAKEUP is True 0'; } ||
			fail "an ESP32-C6 sleeps until a pin wakes it" "$slept"
		cases=$((cases + 1))
		[ "$random" = 'random True' ] || fail "an ESP32-C6's random numbers differ" "$random"
		grep -aq 'ESP32C6 module with ESP32C6' "$root/c6mp.out" ||
			fail "MicroPython's own image did not start on an ESP32-C6" "$(tail -5 "$root/c6mp.out")"
		tr -d '\r' < "$root/c6mp.out" | grep -aqx 'read 32776 0' ||
			fail "a C6's ADC did not read what hull drove its input with" "$pins $(tail -5 "$root/c6mp.out")"
		# Its ADC sampling by its own timer and the DMA: a ring gone round, its
		# rate, a sine, and a list that ends.
		cases=$((cases + 4))
		f=0x40100100
		printf '%s\n' "$steady" | grep -qxF "ring is [True, True, True, True] True ['$f', '$f', '$f', '$f'] True" ||
			fail "a C6's ADC does not fill a ring of blocks by DMA" "$steady"
		printf '%s\n' "$steady" | grep -q '^rate is True True ' || fail "a C6's ADC does not sample at the rate it was set to" "$steady"
		printf '%s\n' "$steady" | grep -Eqx 'sine is 100[0-9] (299[0-9]|3000) [45]' || fail "a C6's ADC does not read a sine" "$steady"
		printf '%s\n' "$steady" | grep -qxF "end is ['0x40080080', '0x40080080'] 0x12 True" ||
			fail "a C6's DMA does not stop at its list's end and say so" "$steady"
		# Its system timer read in a tight loop under icount keeps time with
		# the firmware's own clock: 0.945 when each read lost its part tick.
		cases=$((cases + 1))
		printf '%s\n' "$timer" | grep -Eq '^systimer moved [0-9]+ [0-9]+ (0\.9[89][0-9]*|1\.0[0-2][0-9]*|1\.0|1)$' ||
			fail "a C6's system timer read in a loop under icount falls behind" "$timer"
		# A guest's SoftAP reached from the host side, as hal9001 asked: qemu
		# run bare, its WiFi NIC on a UDP netdev, and the model's host station
		# (02:53:36:30:00:02) taking a lease from MicroPython's DHCP server on
		# its open access point, then pinging it.
		if [ -n "${LORA_QEMU:-}" ] && [ -x "$(dirname "$LORA_QEMU")/qemu-system-riscv32" ]; then
			cases=$((cases + 1))
			said=$(timeout -k 5 280 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/softap_client.py" \
				"$(dirname "$LORA_QEMU")/qemu-system-riscv32" "$root/c6mp.fw" 2>&1)
			{ printf '%s\n' "$said" | grep -qx 'lease 192\.168\.4\.[0-9]*' &&
			  printf '%s\n' "$said" | grep -qx 'ping 192\.168\.4\.1 ok'; } ||
				fail "the host side did not join a C6's SoftAP, take a lease and ping it" "$said"
			# And WPA2 beside its station, on a WPA2 network itself: two
			# group keys of one id in its MAC, its DHCP server's offer a
			# broadcast sealed by the station's under 0.90-071 (hal9001).
			cases=$((cases + 1))
			said=$(timeout -k 5 400 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/softap_client.py" --beside-station \
				"$(dirname "$LORA_QEMU")/qemu-system-riscv32" "$root/c6mp.fw" 2>&1)
			{ printf '%s\n' "$said" | grep -qx 'lease 192\.168\.4\.[0-9]*' &&
			  printf '%s\n' "$said" | grep -qx 'ping 192\.168\.4\.1 ok'; } ||
				fail "the host side did not take a lease from a C6's WPA2 SoftAP beside its WPA2 station" "$said"
		else
			printf 'board: no SoftAP client tried: ESP_QEMU_LORA names no qemu with a riscv32 beside it\n'
		fi
		# Its WiFi with a network there, on the access point the ESP32 and
		# C3 have: WPA2, two of them on a segment, and it the access point.
		cached c6c esp32c6 c6mp.fw c6
		renews c6r esp32c6 c6mp.fw
		encrypted c6x esp32c6 c6mp.fw c6
		joins_wpa c6w esp32-c6-devkitc-1 c6mp.fw
		reads_i2c c6i esp32-c6-devkitc-1 c6mp.fw 6 7
		reads_onewire c6o esp32-c6-devkitc-1 c6mp.fw 11
		mounts c6sd esp32-c6-devkitc-1 c6mp.fw spi2 7 'slot=2, sck=4, miso=5, mosi=6, cs=7'
		draws c6l waveshare-esp32c6-lcd-1-3 c6mp.fw '' st7789 0 1 7 6 14 15 21 22 4
		inks c6e esp32c6 c6mp.fw '(spi (device (type ssd1680) (bus spi2) (clock 7) (data 6) (select 14) (dc 15) (reset 21) (busy 22) (name paper)))' \
			1 7 6 14 15 21 22
		reads_buses c6s esp32-c6-devkitc-1 c6mp.fw 2 3
		# A C6's supply dipping, `supply dip`: ESP-IDF's bootloader turns its
		# brown-out detector on (LP_ANA_BOD_MODE0_CNTL), so the dip resets it
		# and MicroPython starts again.
		printf '(machine (backend pc) (hostname "c6d") (source "image:./c6mp.fw") (tuning (pc (machine esp32-c6-devkitc-1) (icount 3) (seed 1))))\n' \
			> "$root/c6d.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora XDG_DATA_HOME=$root/data HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 200 "$hull" run -f "$root/c6d.conf" > "$root/c6d.out" 2>&1) &
		runner=$!
		tries=0
		until grep -aq 'MicroPython v' "$root/c6d.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		XDG_RUNTIME_DIR=$root/run-lora timeout 20 "$hull" exec c6d -- supply dip > /dev/null 2>&1
		tries=0
		until [ "$(grep -ac 'MicroPython v' "$root/c6d.out")" -ge 2 ] || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop c6d > /dev/null 2>&1
		wait "$runner"
		cases=$((cases + 1))
		{ grep -aq "caught by the board's brown-out reset" "$root/c6d.out" &&
		  [ "$(grep -ac 'MicroPython v' "$root/c6d.out")" -ge 2 ]; } ||
			fail "an ESP32-C6's supply dip, caught by its brown-out reset" "$(grep -a 'supply\|rst:\|MicroPython' "$root/c6d.out")"
		# A C6's supply cycled: a power-on, as on an ESP32 -- the ROM says
		# POWERON, MicroPython's machine.reset_cause() is 1, its RTC memory
		# gone with the power.
		printf '(machine (backend pc) (hostname "c6p") (source "image:./c6mp.fw") (tuning (pc (machine esp32-c6-devkitc-1) (icount 3) (seed 2))))\n' \
			> "$root/c6p.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora XDG_DATA_HOME=$root/data HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 200 "$hull" run -f "$root/c6p.conf" > "$root/c6p.out" 2>&1) &
		runner=$!
		tries=0
		until grep -aq 'MicroPython v' "$root/c6p.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 2
		printf 'import machine; machine.RTC().memory(b"kept"); print("stored", machine.RTC().memory())\r' |
			XDG_RUNTIME_DIR=$root/run-lora timeout 10 "$hull" exec c6p -- console > /dev/null 2>&1
		tries=0
		until grep -aq "^stored b'kept'" "$root/c6p.out" 2> /dev/null || [ "$tries" -ge 40 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		XDG_RUNTIME_DIR=$root/run-lora timeout 20 "$hull" exec c6p -- supply cycle > /dev/null 2>&1
		tries=0
		until [ "$(grep -ac 'MicroPython v' "$root/c6p.out")" -ge 2 ] || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 2
		printf 'import machine; print("after", machine.reset_cause(), machine.RTC().memory())\r' |
			XDG_RUNTIME_DIR=$root/run-lora timeout 10 "$hull" exec c6p -- console > /dev/null 2>&1
		tries=0
		until grep -aq '^after ' "$root/c6p.out" 2> /dev/null || [ "$tries" -ge 40 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop c6p > /dev/null 2>&1
		wait "$runner"
		cases=$((cases + 1))
		{ grep -aq "^stored b'kept'" "$root/c6p.out" &&
		  [ "$(grep -ac '^rst:0x1 (POWERON)' "$root/c6p.out")" -ge 2 ] &&
		  grep -aq "^after 1 b''" "$root/c6p.out"; } ||
			fail "an ESP32-C6's supply cycled: a power-on, its RTC memory gone" \
			     "$(grep -a 'rst:\|^stored\|^after\|power off' "$root/c6p.out")"
		cuts_power c6p esp32-c6-devkitc-1 c6mp.fw run-lora "$root/data" reset
		cp "$root/c6mp.fw" "$root/c6b.fw"
		printf '(machines\n  (c6x (backend pc) (source "image:./c6mp.fw") (segments "air6") (tuning (pc (machine esp32-c6-devkitc-1) (nic wifi) (icount 3))))\n  (c6y (backend pc) (source "image:./c6b.fw") (segments "air6") (tuning (pc (machine xiao-esp32c6) (nic wifi) (icount 3)))))\n' \
			> "$root/air6.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 300 "$hull" run -f "$root/air6.conf" > "$root/air6.out" 2>&1) &
		runner=$!
		tries=0
		until [ "$(grep -ac 'MicroPython v' "$root/air6.out" 2> /dev/null)" -ge 2 ] || [ "$tries" -ge 160 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 2
		said=$(XDG_RUNTIME_DIR=$root/run-lora timeout 170 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_wire.py" "$hull" c6x c6y 2>&1)
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop c6x > /dev/null 2>&1
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop c6y > /dev/null 2>&1
		wait "$runner"
		cases=$((cases + 2))
		printf '%s\n' "$said" | grep -q "^heard b'over the air'" ||
			fail "two ESP32-C6s on one segment by WiFi did not hear each other" "$said"
		printf '(machine (backend pc) (hostname "c6ap") (source "image:./c6mp.fw") (network nat) (ports (port (host 8098) (guest 80))) (tuning (pc (machine esp32-c6-devkitc-1) (wifi (station_password "board secret")) (icount 3))))\n' \
			> "$root/c6ap.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 240 "$hull" run -f "$root/c6ap.conf" > "$root/c6ap.out" 2>&1) &
		runner=$!
		said=$(XDG_RUNTIME_DIR=$root/run-lora timeout 200 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_ap.py" "$hull" c6ap "$root/c6ap.out" 8098 'board secret' 2>&1)
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop c6ap > /dev/null 2>&1
		wait "$runner"
		printf '%s\n' "$said" | grep -qx "got 30000, heard b'hello board'" ||
			fail "an ESP32-C6's own WPA2 access point is joined and served through" "$said"
	else
		printf 'board: no C6 firmware tried: MicroPython for the C6 not fetched\n'
	fi
	# An ESP32-S3 with firmware not ours, which wants PSRAM: a Heltec V3's
	# radio read over SPI by DMA, I2C, the ADC, a pin, and the watchdog.
	s3=${BUILD_DIR:?}/test/board-data/ESP32_GENERIC_S3-20250415-v1.25.0.bin
	[ -f "$s3" ] || curl -fsS -m 200 -o "$s3.part" \
		https://micropython.org/resources/firmware/ESP32_GENERIC_S3-20250415-v1.25.0.bin &&
		mv "$s3.part" "$s3" 2> /dev/null
	if [ -f "$s3" ] && printf '3f25a6c4f6fa6d68c8959152c9fa0962c90ef2dab5cccc984e42b5bc5c63fea3  %s\n' "$s3" | sha256sum -c --quiet > /dev/null 2>&1; then
		cp "$s3" "$root/s3mp.fw"
		reads_onewire s3o heltec-wifi-lora-32-v3 s3mp.fw 7
		mounts s3sd esp32-s3-devkitc-1 s3mp.fw spi3 10 'slot=2, sck=12, miso=13, mosi=11, cs=10'
		mounts s3mm esp32-s3-devkitc-1 s3mp.fw sdmmc '' 'slot=1, width=4, sck=39, cmd=38, data=(40, 41, 42, 2)'
		draws s3l esp32s3 s3mp.fw '(spi (device (type st7789) (bus spi3) (clock 12) (data 11) (select 10) (dc 9) (reset 14) (light 21) (turn 90) (name lcd) (width 240) (height 240)))' \
			st7789 90 2 12 11 10 9 14 21 13
		inks s3e esp32s3 s3mp.fw '(spi (device (type ssd1680) (bus spi3) (clock 12) (data 11) (select 10) (dc 9) (reset 14) (busy 21) (name paper)))' \
			2 12 11 10 9 14 21
		python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_sound.py" heard "$root/heard.wav"
		printf '(machine (backend pc) (hostname "s3mp") (memory "8M") (source "image:./s3mp.fw") (tuning (pc (machine heltec-wifi-lora-32-v3) (speaker "./s3mp.wav") (microphone "./heard.wav") (lora "s3") (icount 3))))\n' \
			> "$root/s3mp.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 700 "$hull" run -f "$root/s3mp.conf" > "$root/s3mp.out" 2>&1) &
		runner=$!
		tries=0
		until grep -aq 'MicroPython v' "$root/s3mp.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 2
		pins=$(XDG_RUNTIME_DIR=$root/run-lora timeout 20 "$hull" exec s3mp -- adc 3 2048 2>&1)
		{
			sleep 1
			printf "from machine import ADC, Pin; print('read', ADC(Pin(4)).read_u16(), ADC(Pin(5)).read_u16())\r"
			tries=0
			until tr -d '\r' < "$root/s3mp.out" | grep -aq '^read ' || [ "$tries" -ge 80 ]; do
				tries=$((tries + 1))
				sleep 0.5
			done
		} | XDG_RUNTIME_DIR=$root/run-lora timeout 60 "$hull" exec s3mp -- console > /dev/null 2>&1
		said=$(XDG_RUNTIME_DIR=$root/run-lora timeout 100 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_pin.py" "$hull" s3mp "$root/s3mp.out" 2>&1)
		# Pin 47, whose registers are the second of each pair.
		high=$(XDG_RUNTIME_DIR=$root/run-lora timeout 100 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_pin.py" "$hull" s3mp "$root/s3mp.out" 47 2>&1)
		sends_pulses s3mp esp32s3 6 "an ESP32-S3"
		plays_and_hears s3mp esp32s3 4 5 6 "an ESP32-S3"
		slept=$(XDG_RUNTIME_DIR=$root/run-lora timeout 300 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_sleep.py" "$hull" s3mp ext1 2>&1)
		bus=$(XDG_RUNTIME_DIR=$root/run-lora timeout 160 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_bus.py" "$hull" s3mp radio watchdog 2>&1)
		sar=$(XDG_RUNTIME_DIR=$root/run-lora timeout 250 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_sar.py" "$hull" s3mp s3 2>&1)
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop s3mp > /dev/null 2>&1
		wait "$runner"
		sar_offsets s3 "$sar"
		cases=$((cases + 10))
		printf '%s\n' "$bus" | grep -qx 'clock is 80000000 160000000' || fail "an S3's clock is not what it was set to" "$bus"
		printf '%s\n' "$slept" | grep -qx 'light is True True' || fail "an ESP32-S3 sleeps lightly as long as asked" "$slept"
		printf '%s\n' "$slept" | grep -qx "deep DSLEEP True is True True b'kept'" ||
			fail "an ESP32-S3 sleeps deeply, wakes by its timer, and its RTC memory is kept" "$slept"
		{ printf '%s\n' "$slept" | grep -qx "pin held ''" && printf '%s\n' "$slept" | grep -qx 'pin DSLEEP is True 0'; } ||
			fail "an ESP32-S3 sleeps until a pin wakes it" "$slept"
		grep -aq 'ESP32S3 module with ESP32S3' "$root/s3mp.out" ||
			fail "MicroPython's own image did not start on an ESP32-S3" "$(tail -5 "$root/s3mp.out")"
		tr -d '\r' < "$root/s3mp.out" | grep -aqx 'read 32776 0' ||
			fail "an S3's ADC did not read what hull drove its input with" "$pins $(tail -5 "$root/s3mp.out")"
		printf '%s\n' "$said" | grep -qx 'pin 1 0 1, interrupts 2' || fail "an S3's pin is pressed, read and interrupts" "$said"
		cases=$((cases + 1))
		printf '%s\n' "$high" | grep -qx 'pin 1 0 1, interrupts 2' || fail "an S3's pin past 31 is pressed, read and interrupts" "$high"
		printf '%s\n' "$bus" | grep -qxF 'i2c found []' || fail "an S3's I2C controller does not scan an empty bus" "$bus"
		printf '%s\n' "$bus" | grep -qx 'radio is 1424' || fail "an S3 does not read its SX1262 by DMA" "$bus"
		printf '%s\n' "$bus" | grep -qx 'address is 0x2414' ||
			fail "an S3's SPI2 sends a 16-bit address from SPI_ADDR's low bits, not its top" "$bus"
		printf '%s\n' "$bus" | grep -qx 'dummy is 0x2414' ||
			fail "an S3's SPI2 does not clock its dummy cycles" "$bus"
		printf '%s\n' "$bus" | grep -qx 'watchdog rst:0x7 (TG0WDT_SYS_RST)' || fail "an S3's watchdog does not reset it" "$bus"
		# Its WiFi: WPA2, two on a segment, and itself the access point. The
		# image wants PSRAM, which (memory) is.
		cached s3c esp32-s3-devkitc-1 s3mp.fw s3
		renews s3r esp32-s3-devkitc-1 s3mp.fw
		encrypted s3x esp32-s3-devkitc-1 s3mp.fw s3
		joins_wpa s3w esp32-s3-devkitc-1 s3mp.fw run-lora 202 "" 8M
		cp "$root/s3mp.fw" "$root/s3b.fw"
		printf '(machines\n  (s3x (backend pc) (memory "8M") (source "image:./s3mp.fw") (segments "air3") (tuning (pc (machine esp32-s3-devkitc-1) (nic wifi) (icount 3))))\n  (s3y (backend pc) (memory "8M") (source "image:./s3b.fw") (segments "air3") (tuning (pc (machine xiao-esp32s3) (nic wifi) (icount 3)))))\n' \
			> "$root/air3.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 400 "$hull" run -f "$root/air3.conf" > "$root/air3.out" 2>&1) &
		runner=$!
		tries=0
		until [ "$(grep -ac 'MicroPython v' "$root/air3.out" 2> /dev/null)" -ge 2 ] || [ "$tries" -ge 240 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 2
		wired=$(XDG_RUNTIME_DIR=$root/run-lora timeout 170 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_wire.py" "$hull" s3x s3y 2>&1)
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop s3x > /dev/null 2>&1
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop s3y > /dev/null 2>&1
		wait "$runner"
		printf '(machine (backend pc) (hostname "s3ap") (memory "8M") (source "image:./s3mp.fw") (network nat) (ports (port (host 8094) (guest 80))) (tuning (pc (machine esp32-s3-devkitc-1) (wifi (station_password "board secret")) (icount 3))))\n' \
			> "$root/s3ap.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 300 "$hull" run -f "$root/s3ap.conf" > "$root/s3ap.out" 2>&1) &
		runner=$!
		served=$(XDG_RUNTIME_DIR=$root/run-lora timeout 260 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_ap.py" "$hull" s3ap "$root/s3ap.out" 8094 'board secret' 2>&1)
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop s3ap > /dev/null 2>&1
		wait "$runner"
		cases=$((cases + 2))
		printf '%s\n' "$wired" | grep -q "^heard b'over the air'" ||
			fail "two ESP32-S3s on one segment by WiFi did not hear each other" "$wired"
		printf '%s\n' "$served" | grep -qx "got 30000, heard b'hello board'" ||
			fail "an ESP32-S3's own WPA2 access point is joined and served through" "$served"
	else
		printf 'board: no S3 firmware tried: MicroPython for the S3 not fetched\n'
	fi
	# An ESP8266 with firmware not ours, which calls the chip's boot ROM:
	# without one that is said; with the user's, where they have put one,
	# MicroPython starts, its files kept in flash, its pins, ADC and
	# deep sleep as the others'.
	e8=${BUILD_DIR:?}/test/board-data/ESP8266_GENERIC-20250415-v1.25.0.bin
	[ -f "$e8" ] || curl -fsS -m 200 -o "$e8.part" \
		https://micropython.org/resources/firmware/ESP8266_GENERIC-20250415-v1.25.0.bin &&
		mv "$e8.part" "$e8" 2> /dev/null
	if [ -f "$e8" ] && printf '0dc124cc782d0e5f810b06a9e946e02a18ab1e36d67a94a077c3e89dab9a55c6  %s\n' "$e8" | sha256sum -c --quiet > /dev/null 2>&1; then
		cp "$e8" "$root/e8.fw"
		printf '(machine (backend pc) (hostname "e8") (source "image:./e8.fw") (tuning (pc (machine nodemcu-v2) (icount 3))))\n' > "$root/e8.conf"
		mkdir -p "$root/run-norom"
		chmod 700 "$root/run-norom"
		# A data directory of its own: the suite's has the ROM `hull esp
		# fetch` put there.
		mkdir -p "$root/norom-data"
		out=$(cd "$root" && XDG_RUNTIME_DIR=$root/run-norom XDG_DATA_HOME=$root/norom-data HULL_ESP_LORA_QEMU=$LORA_QEMU \
			timeout -k 2 15 "$hull" run -f "$root/e8.conf" 2>&1)
		cases=$((cases + 1))
		printf '%s\n' "$out" | grep -q "called the chip's boot ROM" || fail "firmware that wants the ESP8266's boot ROM says so" "$out"
		# The boot ROM: ESP8266_ROM's file, else as a user has it, by
		# `hull esp fetch`, which fetches it against its pin.
		mkdir -p "$root/run-rom" "$root/romdata/hull"
		chmod 700 "$root/run-rom"
		if [ -f "${ESP8266_ROM:-/nonexistent}" ]; then
			cp "$ESP8266_ROM" "$root/romdata/hull/esp8266-rom.bin"
		else
			cases=$((cases + 1))
			out=$(XDG_DATA_HOME=$root/romdata XDG_CACHE_HOME=${HULL_TEST_CACHE:-$HOME/.cache} timeout 120 "$hull" esp fetch 2>&1) &&
				[ "$(sha256sum < "$root/romdata/hull/esp8266-rom.bin" | cut -d' ' -f1)" = \
				  32f199bf10da9a08c6c4e1b556b29c7606656b8a6d04e4f17d5afa74e5d98c68 ] ||
				fail "hull esp fetch fetches the ESP8266's boot ROM as pinned" "$out"
		fi
		if [ -f "$root/romdata/hull/esp8266-rom.bin" ]; then
			(cd "$root" && XDG_RUNTIME_DIR=$root/run-rom XDG_DATA_HOME=$root/romdata HULL_ESP_LORA_QEMU=$LORA_QEMU \
				exec timeout -k 2 200 "$hull" run -f "$root/e8.conf" > "$root/e8.out" 2>&1) &
			runner=$!
			tries=0
			until grep -aq 'MicroPython v' "$root/e8.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
				tries=$((tries + 1))
				sleep 0.5
			done
			sleep 2
			said=$(XDG_RUNTIME_DIR=$root/run-rom timeout 120 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_8266.py" "$hull" e8 2>&1)
			XDG_RUNTIME_DIR=$root/run-rom timeout 30 "$hull" stop e8 > /dev/null 2>&1
			wait "$runner"
			cases=$((cases + 4))
			printf '%s\n' "$said" | grep -qx 'file is 4194304 kept' || fail "an ESP8266 keeps a file in its flash" "$said"
			printf '%s\n' "$said" | grep -qx 'adc is 512' || fail "an ESP8266's ADC reads what hull drives it with" "$said"
			printf '%s\n' "$said" | grep -qx 'pin is 0 1 1' || fail "an ESP8266's pin is pressed, read and interrupts" "$said"
			printf '%s\n' "$said" | grep -qx "deep is True b'kept' kept" || fail "an ESP8266 sleeps deeply and wakes by its timer" "$said"
			# Its supply cycled: RTC memory written before is gone with the
			# power, the ROM saying a power-on, rst cause:1, and MicroPython's
			# machine.reset_cause() 0, its PWRON_RESET.
			printf '(machine (backend pc) (hostname "e8p") (source "image:./e8.fw") (tuning (pc (machine esp8266) (icount 3) (seed 2))))\n' \
				> "$root/e8p.conf"
			(cd "$root" && XDG_RUNTIME_DIR=$root/run-rom XDG_DATA_HOME=$root/romdata HULL_ESP_LORA_QEMU=$LORA_QEMU \
				exec timeout -k 2 200 "$hull" run -f "$root/e8p.conf" > "$root/e8p.out" 2>&1) &
			runner=$!
			tries=0
			until grep -aq 'MicroPython v' "$root/e8p.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
				tries=$((tries + 1))
				sleep 0.5
			done
			sleep 2
			printf 'import machine; machine.RTC().memory(b"kept"); print("stored", machine.RTC().memory())\r' |
				XDG_RUNTIME_DIR=$root/run-rom timeout 10 "$hull" exec e8p -- console > /dev/null 2>&1
			tries=0
			until grep -aq "^stored b'kept'" "$root/e8p.out" 2> /dev/null || [ "$tries" -ge 40 ]; do
				tries=$((tries + 1))
				sleep 0.5
			done
			XDG_RUNTIME_DIR=$root/run-rom timeout 20 "$hull" exec e8p -- supply cycle > /dev/null 2>&1
			tries=0
			until [ "$(grep -ac 'MicroPython v' "$root/e8p.out")" -ge 2 ] || [ "$tries" -ge 120 ]; do
				tries=$((tries + 1))
				sleep 0.5
			done
			sleep 2
			printf 'import machine; print("after", machine.reset_cause(), machine.RTC().memory()[:8])\r' |
				XDG_RUNTIME_DIR=$root/run-rom timeout 10 "$hull" exec e8p -- console > /dev/null 2>&1
			tries=0
			until grep -aq '^after ' "$root/e8p.out" 2> /dev/null || [ "$tries" -ge 40 ]; do
				tries=$((tries + 1))
				sleep 0.5
			done
			XDG_RUNTIME_DIR=$root/run-rom timeout 30 "$hull" stop e8p > /dev/null 2>&1
			wait "$runner"
			cases=$((cases + 1))
			{ grep -aq "^stored b'kept'" "$root/e8p.out" &&
			  [ "$(grep -ac 'rst cause:1,' "$root/e8p.out")" -ge 2 ] &&
			  grep -aq "^after 0 b''" "$root/e8p.out"; } ||
				fail "an ESP8266's supply cycled: a power-on, its RTC memory gone" \
				     "$(grep -a 'rst cause\|^stored\|^after\|power off' "$root/e8p.out")"
			# Its WiFi, as the others': WPA2 (its SDK says no more of a wrong
			# password than that it is still connecting), two on a segment,
			# and its own access point.
			joins_wpa e8w d1-mini e8.fw run-rom 1 "$root/romdata"
			reads_i2c e8i d1-mini e8.fw 5 4 run-rom "$root/romdata"
			reads_onewire e8o d1-mini e8.fw 4 run-rom "$root/romdata"
			cuts_power e8p d1-mini e8.fw run-rom "$root/romdata"
			e8() {
				(cd "$root" && XDG_RUNTIME_DIR=$root/run-rom XDG_DATA_HOME=$root/romdata HULL_ESP_LORA_QEMU=$LORA_QEMU \
					exec timeout -k 2 300 "$hull" run -f "$root/$1.conf" > "$root/$1.out" 2>&1) &
				runner=$!
				tries=0
				until [ "$(grep -ac 'MicroPython v' "$root/$1.out" 2> /dev/null)" -ge "$2" ] || [ "$tries" -ge 160 ]; do
					tries=$((tries + 1))
					sleep 0.5
				done
				sleep 2
			}
			cp "$e8" "$root/e8b.fw"
			printf '(machines\n  (ea (backend pc) (source "image:./e8.fw") (segments "air8") (tuning (pc (machine nodemcu-v2) (wifi (ssid "home net") (password "board secret")) (icount 3))))\n  (eb (backend pc) (source "image:./e8b.fw") (segments "air8") (tuning (pc (machine d1-mini) (wifi (ssid "home net") (password "board secret")) (icount 3)))))\n' \
				> "$root/air8.conf"
			e8 air8 2
			XDG_RUNTIME_DIR=$root/run-rom timeout 10 "$hull" segment air8 capture all in "$root/air8.pcap" frames=20000 > /dev/null 2>&1
			said=$(XDG_RUNTIME_DIR=$root/run-rom timeout 170 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_wire.py" "$hull" ea eb 'home net' 'board secret' 2>&1)
			XDG_RUNTIME_DIR=$root/run-rom timeout 30 "$hull" stop ea > /dev/null 2>&1
			XDG_RUNTIME_DIR=$root/run-rom timeout 30 "$hull" stop eb > /dev/null 2>&1
			wait "$runner"
			cases=$((cases + 2))
			printf '%s\n' "$said" | grep -q "^heard b'over the air'" ||
				fail "two ESP8266s on one segment by WiFi did not hear each other" "$said"
			cases=$((cases + 1))
			lengths=$(whole "$root/air8.pcap" 2>&1)
			[ "$lengths" = 'longest 1514' ] ||
				fail "two ESP8266s on a WPA2 network' frames on a segment were not as long as their packets, a full one 1514" "$lengths"
			printf '(machine (backend pc) (hostname "e8ap") (source "image:./e8.fw") (network nat) (ports (port (host 8097) (guest 80))) (tuning (pc (machine esp8266) (wifi (station_password "board secret")) (icount 3))))\n' \
				> "$root/e8ap.conf"
			e8 e8ap 1
			said=$(XDG_RUNTIME_DIR=$root/run-rom timeout 200 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_ap.py" "$hull" e8ap "$root/e8ap.out" 8097 'board secret' 2>&1)
			XDG_RUNTIME_DIR=$root/run-rom timeout 30 "$hull" stop e8ap > /dev/null 2>&1
			wait "$runner"
			printf '%s\n' "$said" | grep -qx "got 30000, heard b'hello board'" ||
				fail "an ESP8266's own WPA2 access point is joined and served through" "$said"
			# Two that are widely run and by others: Espressif's AT firmware,
			# on its RTOS SDK, whose driver takes the WiFi's interrupt as the
			# NMI and its frames over several descriptors, and whose logging on
			# the second port, read by nobody, once stopped it; and Tasmota, a
			# home automation device's, set up over its serial port and then
			# switched over HTTP, its page of full-sized frames.
			at=${BUILD_DIR:?}/test/board-data/ESP-WROOM-02-AT-V2.2.1.0.zip
			[ -f "$at" ] || curl -fsS -m 200 -o "$at.part" \
				https://dl.espressif.com/esp-at/firmwares/esp8266/ESP-WROOM-02-AT-V2.2.1.0.zip &&
				mv "$at.part" "$at" 2> /dev/null
			if [ -f "$at" ] && printf '2222a29237d32040ce7d5620cf7e37b9664023301915db22651fbd2e79e3e2f7  %s\n' "$at" | sha256sum -c --quiet > /dev/null 2>&1; then
				python3 -I -c '
import sys, zipfile
z = zipfile.ZipFile(sys.argv[1])
name, = [n for n in z.namelist() if n.endswith("/factory/factory_WROOM-02.bin")]
open(sys.argv[2], "wb").write(z.read(name))' "$at" "$root/at8.fw"
				printf '(machine (backend pc) (hostname "at8") (source "image:./at8.fw") (network nat) (tuning (pc (machine esp8266) (wifi (ssid "home net") (password "correct horse")) (icount 3))))\n' \
					> "$root/at8.conf"
				e8 at8 0
				said=$(XDG_RUNTIME_DIR=$root/run-rom timeout 200 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/say.py" "$hull" at8 "$root/at8.out" 50 \
					'' '^ready$' 'AT+CWMODE=1' '^OK$' 'AT+CWJAP="home net","correct horse"' '^WIFI GOT IP$' 'AT+PING="10.0.2.2"' '^\+PING:[0-9]+$' 2>&1)
				second=$(XDG_RUNTIME_DIR=$root/run-rom timeout 4 "$hull" exec at8 -- console 2 < /dev/null | tr -d '\r')
				XDG_RUNTIME_DIR=$root/run-rom timeout 30 "$hull" stop at8 > /dev/null 2>&1
				wait "$runner"
				cases=$((cases + 2))
				printf '%s\n' "$said" | grep -q '^+PING:' || fail "Espressif's AT firmware joins by WPA2 and pings, on an ESP8266" "$said"
				{ printf '%s\n' "$second" | grep -q '2nd stage bootloader' && printf '%s\n' "$second" | grep -q 'packets transmitted'; } ||
					fail "what a board said on its second port is kept for the console that comes" "$second"
			else
				printf 'board: no AT firmware tried: it was not fetched\n'
			fi
			tas=${BUILD_DIR:?}/test/board-data/tasmota-16.0.0.bin
			[ -f "$tas" ] || curl -fsS -m 200 -o "$tas.part" http://ota.tasmota.com/tasmota/release-16.0.0/tasmota.bin &&
				mv "$tas.part" "$tas" 2> /dev/null
			if [ -f "$tas" ] && printf 'f928bbcd8cec62156a6165828844ff40c406b358c4dba9a4d445bd60056c9b14  %s\n' "$tas" | sha256sum -c --quiet > /dev/null 2>&1; then
				cp "$tas" "$root/tas.fw"
				printf '(machine (backend pc) (hostname "tas") (source "image:./tas.fw") (network nat) (ports (port (host 8096) (guest 80))) (tuning (pc (machine d1-mini) (wifi (ssid "home net") (password "correct horse")) (icount 3))))\n' \
					> "$root/tas.conf"
				e8 tas 0
				said=$(XDG_RUNTIME_DIR=$root/run-rom timeout 200 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/say.py" "$hull" tas "$root/tas.out" 60 \
					'' 'Web server active' 'SetOption128 1' '"SetOption128":"ON"' 'Backlog SSID1 home net; Password1 correct horse' 'IP address 10\.0\.2\.15' 2>&1)
				at=$(XDG_RUNTIME_DIR=$root/run-rom "$hull" ps | awk '$1 == "tas" { print $2 }')
				said="$said $(curl -sS -m 20 "http://$at:8096/cm?cmnd=Power%20ON" 2>&1) $(curl -sS -m 20 "http://$at:8096/" 2>&1 | tail -c 40)"
				XDG_RUNTIME_DIR=$root/run-rom timeout 30 "$hull" stop tas > /dev/null 2>&1
				wait "$runner"
				cases=$((cases + 1))
				case $said in *'{"POWER":"ON"}'*'</html>'*) : ;; *) fail "Tasmota on an ESP8266 joins by WPA2 and is switched over HTTP" "$said" ;; esac
			else
				printf 'board: no Tasmota tried: it was not fetched\n'
			fi
		else
			printf 'board: no MicroPython on an ESP8266: no boot ROM, ESP8266_ROM names none and hull esp fetch had none\n'
		fi
	else
		printf 'board: no ESP8266 firmware tried: MicroPython for it not fetched\n'
	fi
	# An ESP32-C3's WiFi, lcgamboa's C3 model in the RISC-V qemu make
	# esp-qemu-lora builds beside the Xtensa one: MicroPython's published
	# image for the C3, a whole flash from 0, joining on NAT, then two on
	# one segment hearing each other, as the ESP32s do.
	c3=${BUILD_DIR:?}/test/board-data/ESP32_GENERIC_C3-20250415-v1.25.0.bin
	[ -f "$c3" ] || curl -fsS -m 200 -o "$c3.part" \
		https://micropython.org/resources/firmware/ESP32_GENERIC_C3-20250415-v1.25.0.bin &&
		mv "$c3.part" "$c3" 2> /dev/null
	if [ ! -x "$(dirname "$LORA_QEMU")/qemu-system-riscv32" ]; then
		printf 'board: no C3 WiFi tried: make esp-qemu-lora has built no RISC-V qemu\n'
	elif [ -f "$c3" ] &&
	     printf '4dd82c4bc8b90d4a8f303eedc1bf2b87ace1827daad3a855c6ce3209482f46f3  %s\n' "$c3" |
	     sha256sum -c --quiet > /dev/null 2>&1; then
		python3 -I -c '
import sys
d = open(sys.argv[1], "rb").read()
open(sys.argv[2], "wb").write(d + b"\xff" * (4 * 1024 * 1024 - len(d)))' "$c3" "$root/c3.fw"
		cp "$root/c3.fw" "$root/c3b.fw"
		printf '(machine (backend pc) (hostname "c3") (source "image:./c3.fw") (network nat) (tuning (pc (machine esp32-c3-devkitm-1) (nic wifi) (icount 3))))\n' \
			> "$root/c3.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 600 "$hull" run -f "$root/c3.conf" > "$root/c3.out" 2>&1) &
		runner=$!
		tries=0
		until grep -aq 'MicroPython v' "$root/c3.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 2
		said=$(XDG_RUNTIME_DIR=$root/run-lora timeout 400 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_wifi.py" "$hull" c3 2>&1)
		pins=$(XDG_RUNTIME_DIR=$root/run-lora timeout 100 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_pin.py" "$hull" c3 "$root/c3.out" 2>&1)
		cases=$((cases + 1))
		printf '%s\n' "$pins" | grep -qx 'pin 1 0 1, interrupts 2' || fail "a C3's pin is pressed, read and interrupts" "$pins"
		# With a WiFi, whose analog block lies over the ADC's bus.
		sar=$(XDG_RUNTIME_DIR=$root/run-lora timeout 250 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_sar.py" "$hull" c3 c3 2>&1)
		sar_offsets "C3 with a WiFi" "$sar"
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop c3 > /dev/null 2>&1
		wait "$runner"
		cases=$((cases + 1))
		printf '%s\n' "$said" | grep -q '^wifi True 10\.0\.2\.15' ||
			fail "an ESP32-C3 running MicroPython did not join the WiFi and get an address" "$said"
		cached c3c esp32c3 c3.fw c3
		renews c3r esp32c3 c3.fw
		encrypted c3x esp32c3 c3.fw c3
		joins_wpa c3w esp32-c3-devkitm-1 c3.fw
		joins_sae c33 esp32-c3-devkitm-1 c3.fw wpa3
		reads_onewire c3o esp32-c3-devkitm-1 c3.fw 7
		mounts c3sd esp32c3 c3.fw spi2 7 'slot=2, sck=4, miso=5, mosi=6, cs=7'
		draws c3l esp32c3 c3.fw '(spi (device (type st7789) (bus spi2) (clock 4) (data 6) (select 7) (dc 5) (reset 8) (light 3) (name lcd) (width 240) (height 240)))' \
			st7789 0 1 4 6 7 5 8 3 10
		inks c3e esp32c3 c3.fw '(spi (device (type ssd1680) (bus spi2) (clock 4) (data 6) (select 7) (dc 5) (reset 8) (busy 3) (name paper)))' \
			1 4 6 7 5 8 3
		# Its sleep, light and deep, by the timer.
		python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_sound.py" heard "$root/heard.wav"
		printf '(machine (backend pc) (hostname "c3s") (source "image:./c3.fw") (tuning (pc (machine esp32c3) (speaker "./c3s.wav") (microphone "./heard.wav") (icount 3))))\n' \
			> "$root/c3s.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 480 "$hull" run -f "$root/c3s.conf" > "$root/c3s.out" 2>&1) &
		runner=$!
		tries=0
		until grep -aq 'MicroPython v' "$root/c3s.out" 2> /dev/null || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 2
		sends_pulses c3s esp32c3 6 "an ESP32-C3"
		plays_and_hears c3s esp32c3 4 5 6 "an ESP32-C3"
		said=$(XDG_RUNTIME_DIR=$root/run-lora timeout 150 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_sleep.py" "$hull" c3s timer 2>&1)
		sar=$(XDG_RUNTIME_DIR=$root/run-lora timeout 250 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_sar.py" "$hull" c3s c3 2>&1)
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop c3s > /dev/null 2>&1
		wait "$runner"
		sar_offsets c3 "$sar"
		cases=$((cases + 2))
		printf '%s\n' "$said" | grep -qx 'light is True True' || fail "an ESP32-C3 sleeps lightly as long as asked" "$said"
		printf '%s\n' "$said" | grep -qx "deep DSLEEP True is True True b'kept'" ||
			fail "an ESP32-C3 sleeps deeply, wakes by its timer, and its RTC memory is kept" "$said"
		printf '(machines\n  (ca (backend pc) (source "image:./c3.fw") (segments "air3") (tuning (pc (machine esp32-c3-devkitm-1) (nic wifi) (icount 3))))\n  (cb (backend pc) (source "image:./c3b.fw") (segments "air3") (tuning (pc (machine esp32-c3-devkitm-1) (nic wifi) (icount 3)))))\n' \
			> "$root/air3.conf"
		: > "$root/air3.out"   # the S3's pair's lines out of the wait, as on_wire's
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 200 "$hull" run -f "$root/air3.conf" > "$root/air3.out" 2>&1) &
		runner=$!
		tries=0
		until [ "$(grep -ac 'MicroPython v' "$root/air3.out" 2> /dev/null)" -ge 2 ] || [ "$tries" -ge 120 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		sleep 2
		said=$(XDG_RUNTIME_DIR=$root/run-lora timeout 170 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_wire.py" "$hull" ca cb 2>&1)
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop ca > /dev/null 2>&1
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop cb > /dev/null 2>&1
		wait "$runner"
		cases=$((cases + 1))
		printf '%s\n' "$said" | grep -q "^heard b'over the air'" ||
			fail "two ESP32-C3s on one segment by WiFi did not hear each other" "$said"
	else
		printf 'board: no C3 WiFi tried: MicroPython for the ESP32-C3 not fetched\n'
	fi
else
	printf 'board: no WiFi tried: no make esp-qemu-lora, or no ESP32 fetched\n'
fi
printf '(machine (backend pc) (source "image:none.fw") (tuning (pc (machine esp32c3) (lora "field"))))\n' \
	> "$root/noradio.conf"
: > "$root/none.fw"
cases=$((cases + 1))
out=$(cd "$root" && timeout 30 "$hull" run -f "$root/noradio.conf" 2>&1)
printf '%s\n' "$out" | grep -q 'a LoRa radio is on' ||
	fail "a radio on a board without one was not refused" "$out"

# What a board does not have, refused at its start: a network and drives.
printf '(machine (source "image:none.fw") (backend pc) (network nat) (tuning (pc (machine netduino2))))\n' \
	> "$root/net.conf"
: > "$root/none.fw"
cases=$((cases + 1))
out=$(cd "$root" && timeout 30 "$hull" run -f "$root/net.conf" 2>&1)
printf '%s\n' "$out" | grep -q "serial port is its one way in" ||
	fail "a board with a network was not refused" "$out"
for parts in 'mps2-an385) (i2c (device (type sht31))|is of a board with an ESP32' \
	'arduino-uno) (i2c (device (type sht31) (bus "i2c1"))|an Arduino has one I2C bus' \
	'esp32c6) (i2c (device (type sht31)) (device (type sht31) (name two))|two parts on one I2C bus have one address' \
	'esp32c6) (i2c (device (type sht31)) (device (type sht31) (address "0x45"))|two parts on the I2C bus have one name' \
	'esp32c6) (i2c (device (type sht31) (bus "i2c1"))|a C3 or C6 has one I2C controller' \
	'd1-mini) (i2c (device (type sht31) (bus "gpio12-14"))|an ESP8266.s bus is on its pins 4 and 5' \
	'stm32vldiscovery) (i2c (device (type sht31) (bus "i2c0"))|an STM32F1.s buses are' \
	'stm32vldiscovery) (can "x"|is the CAN controller of an ESP32, C3, C6, S3, Blue Pill' \
	'esp32) (i2c (device (type sht31) (bus "i2c2"))|an ESP.s buses are' \
	'b-l475e-iot01a) (i2c (device (type sht31) (bus "i2c0"))|an STM32L475.s buses are' \
	'b-l475e-iot01a) (spi (device (type as5047p) (bus spi1) (select PA2)) (device (type as5047p) (bus spi2) (select PA2) (name b))|are selected by one pin' \
	'esp32) (spi (device (type as5047p) (bus spi1) (select PA2))|is on the SPI of a board with an STM32L475' \
	'esp8266) (spi (device (type st7789) (bus spi2) (select 5) (dc 4))|or an ESP32, C3, C6 or S3, for a display' \
	'b-l475e-iot01a) (spi (device (type as5047p) (bus spi1) (select PZ2))|must be a pin' \
	'b-l475e-iot01a) (spi (device (type as5047p) (bus spi1) (select 12))|an STM32.s pins are PA0 to PH15' \
	'b-l475e-iot01a) (spi (device (type st7789) (bus spi1) (select PA2) (dc PA3))|is on the SPI of a board with an ESP32' \
	'esp32) (spi (device (type st7789) (bus spi3) (select PA2) (dc 4))|an ESP.s pins are numbers' \
	'esp32) (spi (device (type st7789) (bus spi3) (select 5))|is wired to a (bus ...), a (select PIN) and a (dc PIN)' \
	'esp32c6) (spi (device (type st7789) (bus spi3) (select 5) (dc 4))|spi1 is the flash.s' \
	'esp32) (spi (device (type st7789) (bus spi3) (select 5) (dc 4) (width 320) (height 240))|is 240 wide and 320 high at most' \
	'esp32) (spi (device (type st7789) (bus spi3) (select 5) (dc 4)) (device (type ili9341) (bus spi2) (select 6) (dc 4))|one display on its SPI at most' \
	'esp32) (spi (device (type st7789) (bus spi3) (select 5) (dc 4) (busy 6))|(busy PIN) is an e-paper.s' \
	'esp32) (spi (device (type ssd1680) (bus spi3) (select 5) (dc 4) (light 6))|an e-paper has no (light ...)' \
	'esp32) (spi (device (type ssd1680) (bus spi3) (select 5) (dc 4) (width 250) (height 122))|glass is 176 wide and 296 high' \
	'esp8266) (spi (device (type sd_card) (bus spi2) (select 5) (size "64M"))|an STM32F1.s and an Arduino.s for an SD card' \
	'esp32c6) (spi (device (type sd_card) (bus spi3) (select 5) (size "64M"))|or a C3.s or C6.s spi2' \
	'esp32) (spi (device (type sd_card) (bus spi3) (select 5))|has an (image FILE), a (size "64M") of zeros' \
	'arduino-uno) (spi (device (type sd_card) (bus spi0) (select 10) (size "64M"))|is a port.s pin: PB2, an Arduino Uno.s 10' \
	'arduino-uno) (can "b") (spi (device (type sd_card) (bus spi0) (select PB2) (size "64M"))|its shield.s card is by pin 4' \
	'esp32) (spi (device (type sd_card) (bus spi3) (select 5) (size "64M")) (device (type st7789) (bus spi3) (select 5) (dc 4))|selected by one pin' \
	'esp32c3) (spi (device (type sd_card) (bus sdmmc) (size "64M"))|is an ESP32.s or S3.s own controller for cards' \
	'esp32) (spi (device (type sd_card) (bus spi2) (size "64M"))|an SD card is on a (bus ...), selected by a (select PIN)' \
	'esp32) (spi (device (type sd_card) (bus sdmmc) (bad 7) (size "64M"))|has no (bad ...) blocks' \
	'arduino-uno) (slow_clock 80|is of an ESP32.s, C3.s, C6.s, S3.s or ESP8266.s slow oscillator' \
	'esp32c3) (slow_clock 20|50 to 200, a percentage' \
	'esp32c3) (wifi (ssid "n") (rekey 5)|is how many seconds, a day.s at most' \
	'arduino-uno) (boot0 true|is of an STM32VLDISCOVERY, Blue Pill or B-L475E-IOT01A' \
	'stm32vldiscovery) (hse 8000000|is a crystal on a B-L475E-IOT01A.s HSE' \
	'b-l475e-iot01a) (hse 1000000|4000000 to 48000000 Hz' \
	'pc) (stop (byte 4) (says "x")|is a board.s; a PC.s stop presses its power button' \
	'arduino-uno) (stop (byte 256) (says "x")|N 0 to 255' \
	'arduino-uno) (speaker "x.wav"|are what an ESP32.s, C3.s, C6.s or S3.s I2S' \
	'esp32c3) (microphone "none.fw"|is not a WAV file' \
	'netduino2) (power_cut 3|is of an ESP32' \
	'arduino-mega) (can "body"|is the CAN controller of an ESP32' \
	'arduino-uno) (can_crystal 8000000|is of an MCP2515' \
	'arduino-uno) (can "body") (can_crystal 8|is 1000000 to 40000000' \
	'esp32) (can2 "body"|second CAN controller, which the ESP32-C6 alone has' \
	'stm32vldiscovery) (onewire (device (type ds18b20) (pin 4))|onewire ...) is of a board' \
	'esp32c3) (onewire (device (type ds18b20) (pin PB4))|an ESP.s pins are by their numbers' \
	'b-l475e-iot01a) (onewire (device (type ds18b20) (pin 4))|pins are by their ports' \
	'esp32) (onewire (device (type ds18b20) (pin 4) (address "22-0123456789ab"))|number begins with its family' \
	'esp32) (onewire (device (type ds18b20) (pin 4)) (device (type ds1822) (pin 5) (name ds18b20))|two parts on the 1-Wire lines have one name'; do
	printf '(machine (source "image:none.fw") (backend pc) (tuning (pc (machine %s))))\n' "${parts%%|*}" > "$root/parts.conf"
	cases=$((cases + 1))
	out=$(cd "$root" && timeout 30 "$hull" run -f "$root/parts.conf" 2>&1)
	printf '%s\n' "$out" | grep -q "${parts#*|}" || fail "refused: ${parts#*|}" "$out"
done

# CAN between three chips, `hull can` and Linux, where MicroPython's three
# images were fetched above: an ESP32's, a C3's and both of a C6's controllers.
if [ -f "$root/mp.fw" ] && [ -f "$root/c3.fw" ] && [ -f "$root/c6mp.fw" ]; then
	printf '(machines\n  (ca (backend pc) (source "image:./mp.fw") (tuning (pc (machine esp32-devkitc) (can "body") (icount 3))))\n  (cc (backend pc) (source "image:./c3.fw") (tuning (pc (machine esp32-c3-devkitm-1) (can "body") (icount 3))))\n  (cx (backend pc) (source "image:./c6mp.fw") (tuning (pc (machine esp32c6) (can "body") (can2 "trunk") (icount 3)))))\n' \
		> "$root/can.conf"
	(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
		exec timeout -k 2 900 "$hull" run -f "$root/can.conf" > "$root/can.out" 2>&1) &
	runner=$!
	tries=0
	until [ "$(grep -ac 'MicroPython v' "$root/can.out" 2> /dev/null)" -ge 3 ] || [ "$tries" -ge 240 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
	sleep 2
	said=$(XDG_RUNTIME_DIR=$root/run-lora timeout 800 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/mp_can.py" "$hull" 2>&1)
	for name in ca cc cx; do
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop "$name" > /dev/null 2>&1
	done
	wait "$runner"
	total=$(printf '%s\n' "$said" | sed -n 's/^can [0-9]* right of \([0-9]*\)$/\1/p')
	cases=$((cases + ${total:-1}))
	printf '%s\n' "$said" | grep '^no virtual CAN'
	if [ -z "$total" ]; then
		fail "CAN between an ESP32, a C3 and a C6 did not come to its end" "$said $(tail -c 800 "$root/can.out")"
	else
		printf '%s\n' "$said" | grep ' was wanted$' > "$root/can.wrong"
		while IFS= read -r line; do
			fail "CAN: ${line%%: *}" "${line#*: }"
		done < "$root/can.wrong"
	fi
else
	printf 'board: no CAN tried: MicroPython for the ESP32, C3 and C6 not all fetched\n'
fi

# And between an Arduino's MCP2515 and an STM32L475's own controller.
if [ -n "${CAN_AVR:-}" ] && [ -n "${FLASH_FW:-}" ] && [ -x "$(dirname "${LORA_QEMU:-/none/none}")/qemu-system-avr" ]; then
	cp "$CAN_AVR" "$root/cu.fw"
	cp "$FLASH_FW/can_l4.elf" "$root/cl.fw"
	printf '(machines\n  (cu (backend pc) (source "image:./cu.fw") (tuning (pc (machine arduino-uno) (can "parts") (icount 6))))\n  (cv (backend pc) (source "image:./cu.fw") (tuning (pc (machine arduino-uno) (can "slow") (can_crystal 8000000) (icount 6))))\n  (cl (backend pc) (source "image:./cl.fw") (tuning (pc (machine b-l475e-iot01a) (can "parts") (icount 6)))))\n' \
		> "$root/canparts.conf"
	: > "$root/canparts.out"
	(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
		exec timeout -k 2 900 "$hull" run -f "$root/canparts.conf" > "$root/canparts.out" 2>&1) &
	runner=$!
	said=$(XDG_RUNTIME_DIR=$root/run-lora timeout 800 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/can_parts.py" "$hull" "$root/canparts.out" 2>&1)
	for name in cu cv cl; do
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop "$name" > /dev/null 2>&1
	done
	wait "$runner"
	total=$(printf '%s\n' "$said" | sed -n 's/^can [0-9]* right of \([0-9]*\)$/\1/p')
	cases=$((cases + ${total:-1}))
	if [ -z "$total" ]; then
		fail "CAN between an MCP2515 and an L475 did not come to its end" "$said $(tail -c 800 "$root/canparts.out")"
	else
		printf '%s\n' "$said" | grep ' was wanted$' > "$root/can.wrong"
		while IFS= read -r line; do
			fail "CAN: ${line%%: *}" "${line#*: }"
		done < "$root/can.wrong"
	fi
fi

if [ -n "${IO_AVR:-}" ] && [ -x "$(dirname "${LORA_QEMU:-/none/none}")/qemu-system-avr" ]; then
	mkdir -p "$root/run-lora" && chmod 700 "$root/run-lora"
	uno_io "$IO_AVR"
fi

# A thermometer on a pin of an Arduino's and of an STM32L475's, read by the
# data sheet: its number, how long it converts, and what it is at, as made and
# as set from here; and nobody, unplugged.
if [ -n "${ONEWIRE_AVR:-}" ] && [ -n "${FLASH_FW:-}" ] && [ -x "$(dirname "${LORA_QEMU:-/none/none}")/qemu-system-avr" ]; then
	mkdir -p "$root/run-lora" && chmod 700 "$root/run-lora"
	cp "$ONEWIRE_AVR" "$root/wu.fw"
	cp "$FLASH_FW/onewire_l4.elf" "$root/wl.fw"
	printf '(machines\n  (wu (backend pc) (source "image:./wu.fw") (tuning (pc (machine arduino-uno) (icount 6) (onewire (device (type ds18b20) (pin 15))))))\n  (wl (backend pc) (source "image:./wl.fw") (tuning (pc (machine b-l475e-iot01a) (icount 6) (onewire (device (type ds18b20) (pin PB2) (address "28-0123456789ab")))))))\n' \
		> "$root/onewire.conf"
	: > "$root/onewire.out"
	(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
		exec timeout -k 2 200 "$hull" run -f "$root/onewire.conf" > "$root/onewire.out" 2>&1) &
	runner=$!
	# told NAME TEXT COUNT: the board has said TEXT so many times.
	told() {
		tries=0
		until [ "$(grep -ac "^$1 | $2" "$root/onewire.out")" -ge "$3" ]; do
			tries=$((tries + 1))
			[ "$tries" -lt 120 ] || return 1
			sleep 0.25
		done
	}
	for name in wu wl; do
		told "$name" raw 1
		XDG_RUNTIME_DIR=$root/run-lora timeout 10 "$hull" exec "$name" -- onewire ds18b20 temperature -10.125 > /dev/null 2>&1
		{ printf 'x'; told "$name" raw 2; } | XDG_RUNTIME_DIR=$root/run-lora timeout 40 "$hull" exec "$name" -- console > /dev/null 2>&1
		XDG_RUNTIME_DIR=$root/run-lora timeout 10 "$hull" exec "$name" -- onewire ds18b20 off > /dev/null 2>&1
		{ printf 'x'; told "$name" nobody 1; } | XDG_RUNTIME_DIR=$root/run-lora timeout 40 "$hull" exec "$name" -- console > /dev/null 2>&1
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop "$name" > /dev/null 2>&1
	done
	wait "$runner"
	for board in "wu 2801004C4C55485D an Arduino" "wl 28AB89674523015A an STM32L475"; do
		name=${board%% *}
		number=${board#* }
		number=${number%% *}
		said=$(tr -d '\r' < "$root/onewire.out" | sed -n "s/^$name | \(rom\|took\|raw\|nobody\)/\1/p" | sed 's/^took 7[45][0-9]$/took 750/' | tr '\n' ' ')
		cases=$((cases + 1))
		[ "$said" = "rom $number took 750 raw 0150 rom $number took 750 raw FF5E nobody " ] ||
			fail "a DS18B20 on a pin of ${board#* * }'s" "$said $(tail -c 800 "$root/onewire.out")"
	done
fi

# An Arduino's EEPROM, timer 0, pins, SPM and watchdog, by hull's build of
# qemu for the AVR, and the power cut in its second EEPROM write.
if [ -n "${PARTS_AVR:-}" ] && [ -x "$(dirname "${LORA_QEMU:-/none/none}")/qemu-system-avr" ]; then
	mkdir -p "$root/run-lora" && chmod 700 "$root/run-lora"
	cp "$PARTS_AVR" "$root/parts.fw"
	runners=
	for cut in "" "(seed 2) (power_cut 2)"; do
		name=parts${cut:+cut}
		printf '(machine (source "image:parts.fw") (backend pc) (hostname "%s") (tuning (pc (machine arduino-uno) (icount 4) %s)))\n' "$name" "$cut" > "$root/$name.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 60 "$hull" run -f "$root/$name.conf" > "$root/$name.out" 2>&1) &
		runners="$runners $!"
	done
	tries=0
	until { grep -aq '^done' "$root/parts.out" && grep -aq '^done' "$root/partscut.out"; } 2> /dev/null || [ "$tries" -ge 80 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
	for name in parts partscut; do
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop "$name" > /dev/null 2>&1
	done
	wait $runners
	cases=$((cases + 2))
	said=$(tr -d '\r' < "$root/parts.out")
	for line in 'boot 0000 0001' 'eeprom 005a 005a 0050' 'timer 0064' 'pins 0020 0000' 'spm ffff beef beef' 'boot 0001 0008' \
		'boot 0002 0008' done; do
		printf '%s\n' "$said" | grep -qx "$line" || { fail "an Arduino's own parts: no \`$line'" "$said"; break; }
	done
	{ grep -aq 'the power goes in the middle' "$root/partscut.out" &&
	  tr -d '\r' < "$root/partscut.out" | grep -aqx 'boot 0001 0001'; } ||
		fail "an Arduino's EEPROM is not cut, or its reset is not the power's" "$(cat "$root/partscut.out")"
	# And one that runs off into erased flash, at power-on and after a reset.
	cp "$BLANK_AVR" "$root/blank.fw"
	printf '(machine (source "image:blank.fw") (backend pc) (hostname "blank") (tuning (pc (machine arduino-uno))))\n' > "$root/blank.conf"
	(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
		exec timeout -k 2 60 "$hull" run -f "$root/blank.conf" > "$root/blank.out" 2>&1) &
	runner=$!
	for lines in 1 2; do
		tries=0
		until [ "$(grep -ac '^805a' "$root/blank.out" 2> /dev/null)" = "$lines" ] || [ "$tries" -ge 40 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		[ "$lines" = 2 ] || XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" exec blank -- supply cycle > /dev/null 2>&1
	done
	XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop blank > /dev/null 2>&1
	wait "$runner"
	cases=$((cases + 1))
	[ "$(tr -d '\r' < "$root/blank.out" | grep -ax '0000\|805a' | tr '\n' ' ')" = '0000 805a 0000 805a ' ] ||
		fail "an Arduino does not run through erased flash, or a reset leaves its interrupts on" "$(cat "$root/blank.out")"
	# And its network, a W5500 on its SPI: UDP and TCP as a server, TCP as a
	# client, an address nobody has asked for 1.8 s, a port nobody listens on.
	# The firmware counts milliseconds by polling timer 0's compare flag, so
	# in the host's time a tick passing twice between two polls, qemu off
	# the CPU, is counted once: 1697 to 1790 for its 1.8 s at a load of 45.
	# In the instructions' own, (icount 4), it is 1800, six times of six.
	cp "$W5500_AVR" "$root/w5500.fw"
	printf '(machine (source "image:./w5500.fw") (backend pc) (network nat) (ports (port (host 8088) (guest 7)) (port (host 8089) (guest 7) (proto udp))) (hostname "w5500") (tuning (pc (machine arduino-uno) (icount 4))))\n' > "$root/w5500.conf"
	(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
		exec timeout -k 2 120 "$hull" run -f "$root/w5500.conf" > "$root/w5500.out" 2>&1) &
	runner=$!
	tries=0
	until grep -aq '^up' "$root/w5500.out" 2> /dev/null || [ "$tries" -ge 60 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
	address=$(XDG_RUNTIME_DIR=$root/run-lora timeout 10 "$hull" ps 2> /dev/null | awk '$1 == "w5500" { print $2 }')
	said=$(timeout 80 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/net_avr.py" "$address" 8089 8088 2>&1)
	tries=0
	until grep -aq '^refused' "$root/w5500.out" || [ "$tries" -ge 30 ]; do
		tries=$((tries + 1))
		sleep 0.5
	done
	XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop w5500 > /dev/null 2>&1
	wait "$runner"
	cases=$((cases + 1))
	{ [ "$(printf '%s' "$said" | tr '\n' ' ')" = 'udp True tcp True client hello' ] &&
	  tr -d '\r' < "$root/w5500.out" | grep -ax 'version 04\|up\|from the host\|closed\|timeout 1[0-9][0-9][0-9]\|refused' |
	  tr '\n' ' ' | grep -q '^version 04 up from the host closed timeout 1\(799\|80[01]\) refused $'; } ||
		fail "an Arduino's W5500" "$said
$(cat "$root/w5500.out")"
	# The same shield's other half, an SD card selected by pin 4, beside it.
	if [ -n "${CARD_AVR:-}" ]; then
		cp "$CARD_AVR" "$root/shield.fw"
		printf 'a card in the shield\n' > "$root/shield.img"
		printf '(machine (source "image:./shield.fw") (backend pc) (network nat) (hostname "shield") (tuning (pc (machine arduino-uno) (icount 4) (spi (device (type sd_card) (bus spi0) (select PD4) (image "./shield.img"))))))\n' > "$root/shield.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 120 "$hull" run -f "$root/shield.conf" > "$root/shield.out" 2>&1) &
		runner=$!
		tries=0
		until [ "$(grep -ac '^chip' "$root/shield.out" 2> /dev/null)" -ge 2 ] || [ "$tries" -ge 60 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop shield > /dev/null 2>&1
		wait "$runner"
		cases=$((cases + 1))
		[ "$(tr -d '\r' < "$root/shield.out" | grep -a '^chip\|^card\|^block' | tr '\n' ' ')" = \
			'chip 04 card 01 00 block a card in the shield chip 04 ' ] ||
			fail "an Arduino's Ethernet shield and the SD card in it" "$(cat "$root/shield.out")"
	fi
	# And an ENC28J60 in its place, INT on pin 2: ARP and ping answered by
	# the firmware's own code, frames put toward it on a segment and its
	# own captured, the link pulled and put back; its rev. B7 errata seen,
	# and not in a second run under (errata false). A Mega, whose pin 2 is
	# no INT0, and errata of a chip without them refused.
	if [ -n "${ENC_AVR:-}" ]; then
		here=$(cd "$(dirname "$0")" && pwd)
		cp "$ENC_AVR" "$root/enc.fw"
		printf '(machine (source "image:./enc.fw") (backend pc) (network nat) (tuning (pc (machine arduino-mega) (nic enc28j60))))\n' > "$root/encmega.conf"
		printf '(machine (source "image:./enc.fw") (backend pc) (network nat) (tuning (pc (machine arduino-uno) (errata false))))\n' > "$root/encw5500.conf"
		cases=$((cases + 2))
		(cd "$root" && timeout 20 "$hull" run -f encmega.conf 2>&1) | grep -q "is an Uno's or a Duemilanove's" ||
			fail "an ENC28J60 on a Mega is refused" ""
		(cd "$root" && timeout 20 "$hull" run -f encw5500.conf 2>&1) | grep -q 'is of a chip whose errata hull has' ||
			fail "(errata false) of a W5500 is refused" ""
		for errata in on off; do
			name=enc$errata
			printf '(machine (source "image:./enc.fw") (backend pc) (segments "wire%s") (hostname "%s") (tuning (pc (machine arduino-uno) (nic enc28j60)%s)))\n' \
				"$name" "$name" "$([ "$errata" = off ] && printf ' (errata false)')" > "$root/$name.conf"
			# The emulator's warnings apart: one in the middle of a line of
			# the firmware's was taken for what the firmware said.
			: > "$root/$name.out"
			(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
				exec timeout -k 2 200 "$hull" run -f "$root/$name.conf" > "$root/$name.out" 2> "$root/$name.err") &
			runner=$!
			said=$(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora timeout 180 python3 -I \
				"$here/board/enc_avr.py" "$hull" "wire$name" "$name" "$root/$name.out" "$name.pcap" 2>&1 |
				sed 's/^\(rdpt rdpt even [a-z]*\) [0-9a-f]*$/\1/' | tr '\n' ' ')
			XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop "$name" > /dev/null 2>&1
			wait "$runner"
			uart=$(tr -d '\r' < "$root/$name.out" | grep -ax 'revision 06\|src clkrdy [01] lost\|after 2 ms kept\|up' | tr '\n' ' ')
			cases=$((cases + 1))
			if [ "$errata" = on ]; then
				[ "$said" = 'arp True ping 3 pktif pktif 1 2 then 0 1 rdpt rdpt even corrupt abort abort giant 1 txerif 1 / stuck 1 / txrst sent 1 sent 0 1 link 0 1 again 1 ' ] &&
				[ "$uart" = 'revision 06 src clkrdy 1 lost after 2 ms kept up ' ] &&
				grep -aq 'erratum 14: ERXRDPT written even' "$root/$name.err" ||
					fail "an Arduino's ENC28J60 and its errata" "$said
$(cat "$root/$name.out" "$root/$name.err")"
			else
				[ "$said" = 'arp True ping 3 pktif pktif 1 2 then 1 1 rdpt rdpt even intact abort abort giant 1 txerif 1 / stuck 0 / txrst sent 1 sent 1 1 link 0 1 again 1 ' ] &&
				[ "$uart" = 'revision 06 src clkrdy 0 lost after 2 ms kept up ' ] &&
				! grep -aq 'erratum' "$root/$name.out" "$root/$name.err" ||
					fail "an Arduino's ENC28J60 under (errata false)" "$said
$(cat "$root/$name.out" "$root/$name.err")"
			fi
		done
	fi
else
	printf 'board: no Arduino parts tried: no avr-gcc, or no qemu-system-avr of make esp-qemu-lora\n'
fi

# A router, the LinkIt Smart 7688, on hull's build of qemu for MIPS: OpenWrt's
# own image for it, its programs MIPS16, from its serial console to a ping
# through its switch and the bridge it sets up itself.
if [ -x "$(dirname "${LORA_QEMU:-/none/none}")/qemu-system-mipsel" ]; then
	# What it tells a Linux, (tuning (pc (initrd PATH) (append TEXT) (dtb
	# PATH))), read back by a stand-in for one: the initrd at the top of its
	# RAM, page-aligned, its bytes there whole, named by rd_start and rd_size
	# before the command line, or by a device tree's /chosen, given it with
	# the command line as its bootargs.
	if [ -n "${LINKIT_FW:-}" ]; then
		mkdir -p "$root/run-linkit" && chmod 700 "$root/run-linkit"
		cp "$LINKIT_FW" "$root/linkit.fw"
		head -c 5000 /dev/urandom > "$root/linkit.rd"
		python3 -I -c '
import struct, sys
tree = struct.pack(">I", 1) + b"\0" * 4 + struct.pack(">I", 1) + b"chosen\0\0" + struct.pack(">III", 2, 2, 9)
head = struct.pack(">10I", 0xd00dfeed, 40 + 16 + len(tree), 56, 40 + 16 + len(tree), 40, 17, 16, 0, 0, len(tree))
sys.stdout.buffer.write(head + b"\0" * 16 + tree)' > "$root/linkit.dtb"
		hash=$(python3 -I -c '
import sys
h = 2166136261
for b in open(sys.argv[1], "rb").read():
	h = (h ^ b) * 16777619 & 0xffffffff
print("0x%08x" % h)' "$root/linkit.rd")
		for how in line tree; do
			tree=
			[ "$how" = tree ] && tree=' (dtb "./linkit.dtb")'
			printf '(machine (source "image:./linkit.fw") (backend pc) (hostname "linkit") (tuning (pc (machine linkit-smart-7688) (initrd "./linkit.rd") (append "hull says hi")%s)))\n' "$tree" > "$root/linkit.conf"
			(cd "$root" && XDG_RUNTIME_DIR=$root/run-linkit HULL_ESP_LORA_QEMU=$LORA_QEMU \
				exec timeout -k 2 60 "$hull" run -f "$root/linkit.conf" > "$root/linkit-$how.out" 2>&1) &
			runner=$!
			tries=0
			until grep -aq '^line: ' "$root/linkit-$how.out" 2> /dev/null || [ "$tries" -ge 100 ]; do
				tries=$((tries + 1))
				sleep 0.3
			done
			XDG_RUNTIME_DIR=$root/run-linkit timeout 30 "$hull" stop linkit > /dev/null 2>&1
			wait "$runner"
			said=$(tr -d '\r' < "$root/linkit-$how.out" | grep -a '^initrd at \|^line: ')
			if [ "$how" = line ]; then
				want="initrd at 0x87fee000, 5000 bytes, fnv1a $hash, by the command line
line: rd_start=0x87fee000 rd_size=5000 hull says hi"
			else
				want="initrd at 0x87fee000, 5000 bytes, fnv1a $hash, by the device tree
line: hull says hi"
			fi
			cases=$((cases + 1))
			[ "$said" = "$want" ] ||
				fail "a LinkIt Smart 7688's initrd, told by its $how" "$said
$(tail -20 "$root/linkit-$how.out")"
		done
	fi
	wrt=${BUILD_DIR:?}/test/board-data/openwrt-24.10.0-linkit-smart-7688-initramfs.bin
	[ -f "$wrt" ] || { mkdir -p "$(dirname "$wrt")" && curl -fsS -m 200 -o "$wrt.part" \
		https://downloads.openwrt.org/releases/24.10.0/targets/ramips/mt76x8/openwrt-24.10.0-ramips-mt76x8-mediatek_linkit-smart-7688-initramfs-kernel.bin &&
		mv "$wrt.part" "$wrt"; } || rm -f "$wrt.part"
	if [ -f "$wrt" ] && [ "$(sha256sum < "$wrt" | cut -d' ' -f1)" = c7a44e8268e4f7fe83d4ee8031a3954bb843e56ce18acf65894f14b7a16f2b25 ]; then
		mkdir -p "$root/run-lora" && chmod 700 "$root/run-lora"
		python3 -I "$(cd "$(dirname "$0")" && pwd)/board/uimage.py" "$wrt" "$root/wrt.fw"
		printf '(machine (source "image:./wrt.fw") (backend pc) (network nat) (hostname "router") (tuning (pc (machine linkit-smart-7688))))\n' > "$root/router.conf"
		(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
			exec timeout -k 2 2400 "$hull" run -f "$root/router.conf" > "$root/router.out" 2>&1) &
		runner=$!
		tries=0
		until grep -aq 'done loading kernel modules from /etc/modules.d' "$root/router.out" 2> /dev/null || [ "$tries" -ge 1600 ]; do
			tries=$((tries + 1))
			sleep 0.5
		done
		said=$(XDG_RUNTIME_DIR=$root/run-lora timeout 1500 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/say.py" "$hull" router "$root/router.out" 700 \
			' ' 'BusyBox v[0-9.]+' 'cat /tmp/sysinfo/model' '^MediaTek LinkIt Smart 7688$' \
			'until ip a show br-lan 2>&1 | grep -q inet; do sleep 1; done; ip a add 10.0.2.15/24 dev br-lan; ping -c 3 10.0.2.2' '^3 packets transmitted.*' \
			'until grep -q "\[none\]" /sys/class/leds/orange:wifi/trigger && ! ps w | grep -q "[/]etc/rc.d/S"; do sleep 1; done; echo sta""rted' '^started$' 2>&1)
		# Its pads, once OpenWrt's own start-up has ended, which blinks that
		# LED and puts it out at the last, seconds after the bridge is up:
		# the LED on GPIO44, lit by driving it low (its device tree's
		# GPIO_ACTIVE_LOW), put out as Linux sets it and read by `pin 44`;
		# the reset button on GPIO38 pressed by `pin 38 0` and let go, which
		# Linux's gpio-keys sees by the GPIO block's edges, once each. The
		# button's reboot is taken away first.
		say() {
			XDG_RUNTIME_DIR=$root/run-lora timeout 300 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/say.py" "$hull" router "$root/router.out" 120 "$@" 2>&1
		}
		pin() {
			XDG_RUNTIME_DIR=$root/run-lora timeout 20 "$hull" exec router -- pin "$@" 2>&1
		}
		led=/sys/class/leds/orange:wifi
		state='echo reset $(grep reset /sys/kernel/debug/gpio | grep -o " in  *[a-z]*") keys $(grep keys /proc/interrupts | tr -s " " | cut -d" " -f3)'
		pads="$(say "rm -f /etc/rc.button/reset; echo none > $led/trigger; echo 0 > $led/brightness; echo o\"\"ff" '^off$')"
		pads="$pads $(pin 44)"
		pads="$pads $(say "echo 1 > $led/brightness; echo o\"\"n" '^on$')"
		pads="$pads $(pin 44)"
		pads="$pads $(say "$state" '^reset in [a-z]+ keys [0-9]+$')"
		pads="$pads $(pin 38 0) $(say "$state" '^reset in [a-z]+ keys [0-9]+$')"
		pads="$pads $(pin 38 off) $(say "$state" '^reset in [a-z]+ keys [0-9]+$')"
		XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop router > /dev/null 2>&1
		wait "$runner"
		cases=$((cases + 1))
		{ printf '%s\n' "$said" | grep -qx 'MediaTek LinkIt Smart 7688' &&
		  printf '%s\n' "$said" | grep -q '^3 packets transmitted, 3 packets received'; } ||
			fail "OpenWrt on a LinkIt Smart 7688" "$said
$(tail -20 "$root/router.out")"
		cases=$((cases + 1))
		[ "$(printf '%s' "$pads" | tr -s ' \n' '  ')" = 'off 44=1 on 44=0 reset in hi keys 0 reset in lo keys 1 reset in hi keys 2' ] ||
			fail "a LinkIt Smart 7688's pads: its LED read, its button pressed" "$pads
$(tail -20 "$root/router.out")"
		# (Every wait here ends a hang: at load 120 OpenWrt took 436 s to
		# reach its prompt and stop its network, and 200 were not enough.)
		# Its switch's port 1 on a segment, an Arduino's W5500 there at
		# 10.0.2.15, and the router's VLANs as a WAN and a LAN: the Arduino
		# is answered on VLAN 2, port 1's, and not on VLAN 1, port 0's.
		if [ -n "${W5500_AVR:-}" ]; then
			cp "$W5500_AVR" "$root/w5500.fw"
			printf '(machines\n  (routed (backend pc) (source "image:./wrt.fw") (network nat) (segments "lan7688") (tuning (pc (machine linkit-smart-7688))))\n  (unoed (backend pc) (source "image:./w5500.fw") (segments "lan7688") (tuning (pc (machine arduino-uno)))))\n' > "$root/routed.conf"
			(cd "$root" && XDG_RUNTIME_DIR=$root/run-lora HULL_ESP_LORA_QEMU=$LORA_QEMU \
				exec timeout -k 2 2400 "$hull" run -f "$root/routed.conf" > "$root/routed.out" 2>&1) &
			runner=$!
			tries=0
			until grep -aq 'done loading kernel modules from /etc/modules.d' "$root/routed.out" 2> /dev/null || [ "$tries" -ge 1600 ]; do
				tries=$((tries + 1))
				sleep 0.5
			done
			said=$(XDG_RUNTIME_DIR=$root/run-lora timeout 1500 python3 -I "$(cd "$(dirname "$0")" && pwd)/board/say.py" "$hull" routed "$root/routed.out" 700 \
				' ' 'BusyBox v[0-9.]+' \
				'until ip a show br-lan 2>&1 | grep -q UP; do sleep 1; done; /etc/init.d/network stop; echo stopped' '[|] stopped$' \
				'swconfig dev switch0 set enable_vlan 1; swconfig dev switch0 vlan 1 set ports "0 6t"; swconfig dev switch0 vlan 2 set ports "1 6t"; swconfig dev switch0 set apply; ip link set eth0 up; ip link add link eth0 name eth0.1 type vlan id 1; ip link add link eth0 name eth0.2 type vlan id 2; ip link set eth0.1 up; ip a add 10.0.2.2/24 dev eth0.1; ping -c 2 -W 2 10.0.2.15 | grep -o "[0-9]* packets received"' '[|] [0-9]+ packets received$' \
				'ip a flush dev eth0.1; ip link set eth0.2 up; ip a add 10.0.2.2/24 dev eth0.2; ping -c 3 -W 2 10.0.2.15 | grep -o "[0-9]* packets received"' '[|] [0-9]+ packets received$' 2>&1)
			XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop routed > /dev/null 2>&1
			XDG_RUNTIME_DIR=$root/run-lora timeout 30 "$hull" stop unoed > /dev/null 2>&1
			wait "$runner"
			cases=$((cases + 1))
			[ "$(printf '%s' "$said" | sed 's/^| //' | tr '\n' ' ')" = 'BusyBox v1.36.1 stopped 0 packets received 3 packets received' ] ||
				fail "a LinkIt Smart 7688's switch, an Arduino on its port 1" "$said
$(tail -20 "$root/routed.out")"
		fi
	else
		printf "board: OpenWrt on a LinkIt Smart 7688 not tried: its image could not be fetched\n"
	fi
else
	printf 'board: no LinkIt Smart 7688 tried: no qemu-system-mipsel of make esp-qemu-lora\n'
fi

# An STM32's own flash, by hull's build of qemu for Arm.
if [ -n "${FLASH_FW:-}" ] && [ -x "$(dirname "${LORA_QEMU:-/none/none}")/qemu-system-aarch64" ]; then
	mkdir -p "$root/run-lora" && chmod 700 "$root/run-lora"
	stm32 stm32vldiscovery f1
	stm32 bluepill f103
	stm32 b-l475e-iot01a l4
	timers stm32vldiscovery f1 2
	timers b-l475e-iot01a l4 0
	f1_i2c
	stm32_io stm32vldiscovery f1 PA6
	stm32_io b-l475e-iot01a l4 PB4
	blue_pill
	strict_card
	l4_bus
	wakes
	lowpower standby
	lowpower shutdown
	calendar
	usb_device b-l475e-iot01a "$FLASH_FW/usb_l4.elf" usbl4 'session 00' 'session 01' 'uid 1f'
	usb_device bluepill "$FLASH_FW/usb_f1.elf" usbf1
	encoders
	voltage
else
	printf 'board: no STM32 flash tried: no clang and lld, or no qemu-system-aarch64 of make esp-qemu-lora\n'
fi

printf 'board: %u cases, %u failed\n' "$cases" "$failures"
[ "$failures" -eq 0 ]
