#!/bin/sh
# snes_test.sh -- hull-snes (snes/main.c) as respec drives it: requests on
# stdin, one s-expression reply per line, over the cartridge snes_rom
# writes (test/snes_rom.c says what its program does, and where). Arguments:
# the hull-snes program and snes_rom. It writes only under
# $BUILD_DIR/test/snes, removed at its start and end; every hull-snes run
# is bounded by timeout and ends at end of input, and any window it opens
# is SDL's dummy, its sound SDL's dummy too.

set -u

hull_snes=$1
snes_rom=$2
dir=${BUILD_DIR:?}/test/snes
case $dir in
*/test/snes) ;;
*) echo "snes_test: $dir is not a test/snes directory" >&2; exit 2 ;;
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
rom=$dir/program.sfc
"$snes_rom" "$rom" || { echo "snes_test: cannot write the ROM" >&2; exit 1; }

# run: hull-snes on the ROM, requests from stdin, its replies to them
# alone, the ready line left out.
run() {
	timeout 60 "$hull_snes" "$@" "$rom" 2>/dev/null | tail -n +2
}

abs_snes=$(realpath "$hull_snes")
abs_rom=$(realpath "$rom")
out=$(cd / && printf '' | timeout 60 "$abs_snes" "$abs_rom" 2>/dev/null)
check "it starts from another directory (the core found by its RUNPATH)" "$out" '^\(ready '
check "the ready line names the program, the core and the cartridge" "$out" \
	'^\(ready \(version "hull-snes [^"]* \(Mesen2 [0-9a-f]+\)"\) \(cartridge \(name "HULL SNES TEST"\) \(map-mode 32\) \(rom-type 2\) \(rom-size 32768\) \(sram-size 2048\) \(pal 0\)\) \(ram-fill 0\)\)$'
check "end of input ends it, nothing more said" "$(printf '%s\n' "$out" | wc -l)" '^1$'
out=$(printf '' | timeout 60 "$hull_snes" --ram ff "$rom" 2>/dev/null)
check "--ram ff is said" "$out" '\(ram-fill 255\)\)$'
out=$(printf 'not' > "$dir/bad.sfc"; timeout 60 "$hull_snes" "$dir/bad.sfc" 2>/dev/null; echo "status $?")
check "an image too short is refused, with status 1" "$out" '^\(error "too short.*"\)$'
check "and its status" "$out" '^status 1$'
check "--version" "$(timeout 20 "$hull_snes" --version)" '^hull-snes [0-9.-]+ \(Mesen2 '

# The CPU: the reset vector's $8000 first, emulation mode, then native.
out=$(printf '(step)\n(step 2)\n(cpu)\n(quit)\n(cpu)\n' | run)
check "a step answers as (cpu): SEI done, at \$8001 in emulation mode" "$out" \
	'^\(cpu \(a [0-9]+\) \(x [0-9]+\) \(y [0-9]+\) \(s [0-9]+\) \(d 0\) \(pc 32769\) \(db 0\) \(pb 0\) \(p [0-9]+\) \(e 1\) \(stopped 0\) \(cycles [0-9]+\) \(clock [0-9]+\) \(frame 0\)\)$'
check "CLC, XCE: native" "$out" '\(pc 32771\) .*\(e 0\)'
check "(quit) ends it before the next request" "$(printf '%s\n' "$out" | wc -l)" '^3$'

# Frames: the NMI handler counts them into $0010.
out=$(printf '(frames 5)\n(memory wram 16 2)\n(frame)\n(memory 16 2)\n(memory wram 8257552 2)\n(cpu)\n' | run)
check "frames answer with the master clock" "$(printf '%s\n' "$out" | sed -n 1p)" '^\(ok [0-9]{6,}\)$'
first=$(printf '%s\n' "$out" | sed -n 2p)
check "the program counts frames" "$first" '^\(memory "0[45]00"\)$'
second=$(printf '%s\n' "$out" | sed -n 3p)
check "a frame more is a count more" "$(printf '%s\n' "$out" | sed -n 4p)" \
	"^\(memory \"0$(( $(printf '%s' "$first" | cut -c11) + 1 ))00\"\)\$"
check "wram by its address, \$7E0010, is the same" "$(printf '%s\n' "$out" | sed -n 5p)" \
	"^$(printf '%s\n' "$out" | sed -n 4p | sed 's/[()]/\\&/g')\$"
check "(frame) answers as (frames)" "$second" '^\(ok [0-9]+\)$'
check "and the PPU has finished six" "$out" '\(frame 6\)\)$'

# The pad, as the program reads it from $4218 at its NMI.
out=$(printf '(input 0 b start)\n(frames 3)\n(memory 18 2)\n(input 0 32896)\n(frames 3)\n(memory 18 2)\n(pad 1)\n(frames 3)\n(memory 18 2)\n(input 2 a)\n(input 0 turbo)\n' | run)
check "buttons by name: B and Start, held" "$(printf '%s\n' "$out" | sed -n 1p)" '^\(ok 36864\)$'
check "the 65816 reads them at \$4218" "$(printf '%s\n' "$out" | sed -n 3p)" '^\(memory "0090"\)$'
check "by number: B and A" "$(printf '%s\n' "$out" | sed -n 6p)" '^\(memory "8080"\)$'
check "(pad 1) lets go" "$(printf '%s\n' "$out" | sed -n 9p)" '^\(memory "0000"\)$'
check "a third port is refused" "$(printf '%s\n' "$out" | sed -n 10p)" '^\(error "\(input 0.1 BUTTON'
check "a button it lacks is refused" "$(printf '%s\n' "$out" | sed -n 11p)" '^\(error '

# Poke: the program copies $0020 to $0022 each time round its loop.
out=$(printf '(poke wram 32 "5a")\n(frames 2)\n(memory 34 1)\n(poke 32 "a5")\n(frame)\n(memory wram 34 1)\n(poke bus 0 "00")\n(memory wram 131071 2)\n(poke vram 65535 "0102")\n(poke cgram 0 "e003")\n(memory cgram 0 2)\n(memory bus 32768 4)\n(memory rom 0 4)\n' | run)
check "a poke is (ok N)" "$(printf '%s\n' "$out" | sed -n 1p)" '^\(ok 1\)$'
check "and the program reads it" "$(printf '%s\n' "$out" | sed -n 3p)" '^\(memory "5a"\)$'
check "wram is the default space" "$(printf '%s\n' "$out" | sed -n 6p)" '^\(memory "a5"\)$'
check "the bus is not poked" "$(printf '%s\n' "$out" | sed -n 7p)" '^\(error "the bus is read'
check "past wram's end is refused" "$(printf '%s\n' "$out" | sed -n 8p)" '^\(error "past the end'
check "past vram's end too" "$(printf '%s\n' "$out" | sed -n 9p)" '^\(error "past the end'
check "cgram is poked and read" "$(printf '%s\n' "$out" | sed -n 11p)" '^\(memory "e003"\)$'
check "the bus reads the ROM at \$8000" "$(printf '%s\n' "$out" | sed -n 12p)" '^\(memory "7818fbc2"\)$'
check "rom by its offset" "$(printf '%s\n' "$out" | sed -n 13p)" '^\(memory "7818fbc2"\)$'

# The DMA the NMI starts copies the table's first 16 bytes to VRAM.
out=$(printf '(frames 2)\n(memory vram 0 16)\n' | run)
check "the table by DMA, in VRAM" "$(printf '%s\n' "$out" | sed -n 2p)" '^\(memory "0104070a0d101316191c1f2225282b2e"\)$'

# The log: the 65816's writes and the DMA's, each with its PC.
out=$(printf '(frames 2)\n(poke 32 "5a")\n(log on)\n(frame)\n(drain)\n(drain)\n(log on reads)\n(frame)\n(log off)\n(drain)\n(log in)\n' | run)
drain=$(printf '%s\n' "$out" | sed -n 5p)
check "a drain says nothing was dropped" "$drain" '^\(writes \(dropped 0\) '
check "STA \$0022 at \$8036 wrote \$5A to \$000022" "$drain" ' \(w 32822 34 90 [0-9]+\)'
check "INC \$0010 at \$8062 wrote the count" "$drain" ' \(w 32866 16 [0-9]+ [0-9]+\)'
check "the DMA's writes to \$2118, under STA \$420B at \$8090" "$drain" ' \(dma 32912 8472 1 [0-9]+\) \(dma 32912 8473 4 [0-9]+\)'
check "no read without reads" "$(printf '%s\n' "$drain" | grep -c '(r \|(dma-r ')" '^0$'
check "a drain empties the log" "$(printf '%s\n' "$out" | sed -n 6p)" '^\(writes \(dropped 0\)\)$'
reads=$(printf '%s\n' "$out" | sed -n 10p)
check "with reads: LDA \$008110 at \$807B read 49" "$reads" ' \(r 32891 33040 49 [0-9]+\)'
check "and the DMA's reads of the table" "$reads" ' \(dma-r 32912 33024 1 [0-9]+\)'
check "(log in) is refused" "$(printf '%s\n' "$out" | sed -n 11p)" '^\(error '
clocks=$(printf '%s\n' "$drain" | grep -Eo '\(w [0-9]+ [0-9]+ [0-9]+ [0-9]+\)' | awk '{ sub(/\)/, "", $5); print $5 }')
check "the clocks rise" "$(printf '%s\n' "$clocks" | sort -n -c 2>&1; echo sorted)" '^sorted$'

# The marks: which of the ROM's bytes ran, which were read, and by what.
out=$(printf '(marks)\n(frames 2)\n(marks on)\n(frames 2)\n(marks)\n(marks off)\n(marks)\n' | run)
check "no marks before (marks on)" "$(printf '%s\n' "$out" | sed -n 1p)" '^\(error "no marks'
marks=$(printf '%s\n' "$out" | sed -n 5p)
check "marks are the ROM's size" "$marks" '^\(marks \(size 32768\) '
check "the loop and the NMI handler ran, nothing else" "$marks" '\(executed \(50 9\) \(96 52\)\) '
check "the table's byte \$8110 read by \$807B" "$marks" '\(read [^d]*\(272 1 32891\)'
check "16 bytes of the table by the DMA \$8090 started" "$marks" '\(dma \(256 16 32912\)\)\)$'
check "the NMI vector read" "$marks" '\(read [^d]*\(32746 2 [0-9]+\)'
check "(marks off) forgets them" "$(printf '%s\n' "$out" | sed -n 7p)" '^\(error "no marks'

# until: stopped before an instruction, inside the frame.
out=$(printf '(frames 2)\n(until 32822)\n(cpu)\n(until (32864 32822) 5)\n(until 4660 2)\n(cpu set (a 4660) (x 22) (db 126))\n(cpu set (q 1))\n(until (32864) 0)\n' | run)
check "(until PC) is (reached CLOCK)" "$(printf '%s\n' "$out" | sed -n 2p)" '^\(reached [0-9]+\)$'
check "stopped at it" "$(printf '%s\n' "$out" | sed -n 3p)" '\(pc 32822\) \(db 0\) \(pb 0\) .*\(e 0\) \(stopped 0\)'
check "the list form names which: the NMI's, after WAI" "$(printf '%s\n' "$out" | sed -n 4p)" '^\(reached 32864 [0-9]+\)$'
check "none reached in MAX frames is (limit MAX)" "$(printf '%s\n' "$out" | sed -n 5p)" '^\(limit 2\)$'
check "cpu set answers as (cpu)" "$(printf '%s\n' "$out" | sed -n 6p)" '^\(cpu \(a 4660\) \(x 22\) .*\(db 126\)'
check "a register it lacks is refused" "$(printf '%s\n' "$out" | sed -n 7p)" '^\(error '
check "MAX 0 is refused" "$(printf '%s\n' "$out" | sed -n 8p)" '^\(error '

# save and load: a state taken mid-frame runs on the same.
printf '(frames 7)\n(until 32822)\n(save)\n(frames 3)\n(memory 0 64)\n(cpu)\n' | run > "$dir/saved"
check "a state is (state HEX)" "$(sed -n 3p "$dir/saved" | cut -c1-20)" '^\(state "[0-9a-f]+'
{
	printf '(frames 40)\n(load '
	sed -n 3p "$dir/saved" | sed 's/^(state //; s/)$//' | tr -d '\n'
	printf ')\n(frames 3)\n(memory 0 64)\n(cpu)\n(load "00")\n'
} > "$dir/load.in"
run < "$dir/load.in" > "$dir/loaded"
check "(load) is (ok)" "$(sed -n 2p "$dir/loaded")" '^\(ok\)$'
check "and runs on as the saved one did: memory" "$(sed -n 4p "$dir/loaded")" "^$(sed -n 5p "$dir/saved" | sed 's/[()]/\\&/g')\$"
check "and the cpu" "$(sed -n 5p "$dir/loaded")" "^$(sed -n 6p "$dir/saved" | sed 's/[()]/\\&/g')\$"
check "a blob not a state is refused" "$(sed -n 6p "$dir/loaded")" '^\(error "not a state'

# Determinism: two runs from power-on are the same.
printf '(frames 30)\n(cpu)\n(memory 0 131072)\n(memory aram 0 65536)\n' | run > "$dir/one"
printf '(frames 30)\n(cpu)\n(memory 0 131072)\n(memory aram 0 65536)\n' | run > "$dir/two"
check "two runs from power-on are the same" "$(cmp "$dir/one" "$dir/two" && echo same)" '^same$'

# The picture: the backdrop, colour 0, red.
out=$(printf '(picture)\n(frames 2)\n(picture)\n(screenshot "%s")\n(screenshot "/nonexistent/x.ppm")\n' "$dir/shot.ppm" | run)
check "no picture before a frame" "$(printf '%s\n' "$out" | sed -n 1p)" '^\(picture \(width 0\) \(height 0\) ""\)$'
picture=$(printf '%s\n' "$out" | sed -n 3p)
check "a frame's picture is 256 x 224" "$picture" '^\(picture \(width 256\) \(height 224\) "'
check "of red, every pixel" "$(printf '%s\n' "$picture" | sed 's/^.*"\(.*\)".*$/\1/' | sed 's/ff0000//g')" '^$'
check "its length, 3 bytes a pixel" "$(printf '%s\n' "$picture" | sed 's/^.*"\(.*\)".*$/\1/' | tr -d '\n' | wc -c)" '^344064$'
check "a screenshot is (ok)" "$(printf '%s\n' "$out" | sed -n 4p)" '^\(ok\)$'
check "and a PPM of it" "$(head -c 15 "$dir/shot.ppm" | tr '\n' ' ')" '^P6 256 224 255 $'
check "of its size" "$(wc -c < "$dir/shot.ppm")" '^172047$'
check "an unwritable path is said" "$(printf '%s\n' "$out" | sed -n 5p)" '^\(error "/nonexistent/x.ppm cannot be written'
check "an unknown request is said" "$(printf '(fly)\n(\n' | run)" '^\(error "unknown request"\)$'

# The window: played under SDL's dummy video and sound, the last frame
# a PPM of 512 x 448, the red doubled.
out=$(SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy timeout 60 "$hull_snes" --window --frames 30 \
	--screenshot "$dir/window.ppm" "$rom" 2>&1; echo "status $?")
check "--window plays its frames and ends" "$out" '^status 0$'
check "its screenshot is 512 x 448" "$(head -c 15 "$dir/window.ppm" | tr '\n' ' ')" '^P6 512 448 255 $'
check "and red" "$(tail -c 6 "$dir/window.ppm" | od -An -tx1 | tr -d ' \n')" '^ff0000ff0000$'
check "a cartridge with save RAM and no .srm starts as it powered on" "$out" 'no .*program\.srm'

# Installed (make install-nes, install-snes): hull-snes beside a copy of
# the core, as in HULL_LIBEXEC, loads that copy by $ORIGIN.
core=$(ldd "$abs_snes" | awk '$1 == "MesenCore.so" { print $3 }')
mkdir -p "$dir/libexec"
cp "$abs_snes" "$core" "$dir/libexec/"
check "an installed hull-snes loads the core beside it" \
	"$(ldd "$dir/libexec/hull-snes" | awk '$1 == "MesenCore.so" { print $3 }')" \
	"^$(realpath "$dir/libexec")/MesenCore.so\$"

rm -rf "${dir:?}"
printf 'snes_test: %d cases, %d failed\n' "$cases" "$failures"
[ "$failures" -eq 0 ]
