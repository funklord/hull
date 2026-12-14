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
(cd "$dir" && timeout 30 "$hull" stop "$(timeout 10 "$hull" ps 2>/dev/null | awk '/qemu-pc/ { print $1; exit }')" > /dev/null 2>&1)
wait "$pc"

check "no qemu of the test's is left" "$(pgrep -f "qemu-system.*$dir" | wc -l)" '^0$'
rm -rf "${dir:?}"
echo "line_test: $cases cases, $failures failed"
[ "$failures" -eq 0 ]
