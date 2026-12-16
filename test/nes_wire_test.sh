#!/bin/sh
# nes_wire_test.sh -- hull-nes's protocol (nes/main.c), as respec drives
# it: requests on stdin, one s-expression reply per line. Arguments: the
# hull-nes program and nes_test, which writes the test program's ROM. It
# writes only under $BUILD_DIR/test/nes-wire, removed at its start and
# end; every hull-nes run is bounded by timeout and ends at end of input.

set -u

hull_nes=$1
nes_test=$2
dir=${BUILD_DIR:?}/test/nes-wire
case $dir in
*/test/nes-wire) ;;
*) echo "nes_wire_test: $dir is not a test/nes-wire directory" >&2; exit 2 ;;
esac
cases=0
failures=0

check() {
	cases=$((cases + 1))
	if ! printf '%s\n' "$2" | grep -Eq -- "$3"; then
		failures=$((failures + 1))
		printf 'FAIL: %s\n' "$1"
		printf '%s\n' "$2" | cut -c1-300 | sed 's/^/    /'
	fi
}

rm -rf "${dir:?}"
mkdir -p "$dir"
rom=$dir/program.nes
"$nes_test" --write-rom "$rom" || { echo "nes_wire_test: cannot write the ROM" >&2; exit 1; }

# run [FLAG...]: hull-nes on the ROM, requests from stdin, all its output.
run() {
	timeout 60 "$hull_nes" "$@" "$rom"
}

out=$(printf '' | run)
abs_nes=$(realpath "$hull_nes")
abs_rom=$(realpath "$rom")
out=$(cd / && printf '' | timeout 60 "$abs_nes" "$abs_rom" 2>&1)
check "it starts from another directory (the core found by its RUNPATH)" "$out" '^\(ready '
check "the ready line comes first, unasked" "$out" \
	'^\(ready \(version "hull-nes [^"]*Mesen2[^"]*"\) \(header \(mapper 0\) \(prg-banks 1\)'
check "it carries the pins got" "$out" '\(pins \(ram-fill 0\) \(no-open-bus 0\) \(refuse-undocumented 1\)'
check "end of input ends it, nothing more said" "$(printf '%s\n' "$out" | wc -l)" '^1$'

out=$(printf '(step)\n(cpu)\n(cycles)\n(quit)\n(step)\n' | run)
check "a step is (ok cycles)" "$out" '^\(ok 2\)$'
check "cpu is a list of fields" "$out" '^\(cpu \(pc 32770\) \(a 66\) \(x 0\) \(y 0\) \(s 253\) \(p [0-9]+\) \(cycles 9\)\)$'
check "cycles" "$out" '^\(cycles 9\)$'
check "(quit) ends it before the next request" "$(printf '%s\n' "$out" | wc -l)" '^4$'

out=$(printf '(frame)\n(frame)\n(frame)\n(frame)\n(frame)\n(frame)\n(nmi)\n(frame-state)\n(palette)\n(nametables logical)\n(prg-bank 32768)\n(prg-bank 768)\n(mapper)\n' | run)
check "a frame is (ok cycles)" "$out" '^\(ok [0-9]+\)$'
check "nmi is T once NMIs run" "$out" '^\(nmi T\)$'
check "frame-state holds what a lockstep compare reads" "$out" \
	'^\(frame-state \(cycles [0-9]+\) \(nmi T\) \(cpu \(pc [0-9]+\).*\) \(ram "[0-9a-f]+"\) \(prg-ram "[0-9a-f]+"\) \(ppu \(ctrl 128\).*\) \(mapper ""\)\)$'
# Block lengths by awk: a counted repetition of thousands in grep -E
# builds an automaton that takes minutes on a loaded machine.
check "frame-state's RAM is 2048 bytes and its PRG RAM 8192" \
	"$(printf '%s\n' "$out" | awk '/^\(frame-state/ { match($0, /\(ram "[0-9a-f]*"/); r = RLENGTH - 7
		match($0, /\(prg-ram "[0-9a-f]*"/); print r, RLENGTH - 11 }')" '^4096 16384$'
check "a block is one hex string" "$out" '^\(palette "21[0-9a-f]{62}"\)$'
check "logical nametables, 4096 bytes" \
	"$(printf '%s\n' "$out" | awk '/^\(nametables "55[0-9a-f]*"\)$/ { print length($0) - 15 }')" '^8192$'
check "prg-bank of ROM" "$out" '^\(prg-bank 0\)$'
check "prg-bank of RAM is none" "$out" '^\(prg-bank none\)$'

out=$(printf '(frame)\n(frame)\n(frame)\n(frame)\n(log on)\n(frame)\n(log off)\n(drain)\n(drain)\n(apu)\n' | run)
check "drain opens with its dropped count" "$out" '^\(accesses \(dropped 0\) \([0-9]+ [0-9]+ [0-9]+ (read|write)'
check "kinds are named" "$out" '\(32832 769 [0-9]+ write-dummy\)'
check "a second drain is empty" "$out" '^\(accesses \(dropped 0\)\)$'
check "the APU log has the \$4015 write" "$out" '^\(apu.* \(21 15\)'

out=$(printf '(frame)\n(save)\n' | run)
state=$(printf '%s\n' "$out" | sed -n 's/^(state "\([0-9a-f]*\)")$/\1/p')
check "save is one hex blob" "$state" '^[0-9a-f]{200,}$'
out=$(printf '(load "%s")\n(cycles)\n(load "zz")\n(load "0011")\n' "$state" | run)
check "a saved state loads" "$out" '^\(ok 0\)$'
check "and the machine is where it was" "$out" "^\(cycles [0-9]+\)$"
check "load of not-hex is a request error" "$out" '^\(error "load wants a hex string"\)$'
check "load of junk is refused as not a blob" "$out" '^\(error "not a state blob'

out=$(printf '(fly)\nnonsense\n(run-to x)\n(input 2 1)\n(nametables both)\n' | run)
check "an unknown request is an error" "$out" '^\(error "unknown request"\)$'
check "a line that is no list is an error" "$out" '^\(error "not a request"\)$'
check "bad arguments are errors" "$out" '^\(error "run-to wants a cycle"\)$'
check "an out-of-range port is an error" "$out" '^\(error "input wants'

out=$(printf '(pins)\n' | run --ram ff --decimal --undocumented --bus-conflicts off)
check "flags ask for pins, (pins) reports them" "$out" \
	'^\(pins \(ram-fill 255\) \(no-open-bus 0\) \(refuse-undocumented 0\) \(refuse-decimal 0\) \(no-frame-irq 0\) \(bus-conflicts 0\)'

out=$(printf '' | run --ram pattern; echo "status $?")
check "a RAM fill the core has not is refused" "$out" '^\(error "the core holds RAM at 0x00 or 0xff'
check "and exits non-zero" "$out" '^status 1$'

out=$(printf '' | timeout 60 "$hull_nes" --bogus "$rom" 2>&1; echo "status $?")
check "an unknown flag is usage" "$out" 'status 2'

head -c 100 /dev/zero > "$dir/bad.nes"
out=$(printf '' | timeout 60 "$hull_nes" "$dir/bad.nes"; echo "status $?")
check "a refused image is (error) and status 1" "$out" '^\(error ".*"\)$'
check "status 1" "$out" '^status 1$'

# A refusal: a program that jams at once, its state still readable.
printf 'NES\032\001\001' > "$dir/jam.nes"
head -c 10 /dev/zero >> "$dir/jam.nes"
{ printf '\002'; head -c 16377 /dev/zero; printf '\000\200\000\200\000\200'; head -c 8192 /dev/zero; } >> "$dir/jam.nes"
out=$(printf '(step)\n(cpu)\n' | timeout 60 "$hull_nes" "$dir/jam.nes")
check "a jam is (refused why (cycles N))" "$out" '^\(refused "jam \$02 at \$8000" \(cycles 7\)\)$'
check "and the machine is still readable" "$out" '^\(cpu \(pc 32768\)'

# The window: played under SDL's dummy video for 60 frames, the last
# written out -- the program's backdrop, $21, in Mesen's 2C02 colours.
out=$(SDL_VIDEODRIVER=dummy timeout 60 "$hull_nes" --window --frames 60 --screenshot "$dir/shot.ppm" "$rom" 2>&1; echo "status $?")
check "--window plays its frames and ends" "$out" '^status 0$'
colours=$(tail -c 184320 "$dir/shot.ppm" 2>/dev/null | od -An -v -tx1 -w3 | sort -u | tr -d ' ')
check "the picture is the backdrop, \$21 as \$64B0FF" "$colours" '^64b0ff$'
check "the screenshot is 256 by 240" "$(head -c 15 "$dir/shot.ppm" 2>/dev/null | tr '\n' ' ')" '^P6 256 240 255 $'

# A battery cartridge played keeps its save RAM in GAME.sav beside it:
# its program adds one to $6000 at each power-on.
"$nes_test" --write-battery-rom "$dir/bat.nes" || { echo "nes_wire_test: no battery ROM" >&2; exit 1; }
play() {
	SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy timeout 60 "$hull_nes" --window "$@" 2>&1
	echo "status $?"
}
first() { od -An -tu1 -N1 "$1" 2>/dev/null | tr -d ' '; }
out=$(play --frames 10 "$dir/bat.nes")
check "a battery game played writes its save beside it" "$out $(stat -c %s "$dir/bat.sav" 2>/dev/null)" '^status 0 8192$'
was=$(first "$dir/bat.sav")
out=$(play --frames 10 "$dir/bat.nes")
check "the next run loads it and writes it again" "$(first "$dir/bat.sav")" "^$((was + 1))\$"
SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy timeout 60 "$hull_nes" --window "$dir/bat.nes" 2>/dev/null &
pid=$!
sleep 2
kill -TERM "$pid"
wait "$pid"
check "a run ended by TERM, as hull stop ends it, writes it too" "$(first "$dir/bat.sav")" "^$((was + 2))\$"
out=$(printf '(prg-ram)\n' | timeout 60 "$hull_nes" "$dir/bat.nes")
check "the oracle never loads it: its power-on stays pinned" "$out" '^\(prg-ram "(00|ff)'
head -c 100 /dev/zero > "$dir/bat.sav"
out=$(play --frames 10 "$dir/bat.nes")
check "a save of another size is not loaded, and says so" "$out" 'bat.sav is 100 bytes, the cartridge keeps 8192'
check "and is not written over" "$(stat -c %s "$dir/bat.sav")" '^100$'
rm -f "$dir/program.sav"
out=$(play --frames 10 "$rom")
check "a cartridge with no battery writes none" "$(ls "$dir"/program.sav 2>&1)" 'No such file'

# --view: a viewer on the socket reads the header and whole frames, and
# what it writes is pad 1. The pad ROM's backdrop is $21 ($64B0FF), and
# $16 ($B53120) while A is held. view.py reads the next frame's first
# pixel after each step; a frame the same as the last is not sent, so
# each step waits for a change.
"$nes_test" --write-pad-rom "$dir/pad.nes" || { echo "nes_wire_test: no pad ROM" >&2; exit 1; }
cat > "$dir/view.py" <<'PY'
import socket, sys
s = socket.socket(socket.AF_UNIX)
s.settimeout(10)
s.connect(sys.argv[1])
f = s.makefile('rb')
print(f.readline().decode().strip())
def frame():
	data = f.read(8 + 256 * 240 * 3)[8:]
	return data[:3].hex() if len(data) == 256 * 240 * 3 else 'short'
for step in sys.argv[2:]:
	if step == 'read':
		print(frame())
	elif step.startswith('until='):
		seen = frame()
		while seen not in (step[6:], 'short'):
			seen = frame()
		print(seen)
	elif step == 'tap':
		s.send(b'\x01\x00')
	elif step == 'close':
		s.close()
		break
	else:
		s.send(bytes([int(step)]))
PY
SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy timeout 60 "$hull_nes" --window --frames 900 \
	--view "$dir/view.sock" "$dir/pad.nes" > /dev/null 2>&1 &
pid=$!
tries=0
until [ -S "$dir/view.sock" ] || [ "$tries" -ge 50 ]; do tries=$((tries + 1)); sleep 0.1; done
# The first read waits for the backdrop: a viewer may connect before the
# program has set it, and is sent the power-on picture first.
out=$(timeout 20 python3 -I "$dir/view.py" "$dir/view.sock" until=64b0ff 1 read 0 read 2>&1)
check "a viewer is told what it will be sent" "$out" '^hull-nes view 2 256 240 rgb$'
check "and sent the frame as it stands" "$(printf '%s\n' "$out" | sed -n 2p)" '^64b0ff$'
check "a button it holds is pad 1's" "$(printf '%s\n' "$out" | sed -n 3p)" '^b53120$'
check "and let go, is let go" "$(printf '%s\n' "$out" | sed -n 4p)" '^64b0ff$'
out=$(timeout 20 python3 -I "$dir/view.py" "$dir/view.sock" until=64b0ff 1 read close 2>&1)
out=$(timeout 20 python3 -I "$dir/view.py" "$dir/view.sock" until=64b0ff 2>&1)
check "a viewer that goes holding a button lets it go" "$(printf '%s\n' "$out" | tail -n 1)" '^64b0ff$'
# Pressed and let go in one write, as ssh may bring them together.
out=$(timeout 20 python3 -I "$dir/view.py" "$dir/view.sock" until=64b0ff tap read read 2>&1)
check "a tap shorter than a frame is still pressed" "$(printf '%s\n' "$out" | tail -n 2 | tr '\n' ' ')" '^b53120 64b0ff $'
kill -TERM "$pid" 2>/dev/null
wait "$pid"
check "the socket is removed when the game ends" "$(ls "$dir"/view.sock 2>&1)" 'No such file'

# --sound: a listener reads a line and then the mix, 48 kHz stereo. The
# tone ROM sounds 440 Hz, so a second of it crosses its mean about 880
# times.
"$nes_test" --write-tone-rom "$dir/tone.nes" || { echo "nes_wire_test: no tone ROM" >&2; exit 1; }
cat > "$dir/hear.py" <<'PY'
import socket, struct, sys
s = socket.socket(socket.AF_UNIX)
s.settimeout(10)
s.connect(sys.argv[1])
f = s.makefile('rb')
print(f.readline().decode().strip())
# Blocks: the frame number, the count of sample frames, the samples.
data, numbers = b'', []
while len(data) < 48000 * 4:
	head = f.read(12)
	if len(head) < 12:
		break
	number, count = struct.unpack('<QI', head)
	numbers.append(number)
	data += f.read(count * 4)
data = data[:48000 * 4]
print('numbered', all(b == a + 1 for a, b in zip(numbers, numbers[1:])) and len(numbers) > 30)
left = struct.unpack('<%dh' % (len(data) // 2), data)[0::2]
mean = sum(left) / max(len(left), 1)
print(len(data), max(left) - min(left), sum(1 for a, b in zip(left, left[1:]) if (a - mean) * (b - mean) < 0))
PY
SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy timeout 60 "$hull_nes" --window --frames 300 \
	--sound "$dir/sound.sock" "$dir/tone.nes" > /dev/null 2>&1 &
pid=$!
tries=0
until [ -S "$dir/sound.sock" ] || [ "$tries" -ge 50 ]; do tries=$((tries + 1)); sleep 0.1; done
out=$(timeout 20 python3 -I "$dir/hear.py" "$dir/sound.sock" 2>&1)
check "a listener is told what it will be sent" "$out" '^hull-nes sound 2 48000 2 s16le$'
check "each frame's block after its number, one after another" "$(printf '%s\n' "$out" | sed -n 2p)" '^numbered True$'
heard=$(printf '%s\n' "$out" | sed -n 3p)
check "and sent a second of the mix" "$heard" '^192000 '
check "which is the tone, at its pitch" "$heard" '^192000 ([1-9][0-9]{3,}) (8[2-9][0-9]|9[0-3][0-9])$'
kill -TERM "$pid" 2>/dev/null
wait "$pid"
check "the socket is removed when the game ends" "$(ls "$dir"/sound.sock 2>&1)" 'No such file'

# Installed (make install-nes): hull-nes beside a copy of its core, as in
# HULL_LIBEXEC, loads that copy by $ORIGIN, not the build tree's.
core=$(ldd "$abs_nes" | awk '$1 == "MesenCore.so" { print $3 }')
mkdir -p "$dir/libexec"
cp "$abs_nes" "$core" "$dir/libexec/"
check "an installed hull-nes loads the core beside it" \
	"$(ldd "$dir/libexec/hull-nes" | awk '$1 == "MesenCore.so" { print $3 }')" \
	"^$(realpath "$dir/libexec")/MesenCore.so\$"
installed=$(realpath "$dir/libexec/hull-nes")
out=$(cd / && printf '' | timeout 60 "$installed" "$abs_rom" 2>&1)
check "and starts" "$out" '^\(ready '

rm -rf "${dir:?}"
printf 'nes_wire_test: %d cases, %d failed\n' "$cases" "$failures"
[ "$failures" -eq 0 ]
