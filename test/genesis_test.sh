#!/bin/sh
# genesis_test.sh -- hull-genesis (project.md #genesis): its requests over
# Genesis Plus GX, held to a cartridge of the test's own, assembled here
# by hand so that every answer is known: its instructions, their 68000
# clocks, what they write and where. Argument: hull-genesis. Writes only
# under $BUILD_DIR/test/genesis, removed at its start and at a pass;
# each run of the program is under `timeout`.

set -u

genesis=$1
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
printf '%s\n' "$out" | grep -q '(error "the ROM could not be loaded")' &&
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

echo "genesis_test: $cases cases, $failures failed"
[ "$failures" -eq 0 ] && rm -rf "${dir:?}"
[ "$failures" -eq 0 ]
