#!/bin/sh
# genesis_test.sh -- hull-genesis (project.md #genesis): its requests over
# Genesis Plus GX, held to a cartridge of the test's own, assembled here
# by hand so that every answer is known: its instructions, their 68000
# clocks, what they write and where. Argument: hull-genesis. Writes only
# under $BUILD_DIR/test/genesis, removed at its start and at a pass;
# each run of the program is under `timeout`.

set -u

genesis=$1
hull32x=${2:-}
dir=${BUILD_DIR:?}/test/genesis
case $dir in
*/test/genesis) ;;
*) echo "genesis_test: $dir is not a test/genesis directory" >&2; exit 2 ;;
esac
rm -rf "${dir:?}"
mkdir -p "$dir"
dir=$(cd "$dir" && pwd)

# The cartridge: the vectors (stack $FFFE00, reset at $200, the rest an
# RTE at $300), a header, and at $200:
#   $200 move.l #$12345678,d0        12 clocks
#   $206 move.w #$BEEF,$FF0000       20
#   $20E move.w #$8104,$C00004       the VDP's mode 5, display off
#   $216 move.w #$8F02,$C00004       its auto-increment 2
#   $21E move.l #$40000000,$C00004   VRAM written from 0
#   $228 move.w #$1234,$C00000
#   $230 move.l #$C0000000,$C00004   CRAM written from 0
#   $23A move.w #$0EEE,$C00000
#   $242 addq.w #1,$FF0002           a counter, for ever
#   $248 bra.s $242
timeout 30 python3 -I - "$dir/test.md" <<'PY'
import struct, sys
rom = bytearray(0x8000)
struct.pack_into(">II", rom, 0, 0x00FFFE00, 0x200)
for v in range(2, 64):
	struct.pack_into(">I", rom, 4 * v, 0x300)
def text(at, s, n):
	rom[at:at + n] = s.ljust(n).encode()
text(0x100, "SEGA GENESIS", 16)
text(0x110, "(C)HULL 2026.DEC", 16)
text(0x120, "HULL GENESIS TEST", 48)
text(0x150, "HULL GENESIS TEST", 48)
text(0x180, "GM 00000000-00", 14)
text(0x190, "J", 16)
struct.pack_into(">IIII", rom, 0x1A0, 0, 0x7FFF, 0xFF0000, 0xFFFFFF)
text(0x1B0, "", 64)
text(0x1F0, "JUE", 16)
code = bytes.fromhex(
	"203C12345678" "33FCBEEF00FF0000" "33FC810400C00004" "33FC8F0200C00004"
	"23FC4000000000C00004" "33FC123400C00000" "23FCC000000000C00004" "33FC0EEE00C00000"
	"527900FF0002" "60F8")
rom[0x200:0x200 + len(code)] = code
rom[0x300:0x302] = bytes.fromhex("4E73")
open(sys.argv[1], "wb").write(rom)
PY

# The requests, a line each, and the replies, a line each, both kept;
# then each case reads the replies by the request's number.
timeout 60 python3 -I - "$genesis" "$dir" <<'PY' > "$dir/talk.out" 2> "$dir/talk.err"
import subprocess, sys
genesis, d = sys.argv[1], sys.argv[2]
requests = [
	"(step)",                                   # 1
	"(step 1)",                                 # 2
	"(memory ram 0 2)",                         # 3
	"(memory 16711680 2)",                      # 4
	"(log on regs)",                            # 5
	"(step 6)",                                 # 6
	"(drain)",                                  # 7
	"(memory vram 0 2)",                        # 8
	"(memory cram 0 2)",                        # 9
	"(log off)",                                # 10
	"(frames 2)",                               # 11
	"(memory ram 2 2)",                         # 12
	"(save)",                                   # 13
	"(frames 3)",                               # 14
	"(memory ram 2 2)",                         # 15
	None,                                       # 16: (load "the state 13 gave")
	"(memory ram 2 2)",                         # 17
	"(cpu)",                                    # 18
	"(cpu set (d1 7) (pc 578))",                # 19
	"(poke ram 4 \"abcd\")",                    # 20
	"(memory ram 4 2)",                         # 21
	"(poke vram 0 \"00\")",                     # 22
	"(pad 1 up start)",                         # 23
	"(pad 2 4)",                                # 24
	"(memory sram 0 1)",                        # 25
	"(memory ram 65535 2)",                     # 26
	"(screenshot \"" + d + "/shot.ppm\")",      # 27
	"(nonsense)",                               # 28
	"(frames x)",                               # 29
	"(version)",                                # 30
	"(quit)",                                   # 31
]
p = subprocess.Popen([genesis, d + "/test.md"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                     text=True, bufsize=1)
print("0", p.stdout.readline().strip())
replies = {}
for n, line in enumerate(requests, 1):
	if line is None:
		line = "(load " + replies[13][len("(state "):-1] + ")"
	p.stdin.write(line + "\n")
	p.stdin.flush()
	replies[n] = p.stdout.readline().strip()
	# A state is long: the case reads its head only.
	print(n, replies[n] if n != 13 else replies[n][:40])
p.stdin.close()
print("status", p.wait(timeout=20))
PY

cases=0
failures=0
fail() {
	failures=$((failures + 1))
	printf 'FAIL: %s\n' "$1"
	printf '%s\n' "$2" | cut -c1-400 | sed 's/^/    /'
}
# reply N: the reply to request N.
reply() {
	sed -n "s/^$1 //p" "$dir/talk.out"
}
# has NAME N PATTERN: reply N matches PATTERN, an extended regex.
has() {
	cases=$((cases + 1))
	reply "$2" | grep -Eq -- "$3" || fail "$1" "$(reply "$2")"
}

# The picture's size is the VDP's as it stands: at power-on its mode 4's.
has "ready names the cartridge, its size and region" 0 \
	'^\(ready \(version "[^"]+"\) \(model "genesis"\) \(region "usa"\) \(pal 0\) \(width 256\) \(height 192\) \(rom \(size 32768\) \(name "HULL GENESIS TEST"\)\)\)$'
has "a step runs move.l #imm,d0: d0 set, pc on, 12 clocks" 1 '\(d0 305419896\) .*\(pc 518\) .*\(last 12\)\)$'
has "and the stack is the vector's" 1 '\(a7 16776704\)'
has "the next, move.w #imm,abs.l, 20 clocks" 2 '\(pc 526\) .*\(last 20\)\)$'
has "work RAM by its offset, in the 68000's byte order" 3 '^\(memory "beef"\)$'
has "and by its 68000 address" 4 '^\(memory "beef"\)$'
has "the log turned on" 5 '^\(ok\)$'
has "six steps on, at the counter" 6 '\(pc 578\)'
has "the drain begins with nothing dropped" 7 '^\(writes \(dropped 0\) '
# SR $2708: supervisor, mask 7, and N from move.w #$BEEF.
has "a 68000 write: PC, address, value, size, with D0 and SR" 7 \
	'\(w 526 12582916 33028 2 [0-9]+ 305419896 0 0 0 0 0 0 0 0 0 0 0 0 0 0 16776704 9992\)'
has "a long write is one entry of size 4" 7 '\(w 542 12582916 1073741824 4 '
has "a VRAM write, where it lands" 7 '\(vram 552 0 4660 [0-9]+\)'
has "a CRAM write, as the 68000 wrote it" 7 '\(cram 570 0 3822 [0-9]+\)'
has "VRAM read back" 8 '^\(memory "1234"\)$'
has "CRAM read back as the 68000 wrote it" 9 '^\(memory "0eee"\)$'
has "frames answer the clock" 11 '^\(ok [0-9]+\)$'
has "the counter has counted" 12 '^\(memory "[0-9a-f]{4}"\)$'
cases=$((cases + 1))
[ "$(reply 12)" != '(memory "0000")' ] || fail "the counter did not count" "$(reply 12)"
has "a state saved" 13 '^\(state "[0-9a-f]+'
has "loaded" 16 '^\(ok\)$'
cases=$((cases + 1))
[ "$(reply 17)" = "$(reply 12)" ] && [ "$(reply 15)" != "$(reply 12)" ] ||
	fail "the state did not bring the counter back" "12: $(reply 12) 15: $(reply 15) 17: $(reply 17)"
c11=$(reply 11 | sed 's/^(ok \([0-9]*\))$/\1/')
c18=$(reply 18 | sed 's/.*(cycles \([0-9]*\)).*/\1/')
cases=$((cases + 1))
[ "$c11" = "$c18" ] || fail "the clock came back with the state" "after the frames: $c11, after the load: $c18"
has "registers set" 19 '\(d1 7\) .*\(pc 578\)'
has "a poke into RAM" 20 '^\(ok 2\)$'
has "read back" 21 '^\(memory "abcd"\)$'
has "a poke into VRAM is refused" 22 'through its ports'
has "a pad's buttons by name" 23 '^\(ok 129\)$'
has "and by bits" 24 '^\(ok 4\)$'
has "a space that is not one" 25 'the spaces are rom, ram'
has "a range past the end" 26 'past the space'
has "a screenshot" 27 '^\(ok\)$'
cases=$((cases + 1))
[ "$(head -c 3 "$dir/shot.ppm" 2>/dev/null)" = "$(printf 'P6\n')" ] ||
	fail "the screenshot is not a PPM" "$(head -c 20 "$dir/shot.ppm" | od -c | head -2)"
# A frame drawn after the cartridge's mode 5, H32 and V28: 256 x 224.
printf '(step 8)\n(frames 2)\n(screenshot "%s/shot2.ppm")\n' "$dir" |
	timeout 20 "$genesis" "$dir/test.md" > /dev/null 2>&1
cases=$((cases + 1))
[ "$(head -c 11 "$dir/shot2.ppm" 2>/dev/null)" = "$(printf 'P6\n256 224')" ] ||
	fail "a frame in mode 5 is not a 256 x 224 picture" "$(head -c 20 "$dir/shot2.ppm" | od -c | head -2)"
has "a request it does not take" 28 'not a request'
has "a count that is not one" 29 '\(frames N\)'
has "its version" 30 '^\(version "hull-genesis [^"]+ \(Genesis Plus GX\)"\)$'
has "quit" 31 '^\(ok\)$'
has "and it exits 0" status '^0$'
cases=$((cases + 1))
grep -q 'hull-genesis: info: .*32768 bytes, region usa, power-on RAM zeroed' "$dir/talk.err" ||
	fail "stderr does not say what was loaded" "$(cat "$dir/talk.err")"

# The power-on RAM: zeroed without a seed, the seed's with one, the same
# for the same seed, another for another.
ram() { # SEED...: the first 8 bytes of work RAM at power-on
	printf '(memory ram 256 8)\n' | timeout 20 "$genesis" "$@" "$dir/test.md" 2>/dev/null | sed -n 2p
}
zero=$(ram)
five=$(ram --seed 5)
again=$(ram --seed 5)
six=$(ram --seed 6)
cases=$((cases + 1))
[ "$zero" = '(memory "0000000000000000")' ] || fail "power-on RAM is not zeroed without a seed" "$zero"
cases=$((cases + 1))
[ "$five" = "$again" ] && [ "$five" != "$zero" ] && [ "$five" != "$six" ] ||
	fail "a seed's RAM is not its own and the same each time" "5: $five again: $again 6: $six"

# A file that is no cartridge, and the flags.
printf 'not a rom' > "$dir/junk.txt"
out=$(timeout 20 "$genesis" "$dir/nothing.md" < /dev/null 2>&1; echo "status $?")
cases=$((cases + 1))
printf '%s\n' "$out" | grep -q 'nothing.md cannot be read: No such file or directory")' &&
	printf '%s\n' "$out" | grep -q 'status 1' || fail "a missing ROM is said so, status 1" "$out"
out=$(timeout 20 "$genesis" --region mars "$dir/test.md" < /dev/null 2>&1; echo "status $?")
cases=$((cases + 1))
printf '%s\n' "$out" | grep -q 'status 2' || fail "a region that is not one is refused" "$out"
out=$(printf '(cpu)\n' | timeout 20 "$genesis" --region europe "$dir/test.md" 2>/dev/null | head -1)
cases=$((cases + 1))
printf '%s\n' "$out" | grep -q '(region "europe") (pal 1)' || fail "--region europe is a PAL Mega Drive" "$out"
out=$(timeout 10 "$genesis" --version 2>&1)
cases=$((cases + 1))
printf '%s\n' "$out" | grep -Eq '^hull-genesis [^ ]+ \(Genesis Plus GX\)$' || fail "--version" "$out"

# The Mega CD (genesis_mcd.py): a disc boots from a BIOS of the test's
# own, which writes $CAFE to PRG-RAM through the main 68000's window and
# turns the backdrop green.
mkdir -p "$dir/mcd/bios" "$dir/mcd/none" "$dir/data/hull/megacd-bios"
timeout 30 python3 -I "$(dirname "$0")/genesis_mcd.py" "$dir/mcd" || fail "the test disc was not made" ""
cd_talk() { # REQUESTS FLAGS...: the replies, the ready line first
	requests=$1
	shift
	# The requests are the format: they hold no %, and \\n ends each.
	printf "$requests" | timeout 30 "$genesis" "$@" 2>&1
}
out=$(cd_talk '(frames 5)\n(memory prg 0 2)\n(cpu sub)\n(memory bram 0 8192)\n(memory wram 0 2)\n' \
	--bios "$dir/mcd/bios" "$dir/mcd/disc.iso")
check_cd() { # NAME PATTERN
	cases=$((cases + 1))
	printf '%s\n' "$out" | grep -Eq -- "$2" || fail "$1" "$out"
}
check_cd "a disc is a Mega CD, its tracks and name the image's" \
	'^\(ready .*\(model "mega-cd"\) \(region "usa"\) .*\(disc \(tracks 1\) \(name "HULL TEST DISC"\)\)\)$'
check_cd "the region read from the disc" 'region usa, its BIOS from'
check_cd "the BIOS ran, PRG-RAM written through the main 68000's window" '^\(memory "cafe"\)$'
check_cd "the sub 68000's registers, held in reset" '^\(cpu \(d0 0\) .*\(stopped [01]\)\)$'
# Its length counted, not a {16384}: grep built that into a machine of so
# many states that it took minutes of processor time, over ten at load 120.
cases=$((cases + 1))
bram=$(printf '%s\n' "$out" | sed -n 's/^(memory "\([0-9a-f]*\)")$/\1/p' | awk 'length($0) == 16384 { n++ } END { print n + 0 }')
[ "$bram" = 1 ] || fail "its 8K backup RAM" "$out"
check_cd "its word RAM" '^\(memory "[0-9a-f]{4}"\)$'
out=$(cd_talk '(quit)\n' --bios "$dir/mcd/bios" "$dir/mcd/tracks.cue")
check_cd "a cue sheet's tracks, data and audio" '\(disc \(tracks 2\) \(name "HULL TEST DISC"\)\)'
out=$(cd_talk '(frames 3)\n(memory prg 0 2)\n' --bios "$dir/mcd/bios" "$dir/mcd/disc.chd")
check_cd "a CHD's tracks and name, read by libchdr" '\(disc \(tracks 2\) \(name "HULL TEST DISC"\)\)'
check_cd "and the disc boots from it" '^\(memory "cafe"\)$'
# An audio track as Ogg Vorbis beside the image, named as dumps name
# them (disc02.ogg), decoded by tremor: where sox and oggenc are here.
if command -v sox > /dev/null && command -v oggenc > /dev/null; then
	mkdir -p "$dir/ogg"
	cp "$dir/mcd/disc.iso" "$dir/ogg/oggdisc.iso"
	sox -n -r 44100 -c 2 -b 16 "$dir/ogg/tone.wav" synth 2 sine 440 2> /dev/null
	oggenc -Q -o "$dir/ogg/oggdisc02.ogg" "$dir/ogg/tone.wav"
	rm -f "$dir/ogg/tone.wav"
	out=$(cd_talk '(quit)\n' --bios "$dir/mcd/bios" "$dir/ogg/oggdisc.iso")
	check_cd "an Ogg audio track beside the image is the disc's second" '\(disc \(tracks 2\)'
else
	echo "genesis_test: no sox or oggenc: an Ogg audio track not tried"
fi
out=$(cd_talk '(memory prg 0 2)\n(cpu sub)\n' "$dir/test.md")
check_cd "a cartridge has no PRG-RAM" 'prg, wram and bram are a Mega CD.s'
check_cd "nor a second 68000" 'a Mega CD.s second 68000, and this machine has none'
out=$(cd_talk '' --bios "$dir/mcd/none" "$dir/mcd/disc.iso"; echo "status $?")
check_cd "a disc with no BIOS is refused, saying what is wanted" \
	'boots from the console.s BIOS, and .*/mcd/none has none: the user.s own dump, as bios_CD_U.bin'
check_cd "and ends 1" '^status 1$'
cp "$dir/mcd/bios/bios_CD_U.bin" "$dir/data/hull/megacd-bios/"
out=$(printf '(memory prg 0 2)\n(frames 2)\n(memory prg 0 2)\n' |
	XDG_DATA_HOME=$dir/data timeout 30 "$genesis" "$dir/mcd/disc.iso" 2>&1)
check_cd "without --bios the user's own data home is read" '/data/hull/megacd-bios'
check_cd "and the disc boots from it" '^\(memory "cafe"\)$'
# Played on the window, the BIOS's green backdrop; backup RAM formatted
# and, untouched, not written.
SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy timeout 30 "$genesis" --window --frames 20 \
	--screenshot "$dir/cd.ppm" --bios "$dir/mcd/bios" "$dir/mcd/disc.iso" > "$dir/cd.out" 2>&1
out="$(cat "$dir/cd.out") status $?"
check_cd "a disc plays on the window" 'backup RAM formatted and empty'
cases=$((cases + 1))
green=$(timeout 20 python3 -I -c '
import sys
d = open(sys.argv[1], "rb").read()
px = d[d.index(b"255\n") + 4:]
at = (120 * 320 + 160) * 3
print(px[at:at + 3].hex())' "$dir/cd.ppm" 2>&1)
[ "$green" = 00ee00 ] || fail "the BIOS's green backdrop is drawn" "$green"
cases=$((cases + 1))
[ ! -e "$dir/mcd/disc.brm" ] || fail "an untouched backup RAM is written" "$(ls -l "$dir/mcd")"

# (until), respec's ask: the counter loop's addq at $242 reached, the
# counter read there and the next arrival 30 clocks on (addq 20, bra 10);
# a step from that stop, inside the frame, to the bra; no state of a frame
# stopped in; a list of addresses answered with the one reached; MAX
# frames given up on; and the log holding the loop's write between two
# arrivals.
out=$(printf '%s\n' '(until 578)' '(memory ram 2 2)' '(until 578)' '(memory ram 2 2)' '(step)' '(save)' \
	'(until (584 9999) 3)' '(until (9999) 2)' '(frames 1)' '(log on)' '(until 578)' '(until 578)' '(drain)' \
	'(until 578 0)' |
	timeout 30 "$genesis" "$dir/test.md" 2> /dev/null | tail -n +2)
gline() { printf '%s\n' "$out" | sed -n "$1p"; }
first=$(gline 1 | sed -n 's/^(reached \([0-9]*\))$/\1/p')
second=$(gline 3 | sed -n 's/^(reached \([0-9]*\))$/\1/p')
cases=$((cases + 1))
[ -n "$first" ] && [ "$(gline 2)" = '(memory "0000")' ] || fail "(until PC) stops before the instruction there runs" "$out"
cases=$((cases + 1))
[ -n "$second" ] && [ $((second - first)) -eq 30 ] && [ "$(gline 4)" = '(memory "0001")' ] ||
	fail "and the next (until) one turn of the loop on, 30 clocks" "$out"
cases=$((cases + 1))
# 20 clocks, or 22 where the 68000's refresh delay falls in it.
gline 5 | grep -Eq '\(pc 584\) .*\(last 2[02]\)\)$' || fail "(step) from a stop runs the addq, 20 clocks, inside the frame" "$(gline 5)"
cases=$((cases + 1))
gline 6 | grep -q 'stopped inside a frame' || fail "no state of a frame stopped in" "$(gline 6)"
cases=$((cases + 1))
gline 7 | grep -Eq '^\(reached 584 [0-9]+\)$' || fail "(until (PC ...)) says which was reached" "$(gline 7)"
cases=$((cases + 1))
gline 8 | grep -q '^(limit 2)$' || fail "(until (PC) MAX) gives up after MAX frames" "$(gline 8)"
# As many addresses as are asked for, in any order (respec's, one for each
# of a game's rules): 300 of them, the loop's among the last, and none.
many=$(seq 9999 -2 9401)
cases=$((cases + 1))
printf '%s\n' "(until ($(echo $many) 584 11) 3)" "(until ($(echo $many)) 2)" |
	timeout 30 "$genesis" "$dir/test.md" 2> /dev/null | tail -n +2 > "$dir/many"
sed -n 1p "$dir/many" | grep -Eq '^\(reached 584 [0-9]+\)$' && sed -n 2p "$dir/many" | grep -q '^(limit 2)$' ||
	fail "(until) at 302 addresses stops at its own and at no other" "$(cat "$dir/many")"
cases=$((cases + 1))
gline 9 | grep -Eq '^\(ok [0-9]+\)$' && gline 10 | grep -q '^(ok)$' || fail "(frames 1) and (log on) after" "$out"
cases=$((cases + 1))
gline 13 | grep -Eq '^\(writes \(dropped 0\) \(w 578 16711682 [0-9]+ 2 [0-9]+\)\)$' ||
	fail "the log holds the loop's one write between two arrivals" "$(gline 13)"
cases=$((cases + 1))
gline 14 | grep -q 'MAX frames from 1' || fail "a MAX of 0 is refused" "$(gline 14)"

# The 32X, hull-32x over PicoDrive, where it is given: a cartridge of the
# test's own (sega32x_rom.py) whose master SH-2 writes $CAFEF00D to
# SDRAM $06001000 and waits at $06000006, no BIOS needed.
if [ -n "$hull32x" ]; then
	timeout 30 python3 -I "$(dirname "$0")/sega32x_rom.py" "$dir/test.32x" || fail "the 32X cartridge was not made" ""
	out=$(printf '(frames 30)\n(memory sdram 4096 4)\n(cpu master)\n(cpu)\n(memory dram 0 2)\n(memory vram 0 2)\n(version)\n' |
		XDG_DATA_HOME=$dir/none timeout 30 "$hull32x" "$dir/test.32x" 2> "$dir/32x.err")
	first=$(printf '%s\n' "$out" | head -n 1)
	cases=$((cases + 1))
	printf '%s\n' "$first" | grep -Eq '^\(ready \(version "[^"]+"\) \(model "32x"\) \(region "usa"\) .*\(rom \(size 32768\) \(name "HULL 32X TEST"\)\)\)$' ||
		fail "hull-32x's first line is its ready, PicoDrive's own print kept off it" "$out"
	check_cd "the master SH-2 wrote SDRAM" '^\(memory "cafef00d"\)$'
	check_cd "and waits at its loop, its registers as loaded" \
		'^\(cpu \(r0 [0-9]+\) \(r1 100667392\) \(r2 3405705229\) .*\(pc 100663302\) '
	check_cd "the 68000's registers" '^\(cpu \(d0 0\) .*\(pc 528\) '
	check_cd "the frame buffers' space" '^\(memory "[0-9a-f]{4}"\)$'
	check_cd "a space that is not one" 'the spaces are rom, ram, sdram and dram'
	check_cd "its version" '^\(version "hull-32x [^"]+ \(PicoDrive\)"\)$'
	cases=$((cases + 1))
	grep -q 'the 32X is switched on by the cartridge' "$dir/32x.err" &&
		grep -q "the 32X's BIOS PicoDrive's own work" "$dir/32x.err" || fail "stderr says the 32X came on, BIOS-less" "$(cat "$dir/32x.err")"
	SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy XDG_DATA_HOME=$dir/none timeout 30 "$hull32x" --window \
		--frames 20 --screenshot "$dir/32x.ppm" "$dir/test.32x" > /dev/null 2>&1
	cases=$((cases + 1))
	[ "$(head -c 11 "$dir/32x.ppm" 2>/dev/null)" = "$(printf 'P6\n320 240')" ] ||
		fail "hull-32x plays on the window, its picture 320 x 240" "$(head -c 20 "$dir/32x.ppm" | od -c | head -2)"
	# (save) and (load): a state taken at frame 1, before the SH-2 has
	# written, brings back the empty SDRAM and the frame count after 30
	# more; a state PicoDrive refuses is said, the machine as it was.
	out=$(timeout 60 python3 -I - "$hull32x" "$dir/test.32x" "$dir/none" <<'PY'
import os, subprocess, sys
env = dict(os.environ, XDG_DATA_HOME=sys.argv[3])
p = subprocess.Popen(sys.argv[1:3], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                     stderr=subprocess.DEVNULL, text=True, env=env)
def r(line):
	p.stdin.write(line + "\n")
	p.stdin.flush()
	return p.stdout.readline().strip()
p.stdout.readline()
r("(frame)")
state = r("(save)")
print("saved", "yes" if state.startswith('(state "') else state[:60])
r("(frames 30)")
print("before", r("(memory sdram 4096 4)"))
print("load", r("(load " + state[len("(state "):-1] + ")"))
print("after", r("(memory sdram 4096 4)"))
print("count", r("(frame)"))
print("short", r('(load "00")'))
print("refused", r('(load "' + "00" * 64 + '")'))
print("still", r("(frame)"))
p.stdin.close()
PY
)
	check_cd "(save) gives the whole machine as a state" '^saved yes$'
	check_cd "frames on, the master SH-2 has written" '^before \(memory "cafef00d"\)$'
	check_cd "and the state loads" '^load \(ok\)$'
	check_cd "bringing back SDRAM as it was" '^after \(memory "00000000"\)$'
	check_cd "and the frame count with it" '^count \(ok 2\)$'
	check_cd "a state too short is refused" '^short \(error "\(load \\"HEX\\"\), a state \(save\) gave"\)$'
	check_cd "one PicoDrive refuses is said" '^refused \(error "PicoDrive refused the state"\)$'
	check_cd "and the machine goes on as it was" '^still \(ok 3\)$'
	# Stepping and the log, inside a frame: the 68000's code is move.b
	# #1,$A15101 at $200, move.b #3,$A15101 at $208, bra.s to itself at
	# $210. (step) runs the first, the log holding its write; (until)
	# stops at the loop; (cpu set) moves it, (poke) writes RAM, and a
	# state is refused until (frames 1) has ended the frame stopped in.
	out=$(printf '%s\n' '(log on)' '(step)' '(drain)' '(step 2)' '(until 528)' '(save)' \
		'(until (512 9999) 2)' '(frames 1)' '(cpu set (d3 77) (pc 512))' '(step)' '(poke ram 16 "beef")' '(memory ram 16 2)' \
		'(until 528 x)' '(drain)' |
		XDG_DATA_HOME=$dir/none timeout 30 "$hull32x" "$dir/test.32x" 2> /dev/null | tail -n +2)
	line() { printf '%s\n' "$out" | sed -n "$1p"; }
	cases=$((cases + 1))
	line 1 | grep -q '^(ok)$' || fail "(log on) is taken" "$out"
	cases=$((cases + 1))
	line 2 | grep -Eq '^\(cpu \(d0 0\) .*\(pc 520\) \(sr [0-9]+\) \(cycles [1-9][0-9]*\)\)$' ||
		fail "(step) runs one instruction, the 68000 then at \$208" "$(line 2)"
	cases=$((cases + 1))
	line 3 | grep -Eq '^\(writes \(dropped 0\) \(w 512 10572033 1 1 [0-9]+\)\)$' ||
		fail "the log holds its write: pc, address, value, size, clock" "$(line 3)"
	cases=$((cases + 1))
	line 4 | grep -Eq '\(pc 528\)' || fail "(step 2) runs two more, to the loop" "$(line 4)"
	cases=$((cases + 1))
	line 5 | grep -Eq '^\(reached [0-9]+\)$' || fail "(until PC) stops at the next arrival there" "$(line 5)"
	cases=$((cases + 1))
	line 6 | grep -q 'stopped inside a frame' || fail "no state of a frame stopped in" "$(line 6)"
	cases=$((cases + 1))
	line 7 | grep -q '^(limit 2)$' || fail "(until (PC ...) MAX) gives up after MAX frames, at a frame's end" "$(line 7)"
	cases=$((cases + 1))
	line 8 | grep -Eq '^\(ok [0-9]+\)$' || fail "(frames 1) ends it" "$(line 8)"
	cases=$((cases + 1))
	line 9 | grep -Eq '\(d3 77\) .*\(pc 512\)' || fail "(cpu set) sets registers, pc among them" "$(line 9)"
	cases=$((cases + 1))
	line 10 | grep -Eq '\(d3 77\) .*\(pc 520\)' || fail "and the 68000 runs on from there" "$(line 10)"
	cases=$((cases + 1))
	line 11 | grep -q '^(ok 2)$' && line 12 | grep -q '^(memory "beef")$' || fail "(poke) writes RAM as (memory) reads it" "$out"
	cases=$((cases + 1))
	line 13 | grep -q 'MAX frames from 1' || fail "a bad (until) is said" "$(line 13)"
	cases=$((cases + 1))
	# The SH-2s' writes between them, (m ...) and (s ...).
	line 14 | grep -Eq '^\(writes \(dropped 0\) \(w 520 10572033 3 1 [0-9]+\) .*\(w 512 10572033 1 1 [0-9]+\)\)$' ||
		fail "the log holds the 68000's writes since: \$208's, and the moved 68000's" "$(line 14)"
	cases=$((cases + 1))
	printf '%s\n' "(until ($(echo $many) 528 11) 3)" "(until ($(echo $many)) 2)" "(until master ($(echo $many) 100663302) 30)" |
		XDG_DATA_HOME=$dir/none timeout 30 "$hull32x" "$dir/test.32x" 2> /dev/null | tail -n +2 > "$dir/many"
	sed -n 1p "$dir/many" | grep -Eq '^\(reached 528 [0-9]+\)$' && sed -n 2p "$dir/many" | grep -q '^(limit 2)$' &&
		sed -n 3p "$dir/many" | grep -Eq '^\(reached 100663302 [0-9]+\)$' ||
		fail "(until) at 302 addresses, the 68000's and the master's" "$(cat "$dir/many")"
	# The SH-2s: the 68000 switches the 32X on, (until master) stops the
	# master before its loop's bra at $06000006, after its mov.l has
	# written SDRAM, which the log holds as the master's (m); a step goes
	# to the bra's delay slot, the next back to the bra; the slave is met
	# at the same loop; and an SH-2 of a 32X not yet on is said.
	out=$(printf '%s\n' '(step master)' '(log on)' '(step 2)' '(until master 100663302 30)' '(memory sdram 4096 4)' \
		'(drain)' '(step master)' '(step master)' '(until slave (100663302) 5)' '(step)' |
		XDG_DATA_HOME=$dir/none timeout 30 "$hull32x" "$dir/test.32x" 2> /dev/null | tail -n +2)
	cases=$((cases + 1))
	line 1 | grep -q 'not switched on' || fail "an SH-2 of a 32X not on is said" "$(line 1)"
	cases=$((cases + 1))
	line 4 | grep -Eq '^\(reached [0-9]+\)$' && line 5 | grep -q '^(memory "cafef00d")$' ||
		fail "(until master PC) stops the master at its loop, SDRAM written" "$out"
	cases=$((cases + 1))
	line 6 | grep -Eq '\(m 100663300 100667392 3405705229 4 [0-9]+\)' ||
		fail "the log holds the master's write, its mov.l's address" "$(line 6)"
	cases=$((cases + 1))
	line 7 | grep -Eq '\(ppc 100663304\)\)$' && line 8 | grep -Eq '\(ppc 100663302\)\)$' ||
		fail "(step master) goes to the bra's delay slot, and back to the bra" "$out"
	cases=$((cases + 1))
	line 9 | grep -Eq '^\(reached 100663302 [0-9]+\)$' || fail "(until slave (PC ...)) meets the slave" "$(line 9)"
	cases=$((cases + 1))
	line 10 | grep -Eq '^\(cpu \(d0 0\) .*\(pc 528\)' || fail "and the 68000 steps on after an SH-2's stop" "$(line 10)"
	out=$(timeout 10 "$hull32x" "$dir/absent.32x" < /dev/null 2>&1; echo "status $?")
	check_cd "a ROM not there is said so, status 1" 'absent.32x cannot be read'
	check_cd "and ends 1" '^status 1$'
else
	echo "genesis_test: no hull-32x given: the 32X not tried"
fi

# The marks (respec's ask, hull/105): a cartridge of their own, at $200:
#   $200 move.w #$8114,$C00004       mode 5, DMA allowed, display off
#   $208 move.w #$8F02,$C00004       auto-increment 2
#   $210 move.w $1000.l,d1           ROM $1000 read by $210
#   $216 move.w $1010(pc),d2         ROM $1010 read PC-relative by $216
#   $21A move.w #$9304,$C00004       a DMA of 4 words ...
#   $222 move.w #$9400,$C00004
#   $22A move.w #$9500,$C00004       ... from $2000 ...
#   $232 move.w #$9610,$C00004
#   $23A move.w #$9700,$C00004       ... on the 68000's bus
#   $242 move.l #$40000080,$C00004   to VRAM 0: started by $242
#   $24C addq.w #1,$FF0002           a counter, for ever
#   $252 bra.s $24C
# So the instructions are bytes $200 to $253, one run; $1000 read by
# 528, $1010 by 534, $2000 to $2007 by the DMA 578 started; no other byte
# is touched. (marks) before (marks on) is refused; (marks off) keeps
# what was marked and marks no more.
timeout 30 python3 -I - "$dir/marks.md" "$dir/test.md" <<'PY'
import sys
rom = bytearray(open(sys.argv[2], "rb").read())
rom[0x200:0x300] = bytes(0x100)
code = bytes.fromhex(
	"33FC811400C00004" "33FC8F0200C00004" "323900001000" "343A0DF8"
	"33FC930400C00004" "33FC940000C00004" "33FC950000C00004" "33FC961000C00004"
	"33FC970000C00004" "23FC4000008000C00004" "527900FF0002" "60F8")
assert len(code) == 0x54
rom[0x200:0x200 + len(code)] = code
rom[0x1000:0x1002] = bytes.fromhex("1234")
rom[0x1010:0x1012] = bytes.fromhex("5678")
rom[0x2000:0x2008] = bytes.fromhex("0102030405060708")
open(sys.argv[1], "wb").write(rom)
PY
out=$(printf '%s\n' '(marks)' '(marks on)' '(frames 2)' '(marks)' '(marks off)' '(frames 2)' '(marks)' \
	'(memory vram 0 8)' '(marks sideways)' | timeout 30 "$genesis" "$dir/marks.md" 2>/dev/null)
line() { printf '%s\n' "$out" | sed -n "$1p"; }
marked='(marks (size 32768) (executed (512 84)) (read (4096 2 528) (4112 2 534)) (dma (8192 8 578)))'
cases=$((cases + 1))
line 2 | grep -q 'no marks: (marks on) first' || fail "(marks) before (marks on) is refused" "$out"
cases=$((cases + 1))
[ "$(line 5)" = "$marked" ] ||
	fail "the instructions, a read, a PC-relative read and a DMA, each by its PC" "$(line 5)"
cases=$((cases + 1))
[ "$(line 8)" = "$marked" ] || fail "(marks off) keeps what was marked and adds nothing" "$(line 8)"
cases=$((cases + 1))
[ "$(line 9)" = '(memory "0102030405060708")' ] || fail "the DMA the marks saw did land in VRAM" "$(line 9)"
cases=$((cases + 1))
line 10 | grep -q '(marks on), (marks off) or (marks)' || fail "a word marks does not take" "$out"

# --sound SOCKET without --window: a stepped machine's sound, a block a
# frame, numbered from 1 whether (frames) or (until) ran it, a frame a
# stop fell inside once, as it ends. 44,100 a second over 59.92 frames is
# 735 or 736 a block. The listener reads between requests, as a block it
# is not ready for is not kept.
out=$(timeout 30 python3 -I - "$genesis" "$dir/test.md" "$dir/sound" <<'PY'
import socket, struct, subprocess, sys
p = subprocess.Popen([sys.argv[1], "--sound", sys.argv[3], sys.argv[2]], stdin=subprocess.PIPE,
                     stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
def ask(line):
	p.stdin.write(line + "\n")
	p.stdin.flush()
	return p.stdout.readline().strip()
p.stdout.readline()
s = socket.socket(socket.AF_UNIX)
s.connect(sys.argv[3])
s.settimeout(10)
f = s.makefile("rb")
blocks = []
def block():
	number, count = struct.unpack("<QI", f.read(12))
	f.read(4 * count)
	blocks.append((number, count))
ask("(frames 1)")
print(f.readline().decode().strip())
block()
ask("(frames 1)")
block()
print(ask("(until 578)"))
ask("(frames 1)")
block()
print(" ".join(str(n) for n, _ in blocks), all(700 < c < 800 for _, c in blocks))
p.stdin.close()
print("status", p.wait(10))
PY
)
cases=$((cases + 1))
line 1 | grep -qx 'hull-genesis sound 2 44100 2 s16le' && line 2 | grep -Eq '^\(reached [0-9]+\)$' &&
	line 3 | grep -qx '1 2 3 True' && line 4 | grep -qx 'status 0' ||
	fail "a stepped machine's sound is served, a block a frame" "$out"
cases=$((cases + 1))
[ ! -e "$dir/sound" ] || fail "and its socket goes with it" "$(ls -l "$dir/sound")"

echo "genesis_test: $cases cases, $failures failed"
[ "$failures" -eq 0 ] && rm -rf "${dir:?}"
[ "$failures" -eq 0 ]
