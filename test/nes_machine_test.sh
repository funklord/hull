#!/bin/sh
# nes_machine_test.sh -- `(backend nes)`, the console class's engine
# (engine/console.c): a machine whose directory holds a ROM, played by
# hull-nes as the core's child under SDL's dummy video. Arguments: hull,
# hull-nes and nes_test (which writes the test program's ROM). It writes
# only under $BUILD_DIR/test/nes-machine, removed at its start and end;
# its core is its own (a runtime directory of its own, HULL_CORE_IDLE=1,
# so it ends once idle), and every run is bounded by timeout and by
# --frames.

set -u

hull=$(realpath "$1")
hull_nes=$(realpath "$2")
nes_test=$3
dir=${BUILD_DIR:?}/test/nes-machine
case $dir in
*/test/nes-machine) ;;
*) echo "nes_machine_test: $dir is not a test/nes-machine directory" >&2; exit 2 ;;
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
"$nes_test" --write-rom "$dir/game/prog.nes" || { echo "nes_machine_test: no ROM" >&2; exit 1; }
ln -s "$hull_nes" "$dir/bin/hull-nes"

# run NAME COMMAND-WORDS [PATH RUNTIME]: a machine of the game's
# directory, its output and exit status. A core keeps the environment of
# the run that started it, so another PATH needs a runtime, and a core,
# of its own.
run() {
	printf '(machine (backend nes) (source "dir:./game") (command %s))\n' "$2" > "$dir/$1.conf"
	(cd "$dir" && XDG_RUNTIME_DIR=${4:-$dir/run} HULL_CORE_IDLE=1 PATH=${3:-$dir/bin:$PATH} \
		timeout 60 "$hull" run -f "$dir/$1.conf" 2>&1; echo "status $?")
}

out=$(run plays '"prog.nes" "--frames" "60" "--screenshot" "shot.ppm"')
check "a nes machine plays its frames and ends 0" "$out" '^status 0$'
check "the plan names the console class" "$out" 'machine on nes \(console\)'
colours=$(tail -c 184320 "$dir/game/shot.ppm" 2>/dev/null | od -An -v -tx1 -w3 | sort -u | tr -d ' ')
check "its picture, written in its directory, is the program's backdrop" "$colours" '^64b0ff$'

"$nes_test" --write-battery-rom "$dir/game/bat.nes" || { echo "nes_machine_test: no battery ROM" >&2; exit 1; }
out=$(run battery '"bat.nes" "--frames" "10"')
check "a battery game's save is kept in the machine's directory" \
	"$out $(stat -c %s "$dir/game/bat.sav" 2>/dev/null)" '^status 0 8192$'

out=$(run pins '"prog.nes" "--frames" "10" "--ram" "ff" "--undocumented" "--bus-conflicts" "off"')
check "hull-nes's pin flags are passed on" "$out" '^status 0$'

out=$(run flag '"prog.nes" "--window"')
check "a flag hull-nes does not take from a machine is refused" "$out" \
	'--window is not a flag hull-nes takes from a machine'
check "and the run does not start" "$out" '^status 125$'

out=$(run escape '"../prog.nes"')
check "a ROM outside the directory is refused" "$out" 'the ROM, a file in the machine.s directory'

out=$(run shot '"prog.nes" "--screenshot" "/tmp/x.ppm"')
check "a screenshot outside the directory is refused" "$out" '--screenshot names a file in the machine.s directory'

out=$(run value '"prog.nes" "--frames"')
check "a flag without its value is refused" "$out" '--frames needs a value'

printf '(machine (backend nes) (source "dir:./game"))\n' > "$dir/bare.conf"
out=$(cd "$dir" && XDG_RUNTIME_DIR=$dir/run HULL_CORE_IDLE=1 timeout 60 "$hull" run -f "$dir/bare.conf" 2>&1; echo "status $?")
check "a machine with no command says it needs its ROM" "$out" 'needs \(command "GAME.nes"\)'

out=$(run missing '"absent.nes" "--frames" "10"')
check "a ROM not there ends the run non-zero" "$out" '^status [1-9]'
check "and hull-nes says why" "$out" 'cannot read'

# A PATH of the test's own holding only `timeout`, which runs hull: the
# hull-nes package puts hull-nes in /usr/bin.
mkdir -p "$dir/no-nes"
ln -sf "$(command -v timeout)" "$dir/no-nes/timeout"
out=$(run nopath '"prog.nes" "--frames" "10"' "$dir/no-nes" "$dir/run-nopath")
check "without hull-nes on PATH the run says how to get it" "$out" 'make hull-nes'
check "and ends 127" "$out" '^status 127$'

# Sound is heard where the game is seen: under (display window) hull-nes
# is given the core's runtime directory, where SDL finds the user's sound
# server, and audio is no longer forced to SDL's dummy. A stand-in
# hull-nes writes the environment it was given into the test's.
mkdir -p "$dir/bin-env" "$dir/run-env"
chmod 700 "$dir/run-env"
printf '#!/bin/sh\nenv > "%s/env.txt"\n' "$dir" > "$dir/bin-env/hull-nes"
chmod 755 "$dir/bin-env/hull-nes"
printf '(machine (backend nes) (source "dir:./game") (display window) (command "prog.nes"))\n' > "$dir/window.conf"
out=$(cd "$dir" && DISPLAY=:0 XDG_RUNTIME_DIR=$dir/run-env HULL_CORE_IDLE=1 PATH=$dir/bin-env:$PATH \
	timeout 60 "$hull" run -f "$dir/window.conf" 2>&1; echo "status $?")
check "a windowed nes machine runs" "$out" '^status 0$'
seen=$(sort "$dir/env.txt" 2>/dev/null)
check "with the core's runtime directory, for its sound" "$seen" "^XDG_RUNTIME_DIR=$dir/run-env\$"
check "and SDL's audio not forced to dummy" "$(printf '%s\n' "$seen" | grep -c '^SDL_AUDIODRIVER=') $seen" '^0 '
check "on the run's display" "$seen" '^DISPLAY=:0$'

# `hull exec ID -- view`: a running machine's picture and pad 1, through
# the core -- what hull-gui's Play reads. The pad ROM's backdrop is
# $64B0FF, $B53120 while A is held.
"$nes_test" --write-pad-rom "$dir/game/pad.nes" || { echo "nes_machine_test: no pad ROM" >&2; exit 1; }
printf '(machine (backend nes) (source "dir:./game") (command "pad.nes" "--frames" "3600"))\n' > "$dir/viewed.conf"
(cd "$dir" && XDG_RUNTIME_DIR=$dir/run HULL_CORE_IDLE=1 PATH=$dir/bin:$PATH \
	exec timeout 60 "$hull" run -f "$dir/viewed.conf" > /dev/null 2>&1) &
viewed=$!
id=""
tries=0
while [ -z "$id" ] && [ "$tries" -lt 50 ]; do
	id=$(cd "$dir" && XDG_RUNTIME_DIR=$dir/run timeout 10 "$hull" ps 2>/dev/null |
	     awk '$3 == "nes" && /running/ { print $1; exit }')
	tries=$((tries + 1))
	[ -n "$id" ] || sleep 0.1
done
cat > "$dir/view.py" <<'PY'
import subprocess, sys
p = subprocess.Popen(sys.argv[1:], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
print(p.stdout.readline().decode().strip())
def frame():
	data = p.stdout.read(8 + 256 * 240 * 3)[8:]
	return data[:3].hex() if len(data) == 256 * 240 * 3 else 'short'
# The power-on picture may come first, before the program's backdrop.
seen = frame()
while seen not in ('64b0ff', 'short'):
	seen = frame()
print(seen)
p.stdin.write(b'\x01'); p.stdin.flush()
print(frame())
p.stdin.write(b'\x00'); p.stdin.flush()
print(frame())
p.kill()
PY
out=$(cd "$dir" && XDG_RUNTIME_DIR=$dir/run timeout 30 python3 -I "$dir/view.py" "$hull" exec "$id" -- view 2>&1)
check "hull exec ID -- view gives the machine's picture" "$(printf '%s\n' "$out" | head -n 2 | tr '\n' ' ')" \
	'^hull-nes view 2 256 240 rgb 64b0ff $'
check "and what it is sent is pad 1" "$(printf '%s\n' "$out" | sed -n '3,4p' | tr '\n' ' ')" '^b53120 64b0ff $'
out=$(cd "$dir" && XDG_RUNTIME_DIR=$dir/run timeout 10 "$hull" exec "$id" -- sound 2>/dev/null | head -c 65536 |
	{ IFS= read -r line; printf '%s\n' "$line"; wc -c; })
check "hull exec ID -- sound gives the machine's sound" "$(printf '%s\n' "$out" | tr '\n' ' ')" \
	'^hull-nes sound 2 48000 2 s16le +[0-9]+ $'
check "a stream of it" "$(printf '%s\n' "$out" | sed -n 2p | tr -d ' ')" '^65505$'
out=$(cd "$dir" && XDG_RUNTIME_DIR=$dir/run timeout 30 "$hull" exec "$id" -- ls 2>&1; echo "status $?")
check "any other command is refused, saying what there is" "$out" '`view` is its picture and pad 1, `sound` its sound'

# hull-gui plays it as well, where it is built beside hull: its Screen tab
# on a desktop -- an Xvfb of the test's own, never the user's display --
# and on a terminal, hull-tui, F8 opening the game, A held by typing x.
gui=$(dirname "$hull")/hull-gui
if [ -x "$gui" ]; then
	mkdir -p "$dir/gui-home" "$dir/gui-config"
	# Its sound to nowhere: ALSA's default device is the user's speakers.
	printf 'pcm.!default { type null }\n' > "$dir/gui-home/.asoundrc"
	winx=""
	for n in $(seq 140 199); do
		[ -e "/tmp/.X$n-lock" ] || [ -e "/tmp/.X11-unix/X$n" ] || { winx=$n; break; }
	done
	if command -v Xvfb > /dev/null && [ -n "$winx" ] && python3 -c 'import PIL' 2> /dev/null; then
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
near = sum(1 for (r, g, b) in im.getdata() if abs(r - 0x64) < 12 and abs(g - 0xb0) < 12 and abs(b - 0xff) < 12)
print(near)' "$dir/tab.png" 2>&1)
		check "hull-gui's Screen tab draws the game, 256 by 240 at least" "$out" '^(6[1-9][0-9]{3}|[7-9][0-9]{4}|[0-9]{6,})$'
	else
		echo "nes_machine_test: no Xvfb, free display or PIL: the Screen tab not drawn"
	fi
	cat > "$dir/tui.py" <<'PY'
import collections, fcntl, os, pty, re, select, struct, sys, termios, time
pid, fd = pty.fork()
if pid == 0:
	os.environ['TERM'] = 'xterm-256color'
	os.execv(sys.argv[1], sys.argv[1:])
fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack('HHHH', 40, 120, 0, 0))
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
# The game's most common colour, the letterbox's black around it left
# out: drawn as pixels, the whole view is sent the first time and only
# the game's cells after, so black would win the first count alone.
def colour(part):
	black = (b'5;16', b'5;0', b'2;0;0;0')
	seen = collections.Counter(c for c in re.findall(rb'\x1b\[[34]8;([0-9;]+)m', part)
	                           if c not in black).most_common(1)
	return seen[0][0].decode() if seen else 'none'
pump(8)
listed = len(out)
os.write(fd, b'\x1b[19~')
pump(4)
shown = len(out)
for i in range(20):
	os.write(fd, b'x')
	pump(0.05)
held = len(out)
pump(2)
os.write(fd, b'\x1b')
pump(2)
print('before', colour(out[listed:shown][-60000:]))
print('held', colour(out[shown:held][-60000:]))
print('after', colour(out[held:][-60000:]))
os.kill(pid, 15)
PY
	out=$(cd "$dir" && HOME=$dir/gui-home XDG_CONFIG_HOME=$dir/gui-config XDG_RUNTIME_DIR=$dir/run \
		timeout 60 python3 -I "$dir/tui.py" "$gui" --hull "$hull" --tui 2>&1)
	was=$(printf '%s\n' "$out" | sed -n 's/^before //p')
	held=$(printf '%s\n' "$out" | sed -n 's/^held //p')
	after=$(printf '%s\n' "$out" | sed -n 's/^after //p')
	check "hull-tui's F8 opens the game on the terminal" "$was" '^[0-9;]+$'
	[ -n "$was" ] && [ "$was" != "$held" ] ||
		check "and x held there is A, the picture changing" "$was = $held" '^$'
	check "and let go, it comes back" "$after" "^$was\$"
	# On a terminal that shows pictures -- the answers kitty gives, its
	# cells 10 x 20 pixels -- the game's goes out at the console's own
	# pixels, 256 x 240 and black beside it, the whole view 400 x 267 --
	# not the terminal's 1200 x 800, to which it is enlarged there.
	cat > "$dir/kitty.py" <<'PY'
import fcntl, os, pty, re, select, struct, sys, termios, time
pid, fd = pty.fork()
if pid == 0:
	os.environ['TERM'] = 'xterm-kitty'
	os.execv(sys.argv[1], sys.argv[1:])
fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack('HHHH', 40, 120, 1200, 800))
os.write(fd, b'\x1b_Gi=31;OK\x1b\\\x1b_Gi=32;OK\x1b\\\x1b_Gi=33;EINVAL:no\x1b\\'
             b'\x1b[4;800;1200t\x1b[6;20;10t\x1b[?62;22c')
out = b''
end = time.time() + 12
while time.time() < end:
	if select.select([fd], [], [], 0.1)[0]:
		try:
			out += os.read(fd, 65536)
		except OSError:
			break
sizes = []
for keys in re.findall(rb'\x1b_G([^;\x1b]*)', out):
	k = dict(x.split(b'=', 1) for x in keys.split(b',') if b'=' in x)
	if k.get(b'a') in (b't', b'T') and int(k.get(b's', b'0')) > 1:
		sizes.append((int(k[b's']), int(k[b'v'])))
print('last %dx%d' % sizes[-1] if sizes else 'none')
os.kill(pid, 15)
PY
	out=$(cd "$dir" && HOME=$dir/gui-home XDG_CONFIG_HOME=$dir/gui-config XDG_RUNTIME_DIR=$dir/run \
		timeout 60 python3 -I "$dir/kitty.py" "$gui" --hull "$hull" --tui --play "$id" 2>&1)
	check "a terminal that shows pictures is sent the console's own pixels" "$out" '^last 40[0-9]x26[0-9]$'
else
	echo "nes_machine_test: no hull-gui beside hull: the GUI not tried"
fi

(cd "$dir" && XDG_RUNTIME_DIR=$dir/run timeout 30 "$hull" stop "$id" > /dev/null 2>&1)
wait "$viewed"

# (ssh true): `ssh NAME.hull` opens hull-tui's view of the game on the
# ssh terminal, through `hull proxy-ssh` and the host's sshd as the door,
# as pc_test drives a PC's. On a pseudo-terminal of the test's own, `x`
# typed as a terminal repeats it: the pad ROM's backdrop must change
# while it is held and come back after. The colours are whatever qtty
# makes of $64B0FF and $B53120 for this terminal, so they are compared,
# not named.
if [ -x /usr/sbin/sshd ] && command -v ssh > /dev/null && command -v ssh-keygen > /dev/null &&
   [ -x "$(dirname "$hull")/hull-gui" ]; then
	mkdir -p "$dir/home/.ssh" "$dir/data"
	chmod 700 "$dir/home" "$dir/home/.ssh"
	ssh-keygen -q -t ed25519 -N '' -f "$dir/home/.ssh/id_ed25519"
	printf '(machine (backend nes) (source "dir:./game") (ssh true) (command "pad.nes" "--frames" "3600"))\n' \
		> "$dir/door.conf"
	# The core keeps a host key in memory only, so a tmpfs of the user's.
	door_run=$(mktemp -d /dev/shm/hull-nes.XXXXXX)
	(cd "$dir" && HOME=$dir/home XDG_DATA_HOME=$dir/data XDG_RUNTIME_DIR=$door_run HULL_CORE_IDLE=1 \
		PATH=$dir/bin:$PATH exec timeout 120 "$hull" run -f "$dir/door.conf" > "$dir/door.out" 2>&1) &
	doored=$!
	pub=""
	tries=0
	while [ -z "$pub" ] && [ "$tries" -lt 50 ]; do
		pub=$(find "$dir/data/hull/machines" -name host_key.pub 2>/dev/null | head -n 1)
		tries=$((tries + 1))
		[ -n "$pub" ] || sleep 0.2
	done
	id=$(basename "$(dirname "$pub")")
	printf '%s.hull %s\n' "$id" "$(cut -d' ' -f1,2 "$pub")" > "$dir/known"
	cat > "$dir/door" <<WRAP
#!/bin/sh
exec "$(command -v ssh)" -F /dev/null -i "$dir/home/.ssh/id_ed25519" -o IdentitiesOnly=yes \
	-o BatchMode=yes -o StrictHostKeyChecking=yes -o UserKnownHostsFile="$dir/known" \
	-o ProxyCommand="env XDG_RUNTIME_DIR=$door_run $hull proxy-ssh %h" "\$@"
WRAP
	chmod +x "$dir/door"
	me=$(id -un)
	timeout 20 "$dir/door" -T "$me@$id.hull" touch "$dir/pwned" > /dev/null 2>&1
	check "the door runs no command on the host" "$(ls "$dir"/pwned 2>&1)" 'No such file'
	cat > "$dir/tty.py" <<'PY'
import collections, fcntl, os, pty, re, select, struct, sys, termios, time
pid, fd = pty.fork()
if pid == 0:
	os.environ['TERM'] = 'xterm-256color'
	os.execv(sys.argv[1], sys.argv[1:])
fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack('HHHH', 40, 120, 0, 0))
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
# The game's most common colour, the letterbox's black around it left
# out: drawn as pixels, the whole view is sent the first time and only
# the game's cells after, so black would win the first count alone.
def colour(part):
	black = (b'5;16', b'5;0', b'2;0;0;0')
	seen = collections.Counter(c for c in re.findall(rb'\x1b\[[34]8;([0-9;]+)m', part)
	                           if c not in black).most_common(1)
	return seen[0][0].decode() if seen else 'none'
pump(8)
before = len(out)
for i in range(20):
	os.write(fd, b'x')
	pump(0.05)
held = len(out)
pump(2)
os.write(fd, b'\x1b')
pump(4)
print('before', colour(out[max(0, before - 60000):before]))
print('held', colour(out[max(before, held - 60000):held]))
print('after', colour(out[-60000:]))
PY
	out=$(timeout 40 python3 -I "$dir/tty.py" "$dir/door" -tt "$me@$id.hull" 2>&1)
	was=$(printf '%s\n' "$out" | sed -n 's/^before //p')
	held=$(printf '%s\n' "$out" | sed -n 's/^held //p')
	after=$(printf '%s\n' "$out" | sed -n 's/^after //p')
	check "ssh to a nes machine draws its game on the terminal" "$was" '^[0-9;]+$'
	check "and A typed there is pad 1's" "$was $held" '^([^ ]+) ([^ ]+)$'
	[ "$was" != "$held" ] || check "the picture changed while A was held" "$was = $held" '^$'
	check "and is let go when it is not typed" "$was $after" "^$was $was\$"
	out=$(XDG_RUNTIME_DIR=$door_run timeout 10 "$hull" ps 2>&1)
	check "leaving it leaves the game running" "$out" "^$id .* nes .*running"
	# hull ssh, as anyone would: the user logged in and the host key the
	# one hull pins -- this ssh adds an identity and nothing of either.
	mkdir -p "$dir/sshbin"
	cat > "$dir/sshbin/ssh" <<WRAP
#!/bin/sh
exec "$(command -v ssh)" -F /dev/null -i "$dir/home/.ssh/id_ed25519" -o IdentitiesOnly=yes -o BatchMode=yes "\$@"
WRAP
	chmod +x "$dir/sshbin/ssh"
	out=$(PATH=$dir/sshbin:$PATH XDG_DATA_HOME=$dir/data XDG_RUNTIME_DIR=$door_run \
		timeout 40 python3 -I "$dir/tty.py" "$hull" ssh "$id" 2>&1)
	check "hull ssh draws the game too" "$(printf '%s\n' "$out" | sed -n 's/^before //p')" "^$was\$"
	XDG_RUNTIME_DIR=$door_run timeout 30 "$hull" stop "$id" > /dev/null 2>&1
	wait "$doored"
	# One not running: said, and failed, not a blank screen that closes.
	out=$(XDG_RUNTIME_DIR=$door_run QT_QPA_PLATFORM=offscreen timeout 20 \
		"$(dirname "$hull")/hull-gui" --hull "$hull" --play "$id" 2>&1; echo "status $?")
	check "playing a machine that is not running says so" "$(printf '%s\n' "$out" | tr '\n' ' ')" \
		"hull-gui: $id cannot be played: hull: .* status 1 \$"
	tries=0
	while [ -S "$door_run/hull/core.sock" ] && [ "$tries" -lt 50 ]; do tries=$((tries + 1)); sleep 0.2; done
	case $door_run in
	/dev/shm/hull-nes.*) rm -rf "$door_run" ;;
	esac
else
	echo "nes_machine_test: no sshd, ssh or hull-gui beside hull: the door not tried"
fi

# Snapshots, hull's own subsystem, as every played console has them
# (console_snapshots.sh): hull-nes's state beside its ROM, pad.snapshots.
. "$(dirname "$0")/console_snapshots.sh"
printf '(machine (backend nes) (source "dir:./game") (command "pad.nes" "--frames" "3600"))\n' > "$dir/snap.conf"
console_snapshots nes "$dir/snap.conf" nes "$dir/game/pad.snapshots" "$dir/run-snap"

# Its sound logged as it plays, (audio (log ...) (record ...)), tapped off
# the socket it serves it on: a ROM that sets the APU's first pulse channel
# to 440 Hz and loops is a tone of about 440 Hz, and the stream is kept. A
# core of its own, started with ALSA's only device null and SDL's sound a
# dummy, as hull-nes opens a sound device wherever one opens.
python3 -I - "$dir/game/tone.nes" <<'ROM'
import sys
t = round(1789773 / (16 * 440) - 1)
body = bytes([0x78, 0xD8, 0xA9, 0x01, 0x8D, 0x15, 0x40, 0xA9, 0xBF, 0x8D, 0x00, 0x40, 0xA9, 0x08, 0x8D, 0x01, 0x40,
              0xA9, t & 0xff, 0x8D, 0x02, 0x40, 0xA9, (t >> 8) & 7, 0x8D, 0x03, 0x40])
here = 0xC000 + len(body)
prg = bytearray(16384)
prg[:len(body) + 3] = body + bytes([0x4C, here & 0xff, here >> 8])
prg[0x3ffa:0x4000] = bytes([0x00, 0xC0, 0x00, 0xC0, 0x00, 0xC0])
open(sys.argv[1], "wb").write(b"NES\x1a" + bytes([1, 1, 0, 0]) + bytes(8) + prg + bytes(8192))
ROM
printf 'pcm.!default { type null }\n' > "$dir/null-alsa.conf"
printf '(machine (backend nes) (source "dir:./game") (command "tone.nes") (audio (log "tone.log") (record "sounds")))\n' \
	> "$dir/tone.conf"
mkdir -p "$dir/run-tone"
chmod 700 "$dir/run-tone"
(cd "$dir" && ALSA_CONFIG_PATH=$dir/null-alsa.conf SDL_AUDIODRIVER=dummy XDG_RUNTIME_DIR=$dir/run-tone \
	timeout 5 "$hull" run -f "$dir/tone.conf" > "$dir/tone.out" 2>&1)
check "a NES's sound is logged as it plays: a tone of about 440 Hz" "$(cat "$dir/tone.log" 2>&1)" \
	'nes: a tone of 4(3[5-9]|4[0-5]) Hz'
check "and said in its output" "$(cat "$dir/tone.out")" '^hull: audio: [0-9.]+ nes: begins$'
check "and its stream kept" "$(ls "$dir/sounds" 2>&1)" '^nes-001-'

out=$(cd "$dir" && XDG_RUNTIME_DIR=$dir/run timeout 30 "$hull" ps 2>&1)
check "no nes machine is left running" "$(printf '%s\n' "$out" | grep -c ' nes .*running') $out" '^0 '

rm -rf "${dir:?}"
printf 'nes_machine_test: %d cases, %d failed\n' "$cases" "$failures"
[ "$failures" -eq 0 ]
