#!/bin/sh
# line_test.sh -- serial lines (project.md section 8, Lines): the core's
# relay, a vm's 16550 on it, outside software on the line's socket, and
# two vms on one line as a null-modem cable. Arguments: hull and the
# static probe. A core, runtime, data home and HOME of the test's own;
# every run under `timeout`; everything under $BUILD_DIR/test/line,
# removed at its start and end. Needs /dev/kvm, as check-qemu does.

set -u

hull=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
probe=$2
dir=${BUILD_DIR:?}/test/line
case $dir in
*/test/line) ;;
*) echo "line_test: $dir is not a test/line directory" >&2; exit 2 ;;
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
mkdir -p "$dir/rootfs/proc" "$dir/rootfs/dev" "$dir/rootfs/sys" "$dir/run" "$dir/data" "$dir/home"
chmod 700 "$dir/run"
dir=$(cd "$dir" && pwd)
cp "$probe" "$dir/rootfs/probe"
export XDG_RUNTIME_DIR="$dir/run" XDG_DATA_HOME="$dir/data" HOME="$dir/home" HULL_CORE_IDLE=1

plan() { # NAME ENTRIES...: hull plan --explain of a machine with ENTRIES
	name=$1
	shift
	printf '(machine (source "dir:./rootfs") %s)\n' "$*" > "$dir/$name.conf"
	(cd "$dir" && timeout 30 "$hull" plan --explain -f "$name.conf" 2>&1)
}

out=$(plan ok '(backend vm) (lines "modem" (printer (port 3)))')
check "a vm takes serial lines" "$out" 'lines: native'
out=$(plan chroot '(backend chroot) (lines "modem")')
check "a container has no serial port to put on one" "$out" 'lines: rejected'
out=$(cd "$dir" && printf '(machine (source "dir:./rootfs") (backend vm) (lines (a (port 5))))\n' > five.conf &&
	timeout 60 "$hull" run -f five.conf 2>&1; echo "status $?")
check "a port past COM4 is refused" "$out" 'a line.s port is 1 to 4'
out=$(cd "$dir" && printf '(machine (source "dir:./rootfs") (backend vm) (lines (a (port 2)) (b (port 2))))\n' > twice.conf &&
	timeout 60 "$hull" run -f twice.conf 2>&1; echo "status $?")
check "two lines on one port are refused" "$out" 'two serial ports of the machine are given one port'
out=$(timeout 10 "$hull" line nosuch 2>&1; echo "status $?")
check "a line no machine has made is said so" "$out" 'no line nosuch: a line is there once a machine'

# One vm on the line `wire`, its ttyS0: it reads a line and answers. The
# test is outside software on the line's socket, sending until it hears.
printf '(machine (source "dir:./rootfs") (backend vm) (network none) (lines "wire")\n  (command "/probe" "getline" "/dev/ttyS0" "sendline" "/dev/ttyS0" "#pong"))\n' > "$dir/one.conf"
(cd "$dir" && exec timeout 120 "$hull" run -f one.conf > "$dir/one.out" 2>&1) &
one=$!
heard=$(timeout 100 python3 -I - "$dir/run/hull/lines/wire.sock" <<'PY'
import os, socket, sys, time
path = sys.argv[1]
end = time.time() + 90
while not os.path.exists(path) and time.time() < end:
	time.sleep(0.2)
s = socket.socket(socket.AF_UNIX)
s.connect(path)
s.settimeout(0.5)
got = b""
while b"pong" not in got and time.time() < end:
	s.sendall(b"#ping\n")
	try:
		got += s.recv(4096)
	except socket.timeout:
		pass
print("heard", got.decode(errors="replace").strip())
PY
)
wait "$one"
check "outside software on the line's socket reaches the vm's ttyS0" "$(cat "$dir/one.out")" '^getline=ping$'
check "and hears its answer" "$heard" '#pong$'

# Two vms on the line `pair`, a null-modem cable: one says hi until the
# other has listened long enough to hear it.
cat > "$dir/pair.conf" <<'EOF'
(machines
  (left (source "dir:./rootfs") (backend vm) (network none) (lines "pair")
    (command "/probe" "getline" "/dev/ttyS0"))
  (right (source "dir:./rootfs") (backend vm) (network none) (lines (pair (port 2)))
    (command "/probe" "sleep" "3" "sendline" "/dev/ttyS1" "#hi" "sleep" "2" "sendline" "/dev/ttyS1" "#hi"
             "sleep" "2" "sendline" "/dev/ttyS1" "#hi" "sleep" "2" "sendline" "/dev/ttyS1" "#hi")))
EOF
out=$(cd "$dir" && timeout 150 "$hull" run -f pair.conf 2>&1)
check "two vms on one line: what one sends, the other hears" "$out" 'getline=hi'
check "the second on the port it named, ttyS1" "$out" 'sendline=sent'

# `hull line` from a pipe: what it is given goes on the line.
printf '(machine (source "dir:./rootfs") (backend vm) (network none) (lines "pipe")\n  (command "/probe" "getline" "/dev/ttyS0"))\n' > "$dir/pipe.conf"
(cd "$dir" && exec timeout 120 "$hull" run -f pipe.conf > "$dir/pipe.out" 2>&1) &
piped=$!
tries=0
while [ ! -S "$dir/run/hull/lines/pipe.sock" ] && [ "$tries" -lt 200 ]; do
	tries=$((tries + 1))
	sleep 0.2
done
for i in 1 2 3 4 5 6 7 8 9 10; do
	printf '#from-hull-line\n' | timeout 10 "$hull" line pipe --wait 0.5 > /dev/null 2>&1
	grep -q getline= "$dir/pipe.out" && break
	sleep 1
done
wait "$piped"
check "hull line puts its input on the line" "$(cat "$dir/pipe.out")" '^getline=from-hull-line$'

# A PC: COM1 is its console, so a line is COM2 on; its qemu has a
# 16550 at the port, on the line. A blank disk boots nothing, which is
# all this needs.
truncate -s 1M "$dir/blank.img"
out=$(cd "$dir" && printf '(machine (backend pc) (source "media:disk") (media (medium (type disk) (source "image:./blank.img"))) (lines (com (port 1))))\n' > pc1.conf &&
	timeout 60 "$hull" run -f pc1.conf 2>&1; echo "status $?")
check "a PC's COM1 is its console, not a line's" "$out" 'COM1 is a PC.s console'
printf '(machine (backend pc) (source "media:disk") (media (medium (type disk) (source "image:./blank.img"))) (lines "pcline"))\n' > "$dir/pc.conf"
(cd "$dir" && exec timeout 40 "$hull" run -f pc.conf > "$dir/pc.out" 2>&1) &
pc=$!
tries=0
args=""
while [ -z "$args" ] && [ "$tries" -lt 100 ]; do
	args=$(pgrep -af "qemu-system-x86_64 .*$dir" | grep -o 'isa-serial,chardev=line0,index=[0-9]' | head -n 1)
	tries=$((tries + 1))
	[ -n "$args" ] || sleep 0.2
done
check "a PC's line is COM2, a 16550 on the line" "$args" '^isa-serial,chardev=line0,index=1$'
check "and the line's socket is there" "$(ls "$dir/run/hull/lines/" 2>&1)" '^pcline.sock$'
# The machine holds one of the line's sixteen ports: fifteen connections
# fit, a sixteenth is closed, and the core's log says why.
out=$(timeout 30 python3 -I - "$dir/run/hull/lines/pcline.sock" <<'PY'
import socket, sys, time
held = []
for i in range(16):
	s = socket.socket(socket.AF_UNIX)
	s.connect(sys.argv[1])
	held.append(s)
time.sleep(1)
for name, s in (("fifteenth", held[-2]), ("sixteenth", held[-1])):
	s.settimeout(2)
	try:
		print(name, "closed" if s.recv(1) == b"" else "open")
	except socket.timeout:
		print(name, "open")
PY
)
check "a line takes sixteen ports, the machine's among them, and closes one more" \
	"$(printf '%s\n' "$out" | tr '\n' ' ')" '^fifteenth open sixteenth closed $'
check "and the core's log says why" "$(cat "$dir/run/hull/core.log" 2>&1)" \
	'serial line pcline: a connection to its socket refused: its 16 ports are all taken'
(cd "$dir" && timeout 30 "$hull" stop "$(timeout 10 "$hull" ps 2>/dev/null | awk '/qemu-pc/ { print $1; exit }')" > /dev/null 2>&1)
wait "$pc"

# DOS on DOSBox: one line, its COM1, DOSBox's null modem on the socket
# it is handed. A batch says a line to COM1 until the test has heard it.
if command -v dosbox > /dev/null 2>&1; then
	mkdir -p "$dir/dos"
	printf '@echo off\r\n' > "$dir/dos/SEND.BAT"
	for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
		printf 'echo #from-dos> COM1\r\n' >> "$dir/dos/SEND.BAT"
	done
	out=$(cd "$dir" && printf '(machine (source "dir:./dos") (backend dosbox) (lines "a" "b") (command "send"))\n' > dos2.conf &&
		timeout 60 "$hull" run -f dos2.conf 2>&1; echo "status $?")
	check "a dos machine is on one line" "$out" 'a dos machine is on one serial line'
	printf '(machine (source "dir:./dos") (backend dosbox) (lines "dosline") (command "send"))\n' > "$dir/dos.conf"
	(cd "$dir" && exec timeout 120 "$hull" run -f dos.conf > "$dir/dos.out" 2>&1) &
	dos=$!
	heard=$(timeout 100 python3 -I - "$dir/run/hull/lines/dosline.sock" <<'PY'
import os, socket, sys, time
path = sys.argv[1]
end = time.time() + 90
while not os.path.exists(path) and time.time() < end:
	time.sleep(0.2)
s = socket.socket(socket.AF_UNIX)
s.connect(path)
s.settimeout(0.5)
got = b""
while b"#from-dos" not in got and time.time() < end:
	try:
		got += s.recv(4096)
	except socket.timeout:
		pass
print(got.decode(errors="replace").strip())
PY
)
	wait "$dos"
	check "DOS's COM1 reaches outside software on the line's socket" "$heard" '#from-dos'
fi
# The other way needs a program reading the port, DOSBox's COPY reading
# no device: getline.asm, as the probe's step, assembled by nasm.
if command -v dosbox > /dev/null 2>&1 && command -v nasm > /dev/null 2>&1; then
	nasm -f bin -o "$dir/dos/GETLINE.COM" "$(dirname "$0")/getline.asm"
	printf '(machine (source "dir:./dos") (backend dosbox) (lines (dosin (port 2))) (command "getline"))\n' > "$dir/dosin.conf"
	(cd "$dir" && exec timeout 120 "$hull" run -f dosin.conf > "$dir/dosin.out" 2>&1) &
	dos=$!
	timeout 100 python3 -I - "$dir/run/hull/lines/dosin.sock" "$dir/dosin.out" <<'PY'
import os, socket, sys, time
path, out = sys.argv[1], sys.argv[2]
end = time.time() + 90
while not os.path.exists(path) and time.time() < end:
	time.sleep(0.2)
s = socket.socket(socket.AF_UNIX)
s.connect(path)
while time.time() < end and b"#to-dos" not in open(out, "rb").read():
	try:
		s.sendall(b"#to-dos\r\n")
	except BrokenPipeError:
		break
	time.sleep(1)
PY
	wait "$dos"
	check "outside software reaches DOS's COM2, the port it named" "$(cat "$dir/dosin.out")" '#to-dos'
fi

# IPX on a segment (section 8, IPX): DOSBox's IPX as Ethernet II frames
# of type 0x8137. Two DOS machines, one sending and one listening, by
# ipx.asm; then a frame put on the segment by `hull segment inject`, as a
# DOS PC's NIC would send it, read by DOS.
if command -v dosbox > /dev/null 2>&1 && command -v nasm > /dev/null 2>&1; then
	nasm -f bin -DSEND -o "$dir/dos/IPXSEND.COM" "$(dirname "$0")/ipx.asm"
	nasm -f bin -o "$dir/dos/IPXRECV.COM" "$(dirname "$0")/ipx.asm"
	out=$(cd "$dir" && printf '(machine (source "dir:./dos") (backend dosbox) (segments "a" "b") (command "ipxrecv"))\n' > ipx2.conf &&
		timeout 60 "$hull" run -f ipx2.conf 2>&1; echo "status $?")
	check "a dos machine is on one segment" "$out" 'a dos machine is on one segment'
	cat > "$dir/ipx.conf" <<'EOF'
(machines
  (listens (source "dir:./dos") (backend dosbox) (segments "ipxlan") (command "ipxrecv"))
  (sends (source "dir:./dos") (backend dosbox) (segments "ipxlan") (command "ipxsend")))
EOF
	out=$(cd "$dir" && timeout 120 "$hull" run -f ipx.conf 2>&1)
	check "two DOS machines on a segment speak IPX" "$out" '#ipx-hello'
	printf '(machine (source "dir:./dos") (backend dosbox) (segments "ipxwire") (command "ipxrecv"))\n' > "$dir/ipxwire.conf"
	(cd "$dir" && exec timeout 120 "$hull" run -f ipxwire.conf > "$dir/ipxwire.out" 2>&1) &
	dos=$!
	# Every node's, from 02:00:00:00:00:99, type 0x8137; IPX of 42 bytes
	# to socket 4545h of every node of network 0: "#ipx-wire!" CR LF.
	frame=ffffffffffff0200000000998137ffff002a0004'00000000ffffffffffff4545'00000000020000000099'4545'23697078'2d776972'65210d0a
	frame=$(printf '%s' "$frame" | tr -d "'")
	tries=0
	while [ "$tries" -lt 40 ] && ! grep -q '#ipx' "$dir/ipxwire.out"; do
		tries=$((tries + 1))
		(cd "$dir" && timeout 10 "$hull" segment ipxwire inject all "frame=$frame" > /dev/null 2>&1)
		sleep 1
	done
	wait "$dos"
	check "a frame of type 0x8137 on the segment reaches DOS's IPX" "$(cat "$dir/ipxwire.out")" '#ipx-wire!'
fi

check "no qemu of the test's is left" "$(pgrep -f "qemu-system.*$dir" | wc -l)" '^0$'
rm -rf "${dir:?}"
echo "line_test: $cases cases, $failures failed"
[ "$failures" -eq 0 ]
