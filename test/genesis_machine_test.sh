#!/bin/sh
# genesis_machine_test.sh -- `(backend genesis)`, the console class's
# Mega Drive (engine/console.c, project.md #genesis): a machine whose
# directory holds a ROM, played by hull-genesis as the core's child under
# SDL's dummy video, its picture, pad 1 and sound reached by `hull exec ID
# -- view` and `-- sound` as hull-gui reaches them. Arguments: hull and
# hull-genesis. It writes only under $BUILD_DIR/test/genesis-machine,
# removed at its start and at a pass; its core is its own (a runtime
# directory of its own, HULL_CORE_IDLE=1, so it ends once idle), and every
# run is bounded by timeout and by --frames.

set -u

hull=$(realpath "$1")
hull_genesis=$(realpath "$2")
dir=${BUILD_DIR:?}/test/genesis-machine
case $dir in
*/test/genesis-machine) ;;
*) echo "genesis_machine_test: $dir is not a test/genesis-machine directory" >&2; exit 2 ;;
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
mkdir -p "$dir/game" "$dir/run" "$dir/run-nopath" "$dir/bin"
chmod 700 "$dir/run" "$dir/run-nopath"
dir=$(realpath "$dir")
ln -s "$hull_genesis" "$dir/bin/hull-genesis"

# The pad cartridge, assembled by hand: display on in mode 5, the
# backdrop CRAM's colour 0, which every frame it sets blue ($0E00), or
# red ($000E) while pad 1's B is held -- read with TH high at $A10003,
# bit 4, low when pressed. Register 0's $04 first, as a cartridge's is:
# clear, as at power-on, the VDP keeps only each colour's lowest bit.
#   $200 move.w #$8004,$C00004 / #$8144 / #$8F02 / #$8700
#                               full colour, display, increment, backdrop
#   $220 move.b #$40,$A10009    port 1's TH an output
#   $228 move.b #$40,$A10003    and high
#   $230 move.l #$C0000000,$C00004
#   $23A move.w #$0E00,d0
#   $23E btst #4,$A10003
#   $246 bne.s $24C
#   $248 move.w #$000E,d0
#   $24C move.w d0,$C00000
#   $252 bra.s $230
timeout 30 python3 -I - "$dir/game/pad.md" <<'PY'
import struct, sys
rom = bytearray(0x8000)
struct.pack_into(">II", rom, 0, 0x00FFFE00, 0x200)
for v in range(2, 64):
	struct.pack_into(">I", rom, 4 * v, 0x300)
def text(at, s, n):
	rom[at:at + n] = s.ljust(n).encode()
text(0x100, "SEGA GENESIS", 16)
text(0x110, "(C)HULL 2026.DEC", 16)
text(0x120, "HULL PAD TEST", 48)
text(0x150, "HULL PAD TEST", 48)
text(0x180, "GM 00000000-00", 14)
text(0x190, "J", 16)
struct.pack_into(">IIII", rom, 0x1A0, 0, 0x7FFF, 0xFF0000, 0xFFFFFF)
text(0x1B0, "", 64)
text(0x1F0, "JUE", 16)
code = bytes.fromhex(
	"33FC800400C00004" "33FC814400C00004" "33FC8F0200C00004" "33FC870000C00004"
	"13FC004000A10009" "13FC004000A10003"
	"23FCC000000000C00004" "303C0E00" "0839000400A10003" "6604" "303C000E" "33C000C00000" "60DC")
rom[0x200:0x200 + len(code)] = code
rom[0x300:0x302] = bytes.fromhex("4E73")
open(sys.argv[1], "wb").write(rom)
PY

# run NAME COMMAND-WORDS [PATH RUNTIME]: a machine of the game's
# directory, its output and exit status. A core keeps the environment of
# the run that started it, so another PATH needs a runtime, and a core,
# of its own.
run() {
	printf '(machine (backend genesis) (source "dir:./game") (command %s))\n' "$2" > "$dir/$1.conf"
	(cd "$dir" && XDG_RUNTIME_DIR=${4:-$dir/run} HULL_CORE_IDLE=1 PATH=${3:-$dir/bin:$PATH} \
		timeout 60 "$hull" run -f "$dir/$1.conf" 2>&1; echo "status $?")
}
# The most common colour of a PPM's pixels, black left out (the view's
# bars beside a 256-wide picture).
colour() {
	timeout 20 python3 -I -c '
import collections, sys
d = open(sys.argv[1], "rb").read()
head, rest = d.split(b"\n", 1)
dims, rest = rest.split(b"\n", 1)
_, px = rest.split(b"\n", 1)
c = collections.Counter(px[i:i + 3] for i in range(0, len(px), 3) if px[i:i + 3] != b"\0\0\0")
print(c.most_common(1)[0][0].hex() if c else "none")' "$1" 2>&1
}

out=$(run plays '"pad.md" "--frames" "30" "--screenshot" "shot.ppm"')
check "a genesis machine plays its frames and ends 0" "$out" '^status 0$'
check "the plan names the console class" "$out" 'machine on genesis \(console\)'
check "its picture, written in its directory, is the view's 320 x 240" \
	"$(head -c 11 "$dir/game/shot.ppm" 2>/dev/null | tr '\n' ' ')" '^P6 320 240 ?$'
blue=$(colour "$dir/game/shot.ppm")
check "and the cartridge's blue backdrop" "$blue" '^0000ee$'

out=$(run seeded '"pad.md" "--frames" "5" "--region" "europe" "--seed" "3"')
check "hull-genesis's flags are passed on" "$out" '^status 0$'
check "and the machine's log says them" "$out" 'region europe \(PAL\), power-on RAM from the seed'

out=$(run flag '"pad.md" "--window"')
check "a flag hull-genesis does not take from a machine is refused" "$out" \
	'--window is not a flag hull-genesis takes from a machine: --region, --seed, --frames, --screenshot'
check "and the run does not start" "$out" '^status 125$'

out=$(run escape '"../pad.md"')
check "a ROM outside the directory is refused" "$out" 'the ROM, a file in the machine.s directory'

printf '(machine (backend genesis) (source "dir:./game"))\n' > "$dir/bare.conf"
out=$(cd "$dir" && XDG_RUNTIME_DIR=$dir/run HULL_CORE_IDLE=1 timeout 60 "$hull" run -f "$dir/bare.conf" 2>&1; echo "status $?")
check "a machine with no command says it needs its ROM" "$out" 'needs \(command "GAME.md"\)'

out=$(run missing '"absent.md" "--frames" "10"')
check "a ROM not there ends the run 1" "$out" '^status 1$'
check "and hull-genesis says why" "$out" 'absent.md cannot be read: No such file or directory'

printf '(machine (backend genesis) (source "dir:./game") (hostname "md") (command "pad.md"))\n' > "$dir/named.conf"
out=$(cd "$dir" && timeout 60 "$hull" plan --explain -f "$dir/named.conf" 2>&1)
check "a Mega Drive has no hostname" "$out" 'hostname: rejected: a Mega Drive has no hostname'

# A cartridge with save RAM ("RA" in its header, $200001 to $203FFF,
# odd bytes) that writes $5A to its first byte and waits: its save is
# kept beside it, GAME.srm, read by the next run and written when `hull
# stop` ends one that has no frame limit.
timeout 30 python3 -I - "$dir/game/save.md" <<'PY'
import struct, sys
rom = bytearray(0x8000)
struct.pack_into(">II", rom, 0, 0x00FFFE00, 0x200)
for v in range(2, 64):
	struct.pack_into(">I", rom, 4 * v, 0x300)
rom[0x100:0x110] = b"SEGA GENESIS    "
rom[0x120:0x150] = b"HULL SAVE TEST".ljust(48)
rom[0x150:0x180] = b"HULL SAVE TEST".ljust(48)
struct.pack_into(">IIII", rom, 0x1A0, 0, 0x7FFF, 0xFF0000, 0xFFFFFF)
rom[0x1B0:0x1B4] = b"RA\xf8\x20"
struct.pack_into(">II", rom, 0x1B4, 0x200001, 0x203FFF)
rom[0x1F0:0x200] = b"JUE".ljust(16)
code = bytes.fromhex("13FC005A00200001" "60FE")
rom[0x200:0x200 + len(code)] = code
rom[0x300:0x302] = bytes.fromhex("4E73")
open(sys.argv[1], "wb").write(rom)
PY
out=$(run saves '"save.md" "--frames" "10"')
check "a cartridge with save RAM plays" "$out" '^status 0$'
check "its save kept beside it, the byte it wrote" \
	"$(od -An -tx1 -j1 -N1 "$dir/game/save.srm" 2>/dev/null | tr -d ' ') $(stat -c %s "$dir/game/save.srm" 2>/dev/null)" '^5a 65536$'
out=$(run again '"save.md" "--frames" "2"')
check "the next run reads it" "$out" 'save RAM read from .*save.srm, 65536 bytes'
rm -f "$dir/game/save.srm"
printf '(machine (backend genesis) (source "dir:./game") (command "save.md"))\n' > "$dir/endless.conf"
(cd "$dir" && XDG_RUNTIME_DIR=$dir/run HULL_CORE_IDLE=1 PATH=$dir/bin:$PATH \
	exec timeout 60 "$hull" run -f "$dir/endless.conf" > "$dir/endless.out" 2>&1) &
endless=$!
tries=0
until (cd "$dir" && XDG_RUNTIME_DIR=$dir/run timeout 10 "$hull" ps 2>/dev/null) | grep -q 'genesis .*running' ||
      [ "$tries" -ge 50 ]; do
	tries=$((tries + 1))
	sleep 0.2
done
sleep 1
endless_id=$(cd "$dir" && XDG_RUNTIME_DIR=$dir/run timeout 10 "$hull" ps 2>/dev/null | awk '$3 == "genesis" && /running/ { print $1; exit }')
(cd "$dir" && XDG_RUNTIME_DIR=$dir/run timeout 30 "$hull" stop "$endless_id" > /dev/null 2>&1)
wait "$endless"
check "hull stop's TERM ends it saving" \
	"$(od -An -tx1 -j1 -N1 "$dir/game/save.srm" 2>/dev/null | tr -d ' ') $(tr '\n' ' ' < "$dir/endless.out")" \
	'^5a .*asked to end \(TERM\)'

# A Mega CD disc as a machine (genesis_mcd.py): the BIOS a directory in
# the machine's, named by --bios, or the user's own data home's when the
# machine names none -- a core of its own for that, a core keeping the
# environment of the run that started it.
mkdir -p "$dir/game/bios" "$dir/run-data" "$dir/data/hull/megacd-bios"
chmod 700 "$dir/run-data"
timeout 30 python3 -I "$(dirname "$0")/genesis_mcd.py" "$dir/game" || echo "genesis_machine_test: no test disc" >&2
out=$(run disc '"disc.iso" "--bios" "bios" "--frames" "20" "--screenshot" "cd.ppm"')
check "a Mega CD disc plays as a genesis machine" "$out" '^status 0$'
check "booted from the BIOS the machine names" "$out" 'a Mega CD disc of 1 tracks.*its BIOS from .*/game/bios'
check "the BIOS's green backdrop is its picture" "$(colour "$dir/game/cd.ppm")" '^00ee00$'
out=$(run outside '"disc.iso" "--bios" "/etc"')
check "a BIOS outside the machine's directory is refused" "$out" '--bios names a file in the machine.s directory'
cp "$dir/game/bios/bios_CD_U.bin" "$dir/data/hull/megacd-bios/"
printf '(machine (backend genesis) (source "dir:./game") (command "tracks.cue" "--frames" "10"))\n' > "$dir/home.conf"
out=$(cd "$dir" && XDG_RUNTIME_DIR=$dir/run-data XDG_DATA_HOME=$dir/data HULL_CORE_IDLE=1 PATH=$dir/bin:$PATH \
	timeout 60 "$hull" run -f "$dir/home.conf" 2>&1; echo "status $?")
check "naming none, the user's own data home's BIOS boots a cue sheet's disc" \
	"$(printf '%s\n' "$out" | tr '\n' ' ')" 'a Mega CD disc of 2 tracks.*its BIOS from .*/data/hull/megacd-bios.* status 0 $'

# A 32X cartridge as a genesis machine: played by hull-32x, PicoDrive's,
# beside hull-genesis on PATH; --seed, hull-genesis's alone, refused.
if [ -x "$(dirname "$hull_genesis")/hull-32x" ]; then
	ln -sf "$(dirname "$hull_genesis")/hull-32x" "$dir/bin/hull-32x"
	timeout 30 python3 -I "$(dirname "$0")/sega32x_rom.py" "$dir/game/test.32x" || echo "genesis_machine_test: no 32X cartridge" >&2
	out=$(run x32 '"test.32x" "--frames" "30" "--screenshot" "x32.ppm"')
	check "a 32X cartridge plays as a genesis machine, by hull-32x" "$out" '^status 0$'
	check "its 32X switched on" "$out" 'hull-32x: info: the 32X is switched on by the cartridge'
	check "its picture the view's 320 x 240" "$(head -c 11 "$dir/game/x32.ppm" 2>/dev/null | tr '\n' ' ')" '^P6 320 240 ?$'
	out=$(run seeded32 '"test.32x" "--seed" "3"')
	check "--seed is refused for a 32X cartridge" "$out" '--seed is not hull-32x.s: a .32x cartridge plays on it'
else
	echo "genesis_machine_test: no hull-32x beside hull-genesis: the 32X not tried"
fi

# Snapshots, hull's own subsystem, on a Mega Drive cartridge and, where
# hull-32x is, a 32X one (console_snapshots.sh).
. "$(dirname "$0")/console_snapshots.sh"
printf '(machine (backend genesis) (source "dir:./game") (command "pad.md" "--frames" "3600"))\n' > "$dir/snap-md.conf"
console_snapshots pad.md "$dir/snap-md.conf" genesis "$dir/game/pad.snapshots" "$dir/run-snap"
if [ -x "$dir/bin/hull-32x" ]; then
	printf '(machine (backend genesis) (source "dir:./game") (command "test.32x" "--frames" "3600"))\n' > "$dir/snap-32x.conf"
	console_snapshots test.32x "$dir/snap-32x.conf" genesis "$dir/game/test.snapshots" "$dir/run-snap32"
fi

# A PATH of the test's own holding only `timeout`, which runs hull: the
# hull-genesis package puts hull-genesis in /usr/bin.
mkdir -p "$dir/no-genesis"
ln -sf "$(command -v timeout)" "$dir/no-genesis/timeout"
out=$(run nopath '"pad.md" "--frames" "10"' "$dir/no-genesis" "$dir/run-nopath")
check "without hull-genesis on PATH the run says how to get it" "$out" 'make install-genesis'
check "and ends 127" "$out" '^status 127$'

# `hull exec ID -- view`: a running machine's picture and pad 1, through
# the core -- what hull-gui's Screen tab, F8 and --play read. B is the
# low half's $10: the backdrop red while it is held.
printf '(machine (backend genesis) (source "dir:./game") (command "pad.md" "--frames" "3600"))\n' > "$dir/viewed.conf"
(cd "$dir" && XDG_RUNTIME_DIR=$dir/run HULL_CORE_IDLE=1 PATH=$dir/bin:$PATH \
	exec timeout 90 "$hull" run -f "$dir/viewed.conf" > /dev/null 2>&1) &
viewed=$!
id=""
tries=0
while [ -z "$id" ] && [ "$tries" -lt 50 ]; do
	id=$(cd "$dir" && XDG_RUNTIME_DIR=$dir/run timeout 10 "$hull" ps 2>/dev/null |
	     awk '$3 == "genesis" && /running/ { print $1; exit }')
	tries=$((tries + 1))
	[ -n "$id" ] || sleep 0.1
done
cat > "$dir/view.py" <<'PY'
import subprocess, sys
p = subprocess.Popen(sys.argv[1:], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
print(p.stdout.readline().decode().strip())
# The middle pixel of a frame, inside the picture whatever its width.
def frame():
	data = p.stdout.read(8 + 320 * 240 * 3)[8:]
	at = (120 * 320 + 160) * 3
	return data[at:at + 3].hex() if len(data) == 320 * 240 * 3 else 'short'
def until(want, tries=120):
	seen = frame()
	while seen != want and seen != 'short' and tries > 0:
		seen = frame()
		tries -= 1
	return seen
print(until('0000ee'))
p.stdin.write(b'\x10'); p.stdin.flush()
print(until('ee0000'))
p.stdin.write(b'\x00'); p.stdin.flush()
print(until('0000ee'))
p.kill()
PY
out=$(cd "$dir" && XDG_RUNTIME_DIR=$dir/run timeout 40 python3 -I "$dir/view.py" "$hull" exec "$id" -- view 2>&1)
check "hull exec ID -- view gives the machine's picture" "$(printf '%s\n' "$out" | head -n 2 | tr '\n' ' ')" \
	'^hull-genesis view 2 320 240 rgb 0000ee $'
check "and what it is sent is pad 1: B held, then let go" "$(printf '%s\n' "$out" | sed -n '3,4p' | tr '\n' ' ')" \
	'^ee0000 0000ee $'
out=$(cd "$dir" && XDG_RUNTIME_DIR=$dir/run timeout 10 "$hull" exec "$id" -- sound 2>/dev/null | head -c 65536 |
	{ IFS= read -r line; printf '%s\n' "$line"; wc -c; })
check "hull exec ID -- sound gives the machine's sound" "$(printf '%s\n' "$out" | tr '\n' ' ')" \
	'^hull-genesis sound 2 44100 2 s16le +[0-9]+ $'
out=$(cd "$dir" && XDG_RUNTIME_DIR=$dir/run timeout 30 "$hull" exec "$id" -- ls 2>&1; echo "status $?")
check "any other command is refused, saying what there is" "$out" \
	'nothing of hull.s runs in a Mega Drive to run a command: `view` is its picture and pad 1'
# hull-gui plays it as well, where it is built beside hull: its Screen tab
# on an Xvfb of the test's own, never the user's display, drawing the
# blue backdrop.
gui=$(dirname "$hull")/hull-gui
winx=""
for n in $(seq 140 199); do
	[ -e "/tmp/.X$n-lock" ] || [ -e "/tmp/.X11-unix/X$n" ] || { winx=$n; break; }
done
if [ -x "$gui" ] && command -v Xvfb > /dev/null && [ -n "$winx" ] && python3 -c 'import PIL' 2> /dev/null; then
	mkdir -p "$dir/gui-home" "$dir/gui-config"
	# Its sound to nowhere: ALSA's default device is the user's speakers.
	printf 'pcm.!default { type null }\n' > "$dir/gui-home/.asoundrc"
	timeout 60 Xvfb ":$winx" -ac -nolisten tcp -screen 0 1280x1024x24 > /dev/null 2>&1 &
	xvfb=$!
	sleep 2
	(cd "$dir" && HOME=$dir/gui-home XDG_CONFIG_HOME=$dir/gui-config XDG_RUNTIME_DIR=$dir/run \
		DISPLAY=":$winx" QT_QPA_PLATFORM=xcb timeout 60 "$gui" --hull "$hull" \
		--picture "$dir/tab.png" --select "$id" --tab Screen > /dev/null 2>&1)
	kill "$xvfb" 2> /dev/null
	wait "$xvfb" 2> /dev/null
	out=$(python3 -c '
import sys
from PIL import Image
im = Image.open(sys.argv[1]).convert("RGB")
print(sum(1 for (r, g, b) in im.getdata() if r < 12 and g < 12 and abs(b - 0xee) < 12))' "$dir/tab.png" 2>&1)
	# The picture's 256 x 224 at least, the view's 320 x 240 holding it.
	check "hull-gui's Screen tab draws the game, 256 by 224 at least" "$out" '^(5[7-9][0-9]{3}|[6-9][0-9]{4}|[0-9]{6,})$'
else
	echo "genesis_machine_test: no hull-gui beside hull, Xvfb, free display or PIL: the Screen tab not drawn"
fi

# And on a terminal, hull-tui's F8: the game's sound goes to a terminal
# that plays sound (BeerSSH's media APC), through qtty's audio. The test's
# pseudo-terminal has answered qtty's queries as such a terminal before
# it starts, as qtty's own suite does; what qtty writes back must open a
# stream at the game's 44.1 kHz and send it PCM.
if [ -x "$gui" ]; then
	mkdir -p "$dir/gui-home" "$dir/gui-config"
	cat > "$dir/tui.py" <<'PY'
import fcntl, os, pty, select, struct, sys, termios, time
pid, fd = pty.fork()
if pid == 0:
	os.environ['TERM'] = 'xterm-256color'
	os.execv(sys.argv[1], sys.argv[1:])
fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack('HHHH', 40, 120, 0, 0))
os.write(fd, b'\x1b[?2026;1$y\x1b_media;a=q;v=1,pcm=s16le,rates=8000-96000,ch=1:2\x1b\\\x1b[?62;22c')
out = b''
def pump(seconds):
	global out
	end = time.time() + seconds
	while time.time() < end:
		ready, _, _ = select.select([fd], [], [], 0.1)
		if ready:
			try:
				data = os.read(fd, 65536)
			except OSError:
				return
			if not data:
				return
			out += data
pump(8)
if not os.environ.get('NO_F8'):     # the door opens on the game itself
	os.write(fd, b'\x1b[19~')
pump(6)
# B held and let go, x typed as a terminal repeats it, three times: the
# picture changes while the sound runs, and a picture is sent only when
# it changes, so these are the pictures held to their sound.
for _ in range(3):
	for i in range(20):
		os.write(fd, b'x')
		pump(0.05)
	pump(1)
opened = b'\x1b_media;a=open,s=1,rate=44100,ch=2,fmt=s16le\x1b\\' in out
print('opened', 'yes' if opened else 'no')
print('pcm', out.count(b'\x1b_media;a=pcm,s=1;'))
print('at', out.count(b'\x1b_media;a=at,s=1,t='))
import re
print('drawn', 'yes' if len(re.findall(rb'\x1b\[[34]8;[0-9;]+m', out)) > 100 else 'no')
os.kill(pid, 15)
PY
	out=$(cd "$dir" && HOME=$dir/gui-home XDG_CONFIG_HOME=$dir/gui-config XDG_RUNTIME_DIR=$dir/run \
		timeout 60 python3 -I "$dir/tui.py" "$gui" --hull "$hull" --tui 2>&1)
	check "hull-tui's F8 opens a sound stream on a terminal that plays it" "$out" '^opened yes$'
	check "and sends it the game's sound" "$out" '^pcm [1-9][0-9]*$'
	# Never held for the sound: a game's controls answer in its picture
	# (the holder, 2026-12-16).
	check "no picture held back for its sound" "$out" '^at 0$'
fi

# (ssh true): `ssh NAME.hull` plays the game on the ssh terminal, as the
# NES's door does (nes_machine_test.sh) -- the picture, and on a terminal
# that answers the media query, as BeerSSH does, its sound, the picture
# never held for it. The answers are written ahead, as tui.py's are.
if [ -x /usr/sbin/sshd ] && command -v ssh > /dev/null && command -v ssh-keygen > /dev/null &&
   [ -x "$gui" ]; then
	mkdir -p "$dir/door-home/.ssh" "$dir/door-data"
	chmod 700 "$dir/door-home" "$dir/door-home/.ssh"
	ssh-keygen -q -t ed25519 -N '' -f "$dir/door-home/.ssh/id_ed25519"
	printf '(machine (backend genesis) (source "dir:./game") (ssh true) (command "pad.md" "--frames" "3600"))\n' \
		> "$dir/door.conf"
	# The core keeps a host key in memory only, so a tmpfs of the user's.
	door_run=$(mktemp -d /dev/shm/hull-genesis.XXXXXX)
	(cd "$dir" && HOME=$dir/door-home XDG_DATA_HOME=$dir/door-data XDG_RUNTIME_DIR=$door_run HULL_CORE_IDLE=1 \
		PATH=$dir/bin:$PATH exec timeout 120 "$hull" run -f "$dir/door.conf" > "$dir/door.out" 2>&1) &
	doored=$!
	pub=""
	tries=0
	while [ -z "$pub" ] && [ "$tries" -lt 50 ]; do
		pub=$(find "$dir/door-data/hull/machines" -name host_key.pub 2>/dev/null | head -n 1)
		tries=$((tries + 1))
		[ -n "$pub" ] || sleep 0.2
	done
	door_id=$(basename "$(dirname "$pub")")
	printf '%s.hull %s\n' "$door_id" "$(cut -d' ' -f1,2 "$pub")" > "$dir/known"
	cat > "$dir/door" <<WRAP
#!/bin/sh
exec "$(command -v ssh)" -F /dev/null -i "$dir/door-home/.ssh/id_ed25519" -o IdentitiesOnly=yes \
	-o BatchMode=yes -o StrictHostKeyChecking=yes -o UserKnownHostsFile="$dir/known" \
	-o ProxyCommand="env XDG_RUNTIME_DIR=$door_run $hull proxy-ssh %h" "\$@"
WRAP
	chmod +x "$dir/door"
	out=$(NO_F8=1 timeout 40 python3 -I "$dir/tui.py" "$dir/door" -tt "$(id -un)@$door_id.hull" 2>&1)
	check "ssh to a Mega Drive machine plays its sound on the terminal" "$out" '^opened yes$'
	check "sending it the game's sound" "$out" '^pcm [1-9][0-9]*$'
	check "and no picture held back for it" "$out" '^at 0$'
	check "the game drawn there" "$out" '^drawn yes$'
	out=$(XDG_RUNTIME_DIR=$door_run timeout 10 "$hull" ps 2>&1)
	check "leaving it leaves the game running" "$out" "^$door_id .* genesis .*running"
	XDG_RUNTIME_DIR=$door_run timeout 30 "$hull" stop "$door_id" > /dev/null 2>&1
	wait "$doored"
	tries=0
	while [ -S "$door_run/hull/core.sock" ] && [ "$tries" -lt 50 ]; do tries=$((tries + 1)); sleep 0.2; done
	case $door_run in
	/dev/shm/hull-genesis.*) rm -rf "$door_run" ;;
	esac
else
	echo "genesis_machine_test: no sshd, ssh or hull-gui beside hull: the door not tried"
fi

(cd "$dir" && XDG_RUNTIME_DIR=$dir/run timeout 30 "$hull" stop "$id" > /dev/null 2>&1)
wait "$viewed"

out=$(cd "$dir" && XDG_RUNTIME_DIR=$dir/run timeout 30 "$hull" ps 2>&1)
check "no genesis machine is left running" "$(printf '%s\n' "$out" | grep -c ' genesis .*running') $out" '^0 '

printf 'genesis_machine_test: %d cases, %d failed\n' "$cases" "$failures"
[ "$failures" -eq 0 ] && rm -rf "${dir:?}"
[ "$failures" -eq 0 ]
