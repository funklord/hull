#!/bin/sh
# apple2_test.sh -- hull-apple2 (apple2/main.cpp): its requests on stdin,
# its window, view and control sockets. Arguments: the hull-apple2
# program and a directory of Apple II ROMs, AppleWin's file names -- the
# check uses the copies in the applewin checkout, which hull never builds
# in or installs. The disk it boots is apple2_boot_disk.py's: a boot
# sector that prints HULL BOOT and puts each key it reads on the second
# line, so no software is needed. Writes only under $BUILD_DIR/test/apple2, removed
# at its start and end; every run is bounded by timeout, and ends at end
# of input or after its --frames.

set -u

hull_apple2=$1
roms=$2
dir=${BUILD_DIR:?}/test/apple2
case $dir in
*/test/apple2) ;;
*) echo "apple2_test: $dir is not a test/apple2 directory" >&2; exit 2 ;;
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
mkdir -p "$dir/work"
dir=$(cd "$dir" && pwd)     # absolute: the runs below change directory
abs_apple2=$(realpath "$hull_apple2")
abs_roms=$(realpath "$roms")
disk=$dir/boot.dsk

python3 -I "$(dirname "$0")/apple2_boot_disk.py" "$disk" || { echo "apple2_test: no disk" >&2; exit 1; }
abs_disk=$(realpath "$disk")
python3 -I "$(dirname "$0")/apple2_boot_disk.py" --stick "$dir/stick.dsk" ||
	{ echo "apple2_test: no stick disk" >&2; exit 1; }
abs_stick=$dir/stick.dsk

# run [FLAG...]: hull-apple2 booting the disk, requests from stdin, from
# a directory of its own so anything it leaves is seen.
run() {
	(cd "$dir/work" && timeout 120 "$abs_apple2" --roms "$abs_roms" "$@" 2>>"$dir/stderr")
}

out=$(cd / && printf '' | timeout 120 "$abs_apple2" --roms "$abs_roms" 2>/dev/null)
check "it starts from another directory (the core found by its RUNPATH)" "$out" \
	'^\(ready \(version "hull-apple2 [^"]*"\) \(model "apple2e-enhanced"\) \(width 560\) \(height 384\)\)$'
check "end of input ends it, nothing more said" "$(printf '%s\n' "$out" | wc -l)" '^1$'

out=$(printf '(version)\n' | run)
check "the version names the core" "$out" '^\(version "hull-apple2 .*, AppleWin [0-9.]+"\)$'

out=$(cd "$dir/work" && printf '' | timeout 60 "$abs_apple2" --roms "$dir/none" 2>&1; echo "status $?")
check "with no ROMs it says which and where" "$out" \
	'^\(error "no Apple2e_Enhanced.rom in .*/none: hull ships none of Apple.s ROMs'
check "and fails" "$out" '^status 1$'

out=$(printf '(frames 120)\n(text)\n(memory 1024 9)\n(cpu)\n' | run --disk1 "$abs_disk")
check "frames run, (ok cycles)" "$out" '^\(ok [0-9]{6,}\)$'
check "the disk booted: its message on the first line" "$out" '^\(text "HULL BOOT      Apple //e  '
check "memory is hex, the screen's bytes" "$out" '^\(memory "c8d5cccca0c2cfcfd4"\)$'
check "cpu is a list of fields" "$out" \
	'^\(cpu \(pc 20[0-9]{2}\) \(a [0-9]+\) \(x [0-9]+\) \(y [0-9]+\) \(p [0-9]+\) \(s [0-9]+\) \(cycles [0-9]+\)\)$'

# Stepping, inside a frame: the boot sector's key loop is LDA $C000 at
# $0810 (2064), BPL $0810 at $0813 (2067), STA $C010 at $0815 (2069),
# STA $0480,X at $0818, INX at $081B, JMP at $081C (2076). (until) stops
# before LDA, (step) goes to BPL in 4 cycles and back in 3; the list form
# names which was reached; no key, (until 2069 2) gives up after two
# frames; a state is refused mid-frame; a key typed, (until 2069) arrives
# and three steps store it, X then 1 and $0480 the key.
out=$(printf '%s\n' '(until 2064)' '(step)' '(step)' '(save)' '(until (2064 2067) 5)' '(until 2069 2)' \
	'(frames 1)' '(key 65)' '(until 2069)' '(step 3)' '(memory 1152 1)' '(until 70000)' '(step 0)' |
	run --disk1 "$abs_disk" | tail -n +2)
sline() { printf '%s\n' "$out" | sed -n "$1p"; }
first=$(sline 1 | sed -n 's/^(reached \([0-9]*\))$/\1/p')
check "(until PC) stops before the instruction there" "$(sline 1) $(sline 2)" '^\(reached [0-9]+\) \(cpu \(pc 2067\) '
check "(step) runs the LDA, 4 cycles" "$(( $(sline 2 | sed -n 's/.*(cycles \([0-9]*\)))$/\1/p') - first ))" '^4$'
check "and the BPL back, 3 more" "$(sline 3)" '^\(cpu \(pc 2064\) .*\(cycles '"$((first + 7))"'\)\)$'
check "no state of a frame stopped in" "$(sline 4)" 'stopped inside a frame'
check "(until (PC ...)) says which was reached" "$(sline 5)" '^\(reached 2067 [0-9]+\)$'
check "(until PC MAX) gives up after MAX frames" "$(sline 6)" '^\(limit 2\)$'
check "(frames 1) ends the frame stopped in" "$(sline 7)" '^\(ok [0-9]+\)$'
check "a key typed, the loop goes on to store it" "$(sline 9)" '^\(reached [0-9]+\)$'
check "three steps store it: X 1, the key in A, at the JMP" "$(sline 10)" '^\(cpu \(pc 2076\) \(a 193\) \(x 1\) '
check "and $0480 holds it" "$(sline 11)" '^\(memory "c1"\)$'
out2=$(printf '%s\n' "(until ($(echo $(seq 9999 -2 9401)) 2067 11))" | run --disk1 "$abs_disk" | tail -n +2)
check "(until) at 302 addresses, in any order" "$out2" '^\(reached 2067 [0-9]+\)$'
check "an address past 64K is refused" "$(sline 12)" "6502's addresses"
check "and a step of none" "$(sline 13)" 'N from 1'

# The marks (respec's ask, hull/105), from power-on through the boot and
# a key: the sector's instructions, $0801 to $081E (2049, 30 bytes), taken
# and run, and $081F not; its message, $0820 to $0829, read by the LDA at
# $0803 (2051); the keyboard at $C000 by the LDA at $0810 (2064). The boot
# ROM in slot 6 read the sector as it decoded it, at $C6DC (50908), and
# its count at $0800 -- the code's bytes keep that read, the LDA's own
# operand at $0811 is not read by the LDA. (marks off) keeps them;
# (marks) before (marks on) is refused.
out=$(printf '%s\n' '(marks)' '(marks on)' '(frames 120)' '(key 65)' '(frames 5)' '(marks off)' '(frames 5)' \
	'(marks)' '(marks up)' |
	run --disk1 "$abs_disk" | tail -n +2)
mline() { printf '%s\n' "$out" | sed -n "$1p"; }
check "(marks) before (marks on) is refused" "$(mline 1)" 'no marks: \(marks on\) first'
check "(marks) answers runs" "$(mline 8)" '^\(marks \(size 65536\) \(executed \(.*\)\) \(read \(.*\)\)\)$'
# byte: each of these addresses as the marks have it, x executed, r PC read.
bytes=$(mline 8 | timeout 10 python3 -I -c '
import re, sys
line = sys.stdin.read()
executed, read = line.split("(read")
mark = {}
for start, length in re.findall(r"\((\d+) (\d+)\)", executed.split("(executed", 1)[1]):
	for a in range(int(start), int(start) + int(length)):
		mark[a] = "x"
for start, length, pc in re.findall(r"\((\d+) (\d+) (\d+)\)", read):
	for a in range(int(start), int(start) + int(length)):
		mark[a] = mark.get(a, "") + "r" + pc
print(" ".join("%d:%s" % (a, mark.get(a, "-")) for a in (2048, 2049, 2064, 2065, 2078, 2079, 2080, 2089, 2090, 49152)))
')
check "the sector run, its message and the keyboard read by their PCs" "$bytes" \
	'^2048:r50[0-9]{3} 2049:xr50908 2064:xr50908 2065:xr50908 2078:xr50908 2079:r50908 2080:r2051 2089:r2051 2090:r50908 49152:r2064$'
check "a word marks does not take" "$(mline 9)" '\(marks on\), \(marks off\) or \(marks\)'

out=$(printf '(frames 120)\n(type "hello\\nWORLD")\n(frames 30)\n(text)\n(key 33)\n(frame)\n(text)\n' | run --disk1 "$abs_disk")
check "typed text reaches the program a key at a time, Return included" "$out" \
	'^\(text "HULL BOOT[^"]*" "helloMWORLD +" '
check "one key as typed" "$out" '^\(text "HULL BOOT[^"]*" "helloMWORLD! +" '

out=$(printf '(frames 120)\n(type "AB")\n(frames 10)\n(save)\n' | run --disk1 "$abs_disk")
state=$(printf '%s\n' "$out" | sed -n 's/^(save "\([0-9a-f]*\)")$/\1/p')
check "save is one hex blob" "$state" '^[0-9a-f]{2000,}$'
out=$(printf '(frames 120)\n(type "XYZ")\n(frames 10)\n(load "%s")\n(frame)\n(text)\n(load "zz")\n' "$state" \
	| run --disk1 "$abs_disk")
check "a load puts the machine back as saved" "$out" '^\(text "HULL BOOT[^"]*" "AB +" '
check "a bad blob is refused" "$out" '^\(error "\(load '

# As respec's oracle (its note of 2026-12-14): a start the same every
# time, by the seed, and not by the clock; every write the 6502 makes;
# and the memory by space, the 6502's own view reading the ROM.
reproduced=$(for i in 1 2; do printf '(frames 300)\n(memory main 0 65536)\n(memory aux 0 65536)\n(cpu)\n' |
	run --disk1 "$abs_disk" | cksum; done | sort -u | wc -l)
check "two starts are the same, main and aux RAM and the 6502" "$reproduced" '^1$'
clocked=$(for i in 1 2; do printf '(frames 300)\n(memory main 0 65536)\n' |
	run --seed time --disk1 "$abs_disk" | cksum; done | sort -u | wc -l)
check "--seed time takes the power-on RAM from the clock" "$clocked" '^2$'
out=$(printf '(frames 120)\n(log on)\n(key 65)\n(frames 2)\n(drain)\n(drain)\n(log off)\n(key 66)\n(frames 2)\n(drain)\n' |
	run --disk1 "$abs_disk")
check "the log has each write: the strobe at \$C010, the key at \$0480, their PCs" "$out" \
	'^\(writes \(dropped 0\) \(2069 49168 193 [0-9]+\) \(2072 1152 193 [0-9]+\)\)$'
cycles=$(printf '%s\n' "$out" | sed -n 's/^(writes (dropped 0) (2069 49168 193 \([0-9]*\)) (2072 1152 193 \([0-9]*\)))$/\1 \2/p')
check "each at its cycle, a store's write its last" "$(echo "$cycles" | awk '{ print $2 - $1 }')" '^4$'
check "a drain empties it, and off records nothing" \
	"$(printf '%s\n' "$out" | grep -c '^(writes (dropped 0))$')" '^2$'
# (log on regs), respec's of 2026-12-15: A X Y P S as the instruction
# began. At $0815 and $0818 the key's $C1 in A and X at 0; P from LDA
# $C000, N set and Z clear. A JSR's pushes carry X as the call had it.
out=$(printf '(frames 120)\n(log on regs)\n(key 65)\n(frames 2)\n(drain)\n(log on)\n(key 66)\n(frames 2)\n(drain)\n' |
	run --disk1 "$abs_disk")
check "under regs, each write carries A X Y P S as its instruction began" "$out" \
	'^\(writes \(dropped 0\) \(2069 49168 193 [0-9]+ 193 0 [0-9]+ [0-9]+ [0-9]+\) \(2072 1152 193 [0-9]+ 193 0 [0-9]+ [0-9]+ [0-9]+\)\)$'
check "P as LDA \$C000 of a key left it: N set, Z clear" \
	"$(printf '%s\n' "$out" | grep '^(writes' | head -n 1 | sed -n 's/^(writes (dropped 0) (2069 49168 193 [0-9]* 193 0 [0-9]* \([0-9]*\) .*/\1/p' |
	   awk '{ print ($1 >= 128 && int($1 / 2) % 2 == 0) ? "yes" : "no" }')" '^yes$'
check "(log on) after it is the plain log again" "$(printf '%s\n' "$out" | tail -n 1)" \
	'^\(writes \(dropped 0\) \(2069 49168 194 [0-9]+\) \(2072 1153 194 [0-9]+\)\)$'
out=$(printf '(frames 120)\n(log on regs)\n(frames 1)\n(drain)\n' | run --disk1 "$abs_stick")
check "a JSR's pushes carry the X it was called with: 0, then 1" \
	"$(printf '%s\n' "$out" | grep -o '(20\(67\|75\) \(2[5-9][0-9]\|[34][0-9][0-9]\|50[0-9]\|51[01]\) [0-9]* [0-9]* [0-9]* [01] ' |
	   tr -d '(' | awk '{ print $1, $6 }' | sort -u | tr '\n' ' ')" '^2067 0 2075 1 $'
rom=$(od -An -tx1 -j 15360 -N 4 "$abs_roms/Apple2e_Enhanced.rom" | tr -d ' \n')
out=$(printf '(frames 120)\n(memory cpu 64512 4)\n(memory 1024 9)\n(memory main 1024 9)\n(memory aux 0 4)\n(memory rom 0 4)\n(memory main 65535 2)\n' |
	run --disk1 "$abs_disk")
check "the 6502's view reads the ROM where it is mapped" "$out" "^\\(memory \"$rom\"\\)\$"
check "main RAM by its name is main RAM" "$(printf '%s\n' "$out" | grep -c '^(memory "c8d5cccca0c2cfcfd4")$')" '^2$'
check "a //e has its aux RAM" "$out" '^\(memory "[0-9a-f]{8}"\)$'
check "a space with no name is refused" "$out" '^\(error "\(memory \[main\|aux\|cpu\]'
out=$(printf '(memory aux 0 4)\n' | run --model apple2-plus)
check "a II plus has no aux RAM" "$out" '^\(error "no such memory'

# The joystick: the stick disk keeps the buttons ($C061, $C062, bit 7,
# $80 while held) and both paddles (by the ROM's PREAD) at $0300.
out=$(printf '(frames 120)\n(memory 768 4)\n(stick 1)\n(frames 5)\n(memory 768 4)\n(stick 2)\n(frames 5)\n(memory 768 4)\n(stick 4)\n(frames 10)\n(memory 768 4)\n(stick 40)\n(frames 10)\n(memory 768 4)\n(stick 0)\n(frames 10)\n(memory 768 4)\n(stick 99)\n' |
	run --disk1 "$abs_stick")
memory=$(printf '%s\n' "$out" | sed -n 's/^(memory "\(.*\)")$/\1/p' | tr '\n' ' ')
check "the stick is centred and its buttons up until held" "$memory" '^00007f7f '
check "(stick 1) holds the Open Apple key, (stick 2) the Solid" "$memory" '^00007f7f 80007f7f 00807f7f '
check "the stick at its left, then its right and bottom" "$memory" ' 0000007f 0000ffff '
check "and 0 lets go" "$memory" ' 00007f7f $'
check "bits past the stick's are refused" "$out" '^\(error "\(stick N\)'

out=$(printf '(insert 2 "%s")\n(insert 1 "%s/none.dsk")\n(insert 3 "x")\n(eject 1)\n(eject 2)\n' \
	"$abs_disk" "$dir" | run --disk1 "$abs_disk")
check "an image into drive 2" "$(printf '%s\n' "$out" | sed -n 2p)" '^\(ok\)$'
check "a missing image is refused" "$out" '^\(error "cannot insert .*none.dsk"\)$'
check "a drive but 1 or 2 is refused" "$out" '^\(error "\(insert DRIVE'
check "a drive is emptied" "$(printf '%s\n' "$out" | sed -n 5,6p | tr '\n' ' ')" '^\(ok\) \(ok\) $'

out=$(printf '(frobnicate)\nnonsense\n(type 12)\n(frames 0)\n(memory 65535 2)\n' | run)
check "an unknown request is an error" "$out" '^\(error "unknown request \(frobnicate\)"\)$'
check "a line that is not a list is an error" "$out" '^\(error "a request is a list"\)$'
check "(type) takes a string" "$out" '^\(error "\(type '
check "frames counts from 1" "$out" '^\(error "\(frames N\)'
check "memory stays in its 64K" "$out" '^\(error "\(memory \[main\|aux\|cpu\] ADDR LENGTH\): within 64K'

out=$(printf '(frames 90)\n(text)\n' | run --model apple2-plus)
check "the Apple ][+ starts" "$out" '^\(ready .*\(model "apple2-plus"\)'
check "with its own banner" "$out" '^\(text "  +APPLE \]\['
out=$(printf '' | run --model apple2c 2>&1; echo "status $?")
check "an unknown model is refused" "$(cat "$dir/stderr")" 'no model apple2c'
out=$(printf '' | run --slot 4=z80; echo "status $?")
check "a card its slot cannot hold is refused" "$(cat "$dir/stderr")" 'no card 4=z80'

# A ROM directory the user filled: the model's ROM alone still starts
# (the Disk II's missing, so no disk boots), and a dump that is not the
# one AppleWin knows is used and said.
mkdir -p "$dir/mine"
cp "$abs_roms/Apple2e_Enhanced.rom" "$abs_roms/Apple2e_Enhanced_Video.rom" "$dir/mine/"
out=$(cd "$dir/work" && printf '(frames 60)\n(text)\n' | timeout 120 "$abs_apple2" --roms "$dir/mine" 2>&1)
check "the model's ROM alone starts the machine" "$out" '^\(text "  +Apple //e'
printf '\377' | dd of="$dir/mine/Apple2e_Enhanced_Video.rom" bs=1 seek=100 conv=notrunc 2>/dev/null
out=$(cd "$dir/work" && printf '' | timeout 120 "$abs_apple2" --roms "$dir/mine" 2>&1 >/dev/null)
check "a dump with another CRC is said, and used" "$out" \
	'Apple2e_Enhanced_Video.rom has CRC [0-9a-f]{8}, not the 2651014d AppleWin knows; using it'

check "nothing is left in the directory it ran in" "$(ls -A "$dir/work" | wc -l)" '^0$'

# The window, under SDL's dummy video: a screenshot of the booted disk,
# and the control socket typing into it as `hull type` would.
out=$(cd "$dir/work" && SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy timeout 120 "$abs_apple2" \
	--roms "$abs_roms" --window --frames 120 --screenshot "$dir/shot.ppm" --disk1 "$abs_disk" 2>&1; echo "status $?")
check "the window runs its frames and ends" "$out" '^status 0$'
check "its screenshot is the screen's size" "$(head -c 15 "$dir/shot.ppm" | tr '\n' ' ')" '^P6 560 384 255 '

SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy timeout 120 "$abs_apple2" --roms "$abs_roms" --window \
	--frames 3000 --disk1 "$abs_disk" --control "$dir/control.sock" --view "$dir/view.sock" \
	--sound "$dir/sound.sock" >/dev/null 2>&1 &
window=$!
out=$(timeout 60 python3 - "$dir" <<'EOF'
import os, socket, sys, time
d = sys.argv[1]
for _ in range(200):
	if all(os.path.exists(f"{d}/{n}.sock") for n in ("control", "view", "sound")):
		break
	time.sleep(0.05)

def ask(s, line):
	s.sendall(line.encode() + b"\n")
	reply = b""
	while not reply.endswith(b"\n"):
		reply += s.recv(65536)
	return reply.decode().strip()

c = socket.socket(socket.AF_UNIX)
c.connect(f"{d}/control.sock")

# Asked until it is so, 12 s at most and not a set time: on a busy host the
# disk took longer to boot than 2.5 s, and a key half a second to show.
def wait_text(there):
	end = time.monotonic() + 12
	while True:
		text = ask(c, "(text)")
		if there in text or time.monotonic() > end:
			return text
		time.sleep(0.05)

wait_text('"HULL BOOT')
print(ask(c, '(type "hi")'))
v = socket.socket(socket.AF_UNIX)
v.connect(f"{d}/view.sock")
v.sendall(b"!")                      # a key, typed by a viewer
header = b""
while not header.endswith(b"\n"):
	header += v.recv(1)
print("view", header.decode().strip())
frame = b""
while len(frame) < 8 + 560 * 384 * 3:
	frame += v.recv(8 + 560 * 384 * 3 - len(frame))
print("number", int.from_bytes(frame[:8], "little"))
frame = frame[8:]
print("frame", len(frame), "lit", sum(1 for i in range(0, len(frame), 3) if frame[i] > 128))
print(wait_text('" "hi!').split('" "')[1])
s = socket.socket(socket.AF_UNIX)
s.connect(f"{d}/sound.sock")
line = b""
while not line.endswith(b"\n"):
	line += s.recv(1)
print("sound", line.decode().strip())
EOF
)
kill "$window" 2>/dev/null
wait "$window" 2>/dev/null
check "the control socket answers a request" "$out" '^\(ok\)$'
check "the view socket says its picture's size" "$out" '^view hull-apple2 view 2 560 384 rgb$'
check "each after its frame number" "$out" '^number [1-9][0-9]*$'
check "then sends whole frames, the screen lit" "$out" '^frame 645120 lit [0-9]{3,}$'
check "text typed by control and a viewer's key reached the program" "$out" '^hi!'
check "the sound socket says its format" "$out" '^sound hull-apple2 sound 2 44100 2 s16le$'
check "the sockets are gone when it ends" "$(ls "$dir"/*.sock 2>/dev/null | wc -l)" '^0$'

# A viewer holds the joystick by a byte from $80, and lets go by leaving.
SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy timeout 120 "$abs_apple2" --roms "$abs_roms" --window \
	--frames 3000 --disk1 "$abs_stick" --control "$dir/control.sock" --view "$dir/view.sock" \
	>/dev/null 2>&1 &
window=$!
out=$(timeout 60 python3 - "$dir" <<'EOF'
import os, socket, sys, time
d = sys.argv[1]
for _ in range(200):
	if all(os.path.exists(f"{d}/{n}.sock") for n in ("control", "view")):
		break
	time.sleep(0.05)

def ask(line):
	c = socket.socket(socket.AF_UNIX)
	c.connect(f"{d}/control.sock")
	c.sendall(line.encode() + b"\n")
	reply = b""
	while not reply.endswith(b"\n"):
		reply += c.recv(65536)
	c.close()
	return reply.decode().strip()

# The disk's program keeps the button's byte: until it says `value`, 12 s
# at most, the disk still booting before the first.
def wait_button(value):
	end = time.monotonic() + 12
	while True:
		said = ask("(memory 768 1)")
		if said == f'(memory "{value}")' or time.monotonic() > end:
			return said
		time.sleep(0.05)

wait_button("00")
v = socket.socket(socket.AF_UNIX)
v.connect(f"{d}/view.sock")
v.sendall(b"\x81")                   # button 0, held
print("held", wait_button("80"))
v.close()
print("gone", wait_button("00"))
EOF
)
kill "$window" 2>/dev/null
wait "$window" 2>/dev/null
check "a viewer's byte from \$80 holds the joystick" "$out" '^held \(memory "80"\)$'
check "and its leaving lets go" "$out" '^gone \(memory "00"\)$'

rm -rf "${dir:?}"
echo "apple2_test: $cases cases, $failures failed"
[ "$failures" -eq 0 ]
