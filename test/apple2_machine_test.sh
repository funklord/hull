#!/bin/sh
# apple2_machine_test.sh -- `(backend apple2)`, the micro class's engine
# (engine/apple2.c): a machine whose disks are images, run by hull-apple2
# as the core's child under SDL's dummy video, typed into and its disks
# changed while it runs. Arguments: hull, hull-apple2 and a directory of
# Apple II ROMs (the applewin checkout's, standing in for the user's).
# It writes only under $BUILD_DIR/test/apple2-machine, removed at its
# start and end; its core is its own (a runtime directory of its own,
# HULL_CORE_IDLE=1, so it ends once idle), and every run is bounded by
# timeout and by --frames.

set -u

hull=$(realpath "$1")
hull_apple2=$(realpath "$2")
roms=$(realpath "$3")
dir=${BUILD_DIR:?}/test/apple2-machine
case $dir in
*/test/apple2-machine) ;;
*) echo "apple2_machine_test: $dir is not a test/apple2-machine directory" >&2; exit 2 ;;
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
mkdir -p "$dir/apple" "$dir/run" "$dir/run-nopath" "$dir/bin" "$dir/state"
chmod 700 "$dir/run" "$dir/run-nopath"
dir=$(realpath "$dir")
python3 -I "$(dirname "$0")/apple2_boot_disk.py" "$dir/apple/boot.dsk" ||
	{ echo "apple2_machine_test: no disk" >&2; exit 1; }
cp "$dir/apple/boot.dsk" "$dir/apple/other.dsk"
ln -s "$hull_apple2" "$dir/bin/hull-apple2"

# run NAME REST [PATH RUNTIME]: a machine of the directory, REST the
# forms after its source, its output and exit status. A core keeps the
# environment of the run that started it, so another PATH needs a
# runtime, and a core, of its own.
run() {
	printf '(machine (backend apple2) (source "dir:./apple") %s)\n' "$2" > "$dir/$1.conf"
	(cd "$dir" && XDG_RUNTIME_DIR=${4:-$dir/run} HULL_CORE_IDLE=1 PATH=${3:-$dir/bin:$PATH} \
		timeout 120 "$hull" run -f "$dir/$1.conf" 2>&1; echo "status $?")
}

disks='(media (medium (type floppy) (source "image:./apple/boot.dsk")))'
tuning="(tuning (apple2 (roms \"$roms\")))"

out=$(run plays "$disks $tuning (command \"--frames\" \"120\" \"--screenshot\" \"shot.ppm\")")
check "an Apple II machine runs its frames and ends 0" "$out" '^status 0$'
check "the plan names the micro class" "$out" 'machine on apple2 \(micro\)'
check "its picture is written in its directory, the screen's size" \
	"$(head -c 15 "$dir/apple/shot.ppm" 2>/dev/null | tr '\n' ' ')" '^P6 560 384 255 '

out=$(run model "$disks (tuning (apple2 (roms \"$roms\") (model apple2-plus) (slot4 empty) (slot7 hdd))) (command \"--frames\" \"30\")")
check "a model and cards are taken" "$out" '^status 0$'

out=$(run card "$disks (tuning (apple2 (roms \"$roms\") (slot3 z80))) (command \"--frames\" \"30\")")
check "a card its slot cannot hold is refused by the plan" "$out" 'apple2.slot3.z80: rejected'
check "before anything starts" "$out" '^status 125$'

out=$(run badmodel "$disks (tuning (apple2 (model apple2c))) (command \"--frames\" \"30\")")
check "a model hull does not know is refused by the spec" "$out" 'model'
check "before anything starts" "$out" '^status 125$'

out=$(run noroms "$disks (tuning (apple2 (roms \"./none\"))) (command \"--frames\" \"30\")")
check "a ROM directory not there is refused" "$out" 'roms is a directory of the user.s ROM dumps'

out=$(run cdrom "(media (medium (type cdrom) (source \"image:./apple/boot.dsk\"))) $tuning")
check "a medium an Apple II has not is refused" "$out" 'the engine does not list this medium type'

out=$(run three "(media (medium (type floppy) (source \"image:./apple/boot.dsk\")) (medium (type floppy) (source \"image:./apple/boot.dsk\")) (medium (type floppy) (source \"image:./apple/boot.dsk\"))) $tuning")
check "a third floppy is refused" "$out" 'two drives: at most two floppies'

out=$(run flag "$disks $tuning (command \"--window\")")
check "a flag hull-apple2 does not take from a machine is refused" "$out" \
	'--window is not a flag hull-apple2 takes from a machine'

out=$(run shot "$disks $tuning (command \"--screenshot\" \"/tmp/x.ppm\")")
check "a screenshot outside the directory is refused" "$out" '--screenshot names a file in the machine.s directory'

# A PATH of the test's own holding only `timeout`, which runs hull.
mkdir -p "$dir/no-apple2"
ln -sf "$(command -v timeout)" "$dir/no-apple2/timeout"
out=$(run nopath "$disks $tuning (command \"--frames\" \"10\")" "$dir/no-apple2" "$dir/run-nopath")
check "without hull-apple2 on PATH the run says how to get it" "$out" 'make install-apple2'
check "and ends 127" "$out" '^status 127$'

# A running machine, kept by its (state DIR): typed into, a key pressed,
# a disk changed, its screen taken and viewed -- through hull, as a
# person at it would.
printf '(machine (backend apple2) (source "dir:./apple") %s (tuning (apple2 (roms "%s") (state "./state"))) (command "--frames" "3600"))\n' \
	"$disks" "$roms" > "$dir/running.conf"
(cd "$dir" && XDG_RUNTIME_DIR=$dir/run HULL_CORE_IDLE=1 PATH=$dir/bin:$PATH \
	exec timeout 120 "$hull" run -f "$dir/running.conf" > /dev/null 2>&1) &
running=$!
id=""
tries=0
while [ -z "$id" ] && [ "$tries" -lt 50 ]; do
	id=$(cd "$dir" && XDG_RUNTIME_DIR=$dir/run timeout 10 "$hull" ps 2>/dev/null |
	     awk '$3 == "apple2" && /running/ { print $1; exit }')
	tries=$((tries + 1))
	[ -n "$id" ] || sleep 0.1
done
check "the machine runs" "$id" '^.+$'
sleep 3     # the disk boots
h() {
	(cd "$dir" && XDG_RUNTIME_DIR=$dir/run timeout 30 "$hull" "$@" 2>&1; echo "status $?")
}
out=$(h screenshot "$id" "$dir/before.ppm")
check "hull screenshot takes its screen" "$out" '^status 0$'
check "a PPM of the screen's size" "$(head -c 15 "$dir/before.ppm" 2>/dev/null | tr '\n' ' ')" '^P6 560 384 255 '
out=$(h type "$id" 'HI THERE')
check "hull type types into it" "$out" '^status 0$'
out=$(h key "$id" ret ctrl-g a)
check "hull key presses its keys" "$out" '^status 0$'
sleep 1
h screenshot "$id" "$dir/after.ppm" > /dev/null
check "what was typed is on the screen" "$(cmp -s "$dir/before.ppm" "$dir/after.ppm"; echo "same $?")" '^same 1$'
out=$(h key "$id" f12)
check "a key an Apple II has not is refused" "$out" 'an Apple II has no key `f12`'
out=$(h type "$id" "$(printf 'caf\303\251')")
check "text it cannot type is refused" "$out" 'printable ASCII'
out=$(h media change "$id" floppy2 "$dir/apple/other.dsk")
check "hull media change puts a disk in drive 2" "$out" '^status 0$'
out=$(h media change "$id" floppy)
check "and takes one out of drive 1" "$out" '^status 0$'
out=$(h media change "$id" cdrom "$dir/apple/other.dsk")
check "a drive an Apple II has not is refused" "$out" 'floppy and floppy2'
out=$(h exec "$id" -- ls)
check "any other command is refused, saying what there is" "$out" '`view` is its picture and keyboard'
out=$(cd "$dir" && XDG_RUNTIME_DIR=$dir/run timeout 10 "$hull" exec "$id" -- view 2>/dev/null |
	head -c 645159 | { IFS= read -r line; printf '%s\n' "$line"; wc -c; })
check "hull exec ID -- view gives its picture" "$(printf '%s\n' "$out" | tr '\n' ' ')" \
	'^hull-apple2 view 2 560 384 rgb +[0-9]+ $'
check "a whole frame of it, after its number" "$(printf '%s\n' "$out" | sed -n 2p | tr -d ' ')" '^645128$'
(cd "$dir" && XDG_RUNTIME_DIR=$dir/run timeout 30 "$hull" stop "$id" > /dev/null 2>&1)
wait "$running"
check "the images given are unchanged" "$(cmp "$dir/apple/boot.dsk" "$dir/apple/other.dsk" && echo same)" '^same$'
check "nothing is left running" "$(ps -eo args= | grep -c "^[h]ull-apple2 .*$dir")" '^0$'
check "nothing is left in the machine's directory but what it was given" \
	"$(ls "$dir/apple" | tr '\n' ' ')" '^boot.dsk other.dsk shot.ppm $'

# (ssh true): `ssh NAME.hull` opens hull-tui's view of the machine on the
# ssh terminal, through `hull proxy-ssh` and the host's sshd as the door,
# as nes_machine_test drives a NES's. What is typed there reaches the
# machine -- its screen changes -- and F12 leaves, the machine running.
if [ -x /usr/sbin/sshd ] && command -v ssh > /dev/null && command -v ssh-keygen > /dev/null &&
   [ -x "$(dirname "$hull")/hull-gui" ]; then
	mkdir -p "$dir/home/.ssh" "$dir/data"
	chmod 700 "$dir/home" "$dir/home/.ssh"
	ssh-keygen -q -t ed25519 -N '' -f "$dir/home/.ssh/id_ed25519"
	printf '(machine (backend apple2) (source "dir:./apple") %s %s (ssh true) (command "--frames" "3600"))\n' \
		"$disks" "$tuning" > "$dir/door.conf"
	# The core keeps a host key in memory only, so a tmpfs of the user's.
	door_run=$(mktemp -d /dev/shm/hull-apple2.XXXXXX)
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
	sleep 2     # the disk boots
	(XDG_RUNTIME_DIR=$door_run timeout 30 "$hull" screenshot "$id" "$dir/door-before.ppm" > /dev/null 2>&1)
	cat > "$dir/tty.py" <<'PY'
import fcntl, os, pty, select, struct, sys, termios, time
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
pump(8)
drawn = len(out)
for c in b'HELLO':
	os.write(fd, bytes([c]))
	pump(0.1)
pump(1)
os.write(fd, b'\x1b[24~')          # F12
pump(4)
print('drawn', drawn)
done, _ = os.waitpid(pid, os.WNOHANG)
print('left', 'yes' if done == pid else 'no')
PY
	out=$(timeout 40 python3 -I "$dir/tty.py" "$dir/door" -tt "$me@$id.hull" 2>&1)
	check "ssh to an Apple II machine draws it on the terminal" "$out" '^drawn [0-9]{4,}$'
	check "and F12 leaves it" "$out" '^left yes$'
	(XDG_RUNTIME_DIR=$door_run timeout 30 "$hull" screenshot "$id" "$dir/door-after.ppm" > /dev/null 2>&1)
	check "and what is typed there reaches it" \
		"$(cmp -s "$dir/door-before.ppm" "$dir/door-after.ppm"; echo "same $?")" '^same 1$'
	out=$(XDG_RUNTIME_DIR=$door_run timeout 10 "$hull" ps 2>&1)
	check "leaving it leaves the machine running" "$out" "^$id .* apple2 .*running"
	XDG_RUNTIME_DIR=$door_run timeout 30 "$hull" stop "$id" > /dev/null 2>&1
	wait "$doored"
	tries=0
	while [ -S "$door_run/hull/core.sock" ] && [ "$tries" -lt 50 ]; do tries=$((tries + 1)); sleep 0.2; done
	case $door_run in
	/dev/shm/hull-apple2.*) rm -rf "$door_run" ;;
	esac
else
	echo "apple2_machine_test: no sshd, ssh or hull-gui beside hull: the door not tried"
fi

# Its speaker logged as it plays, (audio (log ...) (record ...)), tapped off
# the socket it serves its sound on: the bell an Apple II rings at power-on
# is a tone near 1 kHz, then silence -- the speaker resting at one level is
# none. Its sound is SDL's dummy driver's, as a machine without a window's is.
out=$(run bell "$disks $tuning (audio (log \"bell.log\") (record \"sounds\")) (command \"--frames\" \"120\")")
check "an Apple II's bell is logged as a tone near 1 kHz" "$(cat "$dir/bell.log" 2>&1)" \
	'speaker: a tone of (8[5-9][0-9]|9[0-9][0-9]|10[0-4][0-9]) Hz'
check "and then silence, the speaker at rest" "$(cat "$dir/bell.log" 2>&1)" 'speaker: silence$'
check "said in its output" "$out" '^hull: audio: [0-9.]+ speaker: begins$'
check "and its stream kept" "$(ls "$dir/sounds" 2>&1)" '^speaker-001-'

# Snapshots, hull's own subsystem, as every played console has them
# (console_snapshots.sh): hull-apple2's state in its directory,
# apple2.snapshots.
. "$(dirname "$0")/console_snapshots.sh"
printf '(machine (backend apple2) (source "dir:./apple") %s %s (command "--frames" "3600"))\n' "$disks" "$tuning" > "$dir/snap.conf"
console_snapshots apple2 "$dir/snap.conf" apple2 "$dir/apple/apple2.snapshots" "$dir/run-snap"

rm -rf "${dir:?}"
echo "apple2_machine_test: $cases cases, $failures failed"
[ "$failures" -eq 0 ]
